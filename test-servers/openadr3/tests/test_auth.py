"""The token endpoint, bearer tokens and scopes."""

from datetime import timedelta

from support import BASE, event, report

from test_openadr3.model import now

TOKEN_PATH = f"{BASE}/auth/token"
FORM = {"Content-Type": "application/x-www-form-urlencoded"}


async def post_form(http, form: str):
    response = await http.post(TOKEN_PATH, data=form.encode(), headers=FORM)
    return response, await response.json()


async def test_token_is_issued_for_form_encoded_client_credentials(http, api, ven_client):
    body = await ven_client.request_token()
    assert body["token_type"] == "Bearer"
    assert body["expires_in"] == 3600
    assert body["scope"] == "read_all write_reports write_vens"
    assert body["access_token"]
    assert await ven_client.get("/programs") == []

    # Values are percent-encoded; a space may come as %20 or as +.
    await api.put_client("site 1", "s3cret with spaces&more")
    for form in ("grant_type=client_credentials&client_id=site%201"
                 "&client_secret=s3cret%20with%20spaces%26more",
                 "grant_type=client_credentials&client_id=site+1"
                 "&client_secret=s3cret+with+spaces%26more"):
        response, body = await post_form(http, form)
        assert response.status == 200, body
        assert response.headers["Cache-Control"] == "no-store"
        assert response.content_type == "application/json"


async def test_token_request_must_be_form_encoded(http, ven_client):
    response = await http.post(TOKEN_PATH, json={
        "grant_type": "client_credentials", "client_id": "ven-1", "client_secret": "ven-secret"})
    assert response.status == 400
    assert (await response.json())["error"] == "invalid_request"


async def test_missing_grant_type_is_invalid_request(http, ven_client):
    response, body = await post_form(http, "client_id=ven-1&client_secret=ven-secret")
    assert (response.status, body["error"]) == (400, "invalid_request")


async def test_other_grant_types_are_unsupported(http, ven_client):
    response, body = await post_form(
        http, "grant_type=password&client_id=ven-1&client_secret=ven-secret")
    assert (response.status, body["error"]) == (400, "unsupported_grant_type")


async def test_unknown_client_or_wrong_secret_is_400_invalid_client(http, ven_client):
    body = await ven_client.request_token(secret="wrong", status=400)
    assert body["error"] == "invalid_client"
    response, body = await post_form(
        http, "grant_type=client_credentials&client_id=nobody&client_secret=ven-secret")
    assert (response.status, body["error"]) == (400, "invalid_client")
    # HTTP Basic client authentication is not supported.
    response = await http.post(TOKEN_PATH, data=b"grant_type=client_credentials",
                               headers={**FORM, "Authorization": "Basic dmVuLTE6dmVuLXNlY3JldA=="})
    assert response.status == 400
    assert (await response.json())["error"] == "invalid_request"


async def test_requested_scopes_must_be_the_clients(ven_client):
    body = await ven_client.request_token(scope="read_all")
    assert body["scope"] == "read_all"
    await ven_client.get("/programs", status=200)
    problem = await ven_client.post("/vens", {"venName": "ven-1"}, status=403)
    assert problem["detail"] == "needs scope write_vens"

    body = await ven_client.request_token(scope="read_all write_programs", status=400)
    assert body["error"] == "invalid_scope"


async def test_token_lifetime_follows_the_client(api, ven_client, make_client):
    assert (await ven_client.request_token())["expires_in"] == 3600
    short = await make_client("ven-2", token_seconds=5)
    assert (await short.request_token())["expires_in"] == 5
    assert (await api.call("GET", "/clients/ven-2"))["token_seconds"] == 5


async def test_requests_without_a_token_get_401_with_www_authenticate(http):
    for headers in ({}, {"Authorization": "Bearer not-a-token"},
                    {"Authorization": "Basic dmVuLTE6dmVuLXNlY3JldA=="}):
        response = await http.get(f"{BASE}/programs", headers=headers)
        assert response.status == 401
        assert response.headers["WWW-Authenticate"] == 'Bearer error="invalid_token"'
        assert response.content_type == "application/problem+json"
        body = await response.json()
        assert body["status"] == 401 and body["title"] == "Unauthorized"


async def test_expired_tokens_get_401(vtn, ven_client):
    await ven_client.get("/programs", status=200)
    vtn.tokens[ven_client.access_token].expires_at = now() - timedelta(seconds=1)
    response = await ven_client.raw("GET", "/programs")
    assert response.status == 401
    assert response.headers["WWW-Authenticate"] == 'Bearer error="invalid_token"'
    assert (await response.json())["detail"] == "the bearer token has expired"


async def test_missing_scope_gets_403(ven_client):
    problem = await ven_client.post("/programs", {"programName": "mine"}, status=403)
    assert problem["detail"] == "needs scope write_programs"
    assert problem["title"] == "Forbidden"


async def test_bl_client_writes_programs_events_and_reports(bl_client, ven_client):
    program = await bl_client.post("/programs", {"programName": "prog-1"}, status=201)
    created = await bl_client.post("/events", event(program["id"]), status=201)
    program = await bl_client.put(f"/programs/{program['id']}",
                                  {"programName": "prog-1", "programLongName": "Program one"})
    assert program["programLongName"] == "Program one"
    changed = await bl_client.put(f"/events/{created['id']}",
                                  event(program["id"], levels=(2,)))
    assert changed["intervals"][0]["payloads"][0]["values"] == [2]

    ven = await ven_client.post("/vens", {"venName": "ven-1"}, status=201)
    posted = await ven_client.post("/reports",
                                   report(program["id"], created["id"], ven["venName"]),
                                   status=201)
    assert [r["id"] for r in await bl_client.get("/reports")] == [posted["id"]]
    corrected = await bl_client.put(f"/reports/{posted['id']}", report(
        program["id"], created["id"], ven["venName"], reportName="corrected"))
    assert corrected["reportName"] == "corrected"
    await bl_client.delete(f"/reports/{posted['id']}", status=200)
    assert await bl_client.get("/reports") == []

    await bl_client.delete(f"/events/{created['id']}", status=200)
    await bl_client.delete(f"/programs/{program['id']}", status=200)
    assert await bl_client.get("/programs") == []
