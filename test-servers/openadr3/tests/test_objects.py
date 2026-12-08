"""Programs and events as the BL writes them: ids, timestamps, replacement,
deletion and validation."""

import pytest
from support import VTN_TIME, event, program


async def test_created_objects_have_ids_and_rfc3339_timestamps(bl_client):
    created = await bl_client.post("/programs", program(), status=201)
    assert created["id"].startswith("program-") and len(created["id"]) == len("program-") + 12
    assert VTN_TIME.match(created["createdDateTime"])
    assert created["modificationDateTime"] == created["createdDateTime"]
    assert created["objectType"] == "PROGRAM"
    assert await bl_client.get(f"/programs/{created['id']}") == created

    sent = event(created["id"])
    stored = await bl_client.post("/events", sent, status=201)
    assert stored["id"].startswith("event-")
    assert stored["objectType"] == "EVENT"
    # What the client sent comes back as it was sent.
    assert {k: stored[k] for k in sent} == sent


async def test_put_replaces_fields_and_bumps_modification_date_time(bl_client):
    created = await bl_client.post("/programs", program(retailerName="ACME"), status=201)
    replaced = await bl_client.put(f"/programs/{created['id']}", program(programType="TOU"))
    assert "retailerName" not in replaced
    assert replaced["programType"] == "TOU"
    assert replaced["createdDateTime"] == created["createdDateTime"]
    assert replaced["modificationDateTime"] > created["modificationDateTime"]

    sent = event(created["id"], levels=(1, 2), eventName="first")
    stored = await bl_client.post("/events", sent, status=201)
    again = await bl_client.put(f"/events/{stored['id']}", event(created["id"], levels=(3,)))
    assert "eventName" not in again
    assert len(again["intervals"]) == 1
    assert again["modificationDateTime"] > stored["modificationDateTime"]
    assert (await bl_client.get(f"/events/{stored['id']}"))["modificationDateTime"] == \
        again["modificationDateTime"]


async def test_delete_returns_the_deleted_object(bl_client):
    created = await bl_client.post("/programs", program(), status=201)
    stored = await bl_client.post("/events", event(created["id"]), status=201)
    assert await bl_client.delete(f"/events/{stored['id']}") == stored
    await bl_client.get(f"/events/{stored['id']}", status=404)

    other = await bl_client.post("/events", event(created["id"]), status=201)
    assert await bl_client.delete(f"/programs/{created['id']}") == created
    # A program takes its events with it.
    await bl_client.get(f"/events/{other['id']}", status=404)
    assert await bl_client.get("/events") == []


async def test_duplicate_program_names_conflict(bl_client):
    first = await bl_client.post("/programs", program("prog-1"), status=201)
    problem = await bl_client.post("/programs", program("prog-1"), status=409)
    assert "prog-1" in problem["detail"]
    second = await bl_client.post("/programs", program("prog-2"), status=201)
    await bl_client.put(f"/programs/{second['id']}", program("prog-1"), status=409)
    # A program keeps its own name.
    await bl_client.put(f"/programs/{first['id']}", program("prog-1"), status=200)


async def test_events_need_a_known_program(bl_client):
    problem = await bl_client.post("/events", event("program-000000000000"), status=400)
    assert "programID" in problem["detail"]
    created = await bl_client.post("/programs", program(), status=201)
    other = await bl_client.post("/programs", program("prog-2"), status=201)
    stored = await bl_client.post("/events", event(created["id"]), status=201)
    problem = await bl_client.put(f"/events/{stored['id']}", event(other["id"]), status=400)
    assert "programID" in problem["detail"]


def without(body: dict, *path) -> dict:
    """`body` with the field at `path` removed."""
    target = body
    for key in path[:-1]:
        target = target[key]
    del target[path[-1]]
    return body


@pytest.mark.parametrize("change, field", [
    (lambda e: e["intervalPeriod"].update(duration="1 hour"), "intervalPeriod.duration"),
    (lambda e: e["intervalPeriod"].update(start="2026-12-08T10:00:00"), "intervalPeriod.start"),
    (lambda e: e.update(priority=-1), "priority"),
    (lambda e: e.update(priority=True), "priority"),
    (lambda e: e.update(programID="has spaces"), "programID"),
    (lambda e: without(e, "intervals"), "intervals"),
    (lambda e: without(e, "intervals", 0, "id"), "intervals[0].id"),
    (lambda e: e["intervals"][0].update(intervalPeriod={"duration": "PT5M"}),
     "intervals[0].intervalPeriod.start"),
    (lambda e: e["intervals"][0]["payloads"][0].update(values="1"),
     "intervals[0].payloads[0].values"),
    (lambda e: e.update(objectType="PROGRAM"), "objectType"),
    (lambda e: e.update(reportDescriptors=[{"payloadType": "USAGE", "startInterval": 1.5}]),
     "reportDescriptors[0].startInterval"),
])
async def test_invalid_bodies_are_400_problems(bl_client, change, field):
    created = await bl_client.post("/programs", program(), status=201)
    body = event(created["id"])
    change(body)
    problem = await bl_client.post("/events", body, status=400)
    assert problem["detail"].startswith(field), problem
    assert await bl_client.get("/events") == []


async def test_invalid_programs_and_non_json_bodies_are_400_problems(bl_client):
    for body in ({}, {"programName": ""}, {"programName": "x" * 129},
                 {"programName": "p", "timeZoneOffset": "one hour"},
                 {"programName": "p", "payloadDescriptors": [{"objectType": "EVENT"}]}):
        await bl_client.post("/programs", body, status=400)
    response = await bl_client.raw("POST", "/programs", data=b"{not json",
                                   headers={"Content-Type": "application/json"})
    assert response.status == 400
    response = await bl_client.raw("POST", "/programs", data=b'{"programName": "p"}',
                                   headers={"Content-Type": "text/plain"})
    assert response.status == 400


async def test_unknown_ids_are_404(bl_client):
    for path in ("/programs/program-000000000000", "/events/event-000000000000",
                 "/vens/ven-000000000000", "/reports/report-000000000000",
                 "/vens/ven-000000000000/resources"):
        problem = await bl_client.get(path, status=404)
        assert problem["title"] == "Not Found"
    await bl_client.put("/programs/program-000000000000", program(), status=404)
    await bl_client.delete("/events/event-000000000000", status=404)


async def test_unknown_fields_are_dropped(bl_client):
    created = await bl_client.post("/programs", program(colour="green", programType=None,
                                                        id="mine", createdDateTime="then"),
                                   status=201)
    assert "colour" not in created
    assert created["id"] != "mine"
    assert VTN_TIME.match(created["createdDateTime"])
    # A field sent as null comes back as null.
    assert created["programType"] is None
    body = event(created["id"], colour="green")
    body["intervals"][0]["colour"] = "blue"
    stored = await bl_client.post("/events", body, status=201)
    assert "colour" not in stored and "colour" not in stored["intervals"][0]
