"""Vens, their resources, and which events a VEN client may see."""

from support import event, program, targets


async def test_ven_client_creates_and_owns_its_ven(ven_client, api):
    ven = await ven_client.post("/vens", {"venName": "ven-1"}, status=201)
    assert ven["id"].startswith("ven-") and ven["objectType"] == "VEN"
    assert await ven_client.get(f"/vens/{ven['id']}") == ven
    assert await ven_client.get("/vens", params={"venName": "ven-1"}) == [ven]
    provisioned = await api.call("GET", "/vens/ven-1")
    assert provisioned == {"ven": ven, "client_id": "ven-1", "resources": []}
    assert (await api.call("GET", "/clients/ven-1"))["ven_name"] == "ven-1"
    # One ven per VEN client.
    await ven_client.post("/vens", {"venName": "ven-1b"}, status=409)


async def test_duplicate_ven_names_conflict(ven_client, make_client, bl_client):
    await ven_client.post("/vens", {"venName": "ven-1"}, status=201)
    other = await make_client("ven-2")
    problem = await other.post("/vens", {"venName": "ven-1"}, status=409)
    assert "ven-1" in problem["detail"]
    await bl_client.post("/vens", {"venName": "ven-1"}, status=409)
    # The refused client may still create its own.
    await other.post("/vens", {"venName": "ven-2"}, status=201)


async def test_ven_client_sees_only_its_own_ven(ven_client, make_client, bl_client):
    mine = await ven_client.post("/vens", {"venName": "ven-1"}, status=201)
    other_client = await make_client("ven-2")
    theirs = await other_client.post("/vens", {"venName": "ven-2"}, status=201)

    assert await ven_client.get("/vens") == [mine]
    assert await ven_client.get("/vens", params={"venName": "ven-2"}) == []
    await ven_client.get(f"/vens/{theirs['id']}", status=404)
    await ven_client.put(f"/vens/{theirs['id']}", {"venName": "mine-now"}, status=404)
    await ven_client.delete(f"/vens/{theirs['id']}", status=404)
    assert [v["id"] for v in await bl_client.get("/vens")] == [mine["id"], theirs["id"]]

    # A client without a ven sees none.
    lonely = await make_client("ven-3")
    assert await lonely.get("/vens") == []

    # Its own it may change and delete, which leaves it free to create another.
    changed = await ven_client.put(f"/vens/{mine['id']}",
                                   {"venName": "ven-1", "targets": targets(GROUP=["g1"])})
    assert changed["targets"] == targets(GROUP=["g1"])
    await ven_client.delete(f"/vens/{mine['id']}", status=200)
    assert await ven_client.get("/vens") == []
    await ven_client.post("/vens", {"venName": "ven-1"}, status=201)


async def test_resource_names_are_unique_per_ven(ven_client, make_client):
    ven = await ven_client.post("/vens", {"venName": "ven-1"}, status=201)
    path = f"/vens/{ven['id']}/resources"
    site = await ven_client.post(path, {"resourceName": "site"}, status=201)
    assert site["objectType"] == "RESOURCE" and site["venID"] == ven["id"]
    await ven_client.post(path, {"resourceName": "site"}, status=409)
    battery = await ven_client.post(path, {"resourceName": "battery"}, status=201)
    assert await ven_client.get(path) == [site, battery]
    assert await ven_client.get(path, params={"resourceName": "battery"}) == [battery]
    await ven_client.put(f"{path}/{battery['id']}", {"resourceName": "site"}, status=409)
    renamed = await ven_client.put(f"{path}/{battery['id']}", {"resourceName": "battery-2"})
    assert renamed["resourceName"] == "battery-2"
    assert await ven_client.delete(f"{path}/{site['id']}") == site
    await ven_client.get(f"{path}/{site['id']}", status=404)

    # Another ven may use the name, and nobody else sees this ven's resources.
    other_client = await make_client("ven-2")
    other = await other_client.post("/vens", {"venName": "ven-2"}, status=201)
    await other_client.post(f"/vens/{other['id']}/resources", {"resourceName": "battery-2"},
                            status=201)
    await other_client.get(path, status=404)
    await other_client.post(path, {"resourceName": "x"}, status=404)


async def test_ven_sees_only_events_targeting_it(bl_client, ven_client, make_client, prog):
    ven = await ven_client.post("/vens", {"venName": "ven-1",
                                          "targets": targets(GROUP=["g1"])}, status=201)
    await ven_client.post(f"/vens/{ven['id']}/resources", {"resourceName": "site"}, status=201)
    cases = {
        "untargeted": (None, True),
        "empty targets": ([], True),
        "its name": (targets(VEN_NAME=["ven-1", "ven-9"]), True),
        "another name": (targets(VEN_NAME=["ven-2"]), False),
        "its group and name": (targets(GROUP=["g0", "g1"], VEN_NAME=["ven-1"]), True),
        "its group, another name": (targets(GROUP=["g1"], VEN_NAME=["ven-2"]), False),
        "its resource": (targets(RESOURCE_NAME=["site"]), True),
        "its program": (targets(PROGRAM_NAME=["prog-1"]), True),
        "another program": (targets(PROGRAM_NAME=["prog-2"]), False),
        "a type it lacks": (targets(ZONE=["g1"]), False),
    }
    expected = []
    for name, (wanted, visible) in cases.items():
        body = event(prog["id"], eventName=name)
        if wanted is not None:
            body["targets"] = wanted
        await bl_client.post("/events", body, status=201)
        if visible:
            expected.append(name)

    assert [e["eventName"] for e in await ven_client.get("/events")] == expected
    assert [e["eventName"] for e in await ven_client.get(
        "/events", params={"programID": prog["id"]})] == expected
    assert len(await bl_client.get("/events")) == len(cases)
    # A VEN client without a ven sees untargeted events only.
    lonely = await make_client("ven-3")
    assert [e["eventName"] for e in await lonely.get("/events")] == ["untargeted",
                                                                     "empty targets"]


async def test_event_by_id_follows_visibility(bl_client, ven_client, prog):
    await ven_client.post("/vens", {"venName": "ven-1"}, status=201)
    mine = await bl_client.post("/events", event(prog["id"], targets=targets(
        VEN_NAME=["ven-1"])), status=201)
    theirs = await bl_client.post("/events", event(prog["id"], targets=targets(
        VEN_NAME=["ven-2"])), status=201)
    assert (await ven_client.get(f"/events/{mine['id']}"))["id"] == mine["id"]
    await ven_client.get(f"/events/{theirs['id']}", status=404)
    assert (await bl_client.get(f"/events/{theirs['id']}"))["id"] == theirs["id"]


async def test_target_filtering_can_be_turned_off_per_client(bl_client, ven_client,
                                                             make_client, prog):
    await ven_client.post("/vens", {"venName": "ven-1"}, status=201)
    await bl_client.post("/events", event(prog["id"], targets=targets(GROUP=["g9"])),
                         status=201)
    unfiltered = await make_client("ven-2", filter_events_by_target=False)
    await unfiltered.post("/vens", {"venName": "ven-2"}, status=201)
    assert len(await unfiltered.get("/events")) == 1
    assert await ven_client.get("/events") == []


async def test_control_api_provisions_vens_with_targets(api, bl_client, ven_client, prog):
    provisioned = await api.call("PUT", "/vens/ven-1", status=201, json={
        "client_id": "ven-1", "targets": targets(GROUP=["g1"])})
    assert provisioned["client_id"] == "ven-1"
    assert provisioned["ven"]["targets"] == targets(GROUP=["g1"])
    ven_id = provisioned["ven"]["id"]

    found = await ven_client.get("/vens", params={"venName": "ven-1"})
    assert [v["id"] for v in found] == [ven_id]
    await ven_client.post("/vens", {"venName": "ven-1"}, status=409)
    grouped = await bl_client.post("/events", event(prog["id"], targets=targets(
        GROUP=["g1"])), status=201)
    assert [e["id"] for e in await ven_client.get("/events")] == [grouped["id"]]

    # Fields left out keep their values, the client binding included.
    updated = await api.call("PUT", "/vens/ven-1", status=200,
                             json={"targets": targets(GROUP=["g2"])})
    assert updated["client_id"] == "ven-1" and updated["ven"]["id"] == ven_id
    assert updated["ven"]["modificationDateTime"] > provisioned["ven"]["modificationDateTime"]
    assert await ven_client.get("/events") == []

    await api.call("PUT", "/vens/ven-1", status=400, json={"client_id": "nobody"})
    await api.call("PUT", "/vens/ven-1", status=400, json={"targets": [{"type": "GROUP"}]})
    assert [v["ven"]["venName"] for v in await api.call("GET", "/vens")] == ["ven-1"]

    await api.call("DELETE", "/vens/ven-1", status=204)
    await api.call("GET", "/vens/ven-1", status=404)
    assert await ven_client.get("/vens") == []
    assert (await api.call("GET", "/clients/ven-1"))["ven_name"] is None
    await api.call("DELETE", "/vens/ven-1", status=404)


async def test_programs_are_visible_to_every_client(bl_client, ven_client):
    created = await bl_client.post("/programs", program(targets=targets(GROUP=["g9"])),
                                   status=201)
    assert await ven_client.get("/programs") == [created]
