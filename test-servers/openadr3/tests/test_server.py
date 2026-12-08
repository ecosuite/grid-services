"""The server's own behaviour: the control API's token, the exchange log,
faults, client management, subscriptions and the schema of what it serves."""

import json

from support import BASE, event, program, report, targets


async def test_control_api_needs_the_token_but_the_spec_api_and_page_do_not(http, ven_client):
    response = await http.get("/api/clients")
    assert response.status == 401
    assert "error" in await response.json()
    assert (await http.get("/")).status == 200
    assert "text/html" in (await http.get("/")).headers["Content-Type"]
    # The spec API has its own tokens.
    await ven_client.request_token()
    assert await ven_client.get("/programs") == []


async def test_exchanges_are_logged_with_secrets_redacted(api, ven_client):
    token = (await ven_client.request_token())["access_token"]
    await ven_client.get("/programs", params={"limit": 10})
    await ven_client.post("/vens", {"venName": "ven-1"}, status=201)

    messages = await api.call("GET", "/messages")
    assert [(m["client_id"], m["method"], m["path"], m["status"]) for m in messages] == [
        ("ven-1", "POST", "/auth/token", 200), ("ven-1", "GET", "/programs", 200),
        ("ven-1", "POST", "/vens", 201)]
    asked, answered = messages[0]["request"], messages[0]["response"]
    assert asked == {"grant_type": "client_credentials", "client_id": "ven-1",
                     "client_secret": "[redacted]"}
    assert answered["access_token"] == "[redacted]" and answered["token_type"] == "Bearer"
    assert messages[1]["query"] == {"limit": ["10"]}
    assert messages[1]["response"] == []
    assert messages[2]["request"] == {"venName": "ven-1"}
    assert messages[2]["response"]["venName"] == "ven-1"
    assert [m["seq"] for m in messages] == sorted(m["seq"] for m in messages)
    logged = json.dumps(messages)
    assert "ven-secret" not in logged and token not in logged


async def test_token_requests_that_are_not_forms_are_logged_without_secrets(api, http,
                                                                            ven_client):
    token_path = f"{BASE}/auth/token"
    form = {"Content-Type": "application/x-www-form-urlencoded"}
    # JSON, a form sent as plain text, a repeated parameter, and plain text
    # that names no secret.
    await http.post(token_path, json={"grant_type": "client_credentials", "client_id": "ven-1",
                                      "client_secret": "ven-secret",
                                      "nested": [{"Client_Secret": "ven-secret"}]})
    await http.post(token_path, data=b"client_id=ven-1&client_secret=ven-secret",
                    headers={"Content-Type": "text/plain"})
    await http.post(token_path, data=b"client_id=ven-1&client%5Fsecret=ven-secret"
                                     b"&client_id=ven-1", headers=form)
    await http.post(token_path, data=b"grant_type=client_credentials",
                    headers={"Content-Type": "text/plain"})

    messages = await api.call("GET", "/messages")
    assert [(m["path"], m["status"]) for m in messages] == [("/auth/token", 400)] * 4
    assert [m["request"] for m in messages] == [
        {"grant_type": "client_credentials", "client_id": "ven-1",
         "client_secret": "[redacted]", "nested": [{"Client_Secret": "[redacted]"}]},
        "[40 bytes that are not a form, withheld]",
        "[58 bytes that are not a form, withheld]",
        "grant_type=client_credentials"]
    assert "ven-secret" not in json.dumps(messages)


async def test_messages_filter_by_client_path_and_after(api, ven_client, bl_client):
    await ven_client.get("/programs")
    created = await bl_client.post("/programs", program(), status=201)
    await bl_client.get(f"/programs/{created['id']}")
    await ven_client.get("/events")

    mine = await api.call("GET", "/messages", params={"client_id": "ven-1"})
    assert [(m["method"], m["path"]) for m in mine] == [
        ("POST", "/auth/token"), ("GET", "/programs"), ("GET", "/events")]
    programs = await api.call("GET", "/messages", params={"path": "/programs"})
    assert [(m["client_id"], m["method"]) for m in programs] == [
        ("ven-1", "GET"), ("bl-1", "POST"), ("bl-1", "GET")]
    posts = await api.call("GET", "/messages", params={"method": "post",
                                                       "client_id": "bl-1"})
    assert [m["path"] for m in posts] == ["/auth/token", "/programs"]
    after = await api.call("GET", "/messages", params={"after": programs[1]["seq"]})
    assert [m["path"] for m in after] == [f"/programs/{created['id']}", "/events"]
    await api.call("GET", "/messages", status=400, params={"after": "later"})


async def test_faults_fail_the_next_matching_requests(http, api, ven_client, make_client):
    other = await make_client("ven-2")
    fault = await api.call("POST", "/faults", status=201, json={
        "status": 503, "count": 2, "method": "GET", "path": "/events", "client_id": "ven-1"})
    assert fault["remaining"] == 2 and fault["after"] is False

    for _ in range(2):
        problem = await ven_client.get("/events", status=503)
        assert problem["title"] == "Service Unavailable"
    # It names a client, so another is not touched; and it is used up.
    assert await other.get("/events") == []
    assert await ven_client.get("/events") == []
    assert await api.call("GET", "/faults") == []

    # The token endpoint can fail too, matched by the client in the form.
    await api.call("POST", "/faults", status=201, json={
        "status": 500, "path": "/auth/token", "client_id": "ven-2"})
    response = await http.post(f"{BASE}/auth/token", headers={
        "Content-Type": "application/x-www-form-urlencoded"},
        data=b"grant_type=client_credentials&client_id=ven-2&client_secret=ven-2-secret")
    assert response.status == 500
    assert response.content_type == "application/problem+json"
    await other.request_token()

    # A 401 fault asks for a token as a real 401 does.
    await api.call("POST", "/faults", status=201, json={"status": 401, "client_id": "ven-1"})
    response = await ven_client.raw("GET", "/programs")
    assert response.status == 401
    assert response.headers["WWW-Authenticate"] == 'Bearer error="invalid_token"'

    await api.call("POST", "/faults", status=201, json={"status": 503, "client_id": "ven-1"})
    await api.call("POST", "/faults", status=201, json={"status": 503, "client_id": "ven-2"})
    await api.call("DELETE", "/faults", status=204, params={"client_id": "ven-1"})
    assert [f["client_id"] for f in await api.call("GET", "/faults")] == ["ven-2"]
    await api.call("DELETE", "/faults", status=204)
    assert await api.call("GET", "/faults") == []

    for body in ({}, {"status": 200}, {"status": 503, "count": 0}, {"status": "503"}):
        await api.call("POST", "/faults", status=400, json=body)


async def test_faults_after_handling_keep_the_change_and_fail_the_answer(
        api, bl_client, ven_client, prog):
    created = await bl_client.post("/events", event(prog["id"]), status=201)
    await ven_client.post("/vens", {"venName": "ven-1"}, status=201)
    await api.call("POST", "/faults", status=201, json={
        "status": 503, "method": "POST", "path": "/reports", "client_id": "ven-1",
        "after": True})
    await ven_client.post("/reports", report(prog["id"], created["id"], "ven-1"), status=503)
    stored = await api.call("GET", "/reports")
    assert [r["eventID"] for r in stored] == [created["id"]]
    assert [r["id"] for r in await ven_client.get("/reports")] == [stored[0]["id"]]
    logged = await api.call("GET", "/messages", params={"path": "/reports",
                                                        "method": "POST"})
    assert [m["status"] for m in logged] == [503]


async def test_expiring_a_clients_tokens_forces_401(api, ven_client, make_client):
    other = await make_client("ven-2")
    await ven_client.get("/programs")
    await other.get("/programs")
    assert (await api.call("GET", "/clients/ven-1"))["tokens"] == 1

    assert await api.call("POST", "/clients/ven-1/expire-tokens") == {"expired": 1}
    assert (await api.call("GET", "/clients/ven-1"))["tokens"] == 0
    response = await ven_client.raw("GET", "/programs")
    assert response.status == 401
    # The log still knows whose token it was.
    logged = await api.call("GET", "/messages", params={"client_id": "ven-1"})
    assert logged[-1]["status"] == 401
    assert await other.get("/programs") == []
    await ven_client.request_token()
    assert await ven_client.get("/programs") == []
    await api.call("POST", "/clients/nobody/expire-tokens", status=404)


async def test_deleting_a_client_revokes_its_tokens(api, ven_client):
    await ven_client.post("/vens", {"venName": "ven-1"}, status=201)
    await api.call("DELETE", "/clients/ven-1", status=204)
    assert (await ven_client.raw("GET", "/programs")).status == 401
    await ven_client.request_token(status=400)
    # The ven stays, without a client.
    assert (await api.call("GET", "/vens/ven-1"))["client_id"] is None
    await api.call("DELETE", "/clients/ven-1", status=404)
    await api.call("GET", "/clients/ven-1", status=404)


async def test_replacing_a_client_revokes_its_tokens_but_keeps_its_ven(api, ven_client):
    ven = await ven_client.post("/vens", {"venName": "ven-1"}, status=201)
    replaced = await api.put_client("ven-1", "new-secret", page_cap=5)
    assert replaced == {"client_id": "ven-1", "role": "ven",
                        "scopes": ["read_all", "write_reports", "write_vens"],
                        "ven_name": "ven-1", "tokens": 0, "token_seconds": None,
                        "page_cap": 5, "filter_events_by_target": True}
    assert (await ven_client.raw("GET", "/programs")).status == 401
    await ven_client.request_token(status=400)
    ven_client.secret = "new-secret"
    await ven_client.request_token()
    assert await ven_client.get("/vens") == [ven]


async def test_client_settings_are_checked(api):
    created = await api.call("PUT", "/clients/c-1", status=201, json={
        "secret": "s", "role": "bl", "scopes": ["read_all"], "token_seconds": 60,
        "page_cap": 50, "filter_events_by_target": False})
    assert created["scopes"] == ["read_all"] and created["role"] == "bl"
    await api.call("PUT", "/clients/c-1", status=200, json={"secret": "s"})
    for body in ({}, {"secret": ""}, {"secret": "s", "role": "admin"},
                 {"secret": "s", "scopes": ["write_all"]}, {"secret": "s", "token_seconds": 0},
                 {"secret": "s", "page_cap": 0}, {"secret": "s", "page_cap": 51},
                 {"secret": "s", "filter_events_by_target": "no"}):
        await api.call("PUT", "/clients/c-2", status=400, json=body)
    assert [c["client_id"] for c in await api.call("GET", "/clients")] == ["c-1"]


async def test_every_response_object_is_schema_valid(bl_client, ven_client):
    created = await bl_client.post("/programs", {
        "programName": "rich", "programLongName": "A rich program", "retailerName": "ACME",
        "retailerLongName": "ACME Electric", "programType": "PRICING_TARIFF",
        "country": "AU", "principalSubdivision": "NSW", "timeZoneOffset": "PT10H",
        "intervalPeriod": {"start": "2026-12-08T00:00:00+10:00", "duration": "P1D"},
        "programDescriptions": [{"URL": "https://example.com/program"}],
        "bindingEvents": False, "localPrice": True,
        "payloadDescriptors": [
            {"objectType": "EVENT_PAYLOAD_DESCRIPTOR", "payloadType": "PRICE",
             "units": "KWH", "currency": "AUD"},
            {"objectType": "REPORT_PAYLOAD_DESCRIPTOR", "payloadType": "USAGE",
             "readingType": "DIRECT_READ", "units": "KWH", "accuracy": 0.5,
             "confidence": 90}],
        "targets": targets(GROUP=["g1"]),
    }, status=201)
    rich_event = await bl_client.post("/events", {
        "programID": created["id"], "eventName": "rich", "priority": 0,
        "targets": targets(GROUP=["g1"]),
        "reportDescriptors": [{"payloadType": "USAGE", "readingType": "DIRECT_READ",
                               "units": "KWH", "targets": targets(RESOURCE_NAME=["site"]),
                               "aggregate": False, "startInterval": -1, "numIntervals": -1,
                               "historical": True, "frequency": -1, "repeat": 1}],
        "payloadDescriptors": [{"objectType": "EVENT_PAYLOAD_DESCRIPTOR",
                                "payloadType": "PRICE", "units": "KWH", "currency": "AUD"}],
        "intervalPeriod": {"start": "2026-12-08T10:00:00.5Z", "duration": "PT30M",
                           "randomizeStart": "PT5M"},
        "intervals": [
            {"id": 0, "payloads": [{"type": "PRICE", "values": [0.17]}]},
            {"id": 1, "intervalPeriod": {"start": "2026-12-08T10:30:00Z", "duration": "PT0S"},
             "payloads": [{"type": "CURVE", "values": [{"x": 1, "y": 2.5}]},
                          {"type": "ALERT_OTHER", "values": ["text", True, 3]}]},
        ],
    }, status=201)
    ven = await ven_client.post("/vens", {"venName": "ven-1", "targets": targets(GROUP=["g1"]),
                                          "attributes": targets(LOCATION=["here"])},
                                status=201)
    await ven_client.post(f"/vens/{ven['id']}/resources", {
        "resourceName": "site", "attributes": targets(KIND=["meter"])}, status=201)
    await ven_client.post("/reports", report(created["id"], rich_event["id"], "ven-1"),
                          status=201)

    for client in (bl_client, ven_client):
        for path in ("/programs", f"/programs/{created['id']}", "/events",
                     f"/events/{rich_event['id']}", "/vens", f"/vens/{ven['id']}",
                     f"/vens/{ven['id']}/resources", "/reports"):
            await client.get(path)
    kinds = {kind for kind, _ in bl_client.seen + ven_client.seen}
    assert kinds == {"PROGRAM", "EVENT", "VEN", "RESOURCE", "REPORT"}


async def test_subscriptions_need_a_token_then_are_not_implemented(http, ven_client,
                                                                   bl_client):
    assert (await http.get(f"{BASE}/subscriptions")).status == 401
    assert (await http.post(f"{BASE}/subscriptions", json={})).status == 401
    for client in (ven_client, bl_client):
        for method, path in (("GET", "/subscriptions"), ("POST", "/subscriptions"),
                             ("PUT", "/subscriptions/sub-1"),
                             ("DELETE", "/subscriptions/sub-1")):
            problem = await client.call(method, path, status=501, json={})
            assert problem["detail"] == "subscriptions are not implemented by this test VTN"


async def test_solarnetwork_is_served_beside_it(http, api):
    response = await http.get("/solarquery/api/v1/sec/datum/mostRecent?nodeId=1&sourceId=a")
    assert response.status == 401
    await api.call("PUT", "/solarnetwork/tokens/abc", status=204, json={"secret": "s"})
    assert await api.call("GET", "/solarnetwork/requests") != []


async def test_healthz(http, api):
    response = await http.get("/healthz")
    assert response.status == 200 and await response.json() == {"ok": True}
    assert await api.call("GET", "/vtn") == {
        "base_path": "/openadr3/3.0.1", "token_path": "/openadr3/3.0.1/auth/token",
        "default_token_seconds": 3600}
