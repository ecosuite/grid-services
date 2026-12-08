"""Reports as a VEN posts them: under its own name, about a known event."""

import pytest
from support import event, program, report


@pytest.fixture
async def ven(ven_client) -> dict:
    return await ven_client.post("/vens", {"venName": "ven-1"}, status=201)


@pytest.fixture
async def subject(bl_client, prog) -> tuple[str, str]:
    """(programID, eventID) of an event to report on."""
    created = await bl_client.post("/events", event(prog["id"]), status=201)
    return prog["id"], created["id"]


async def test_ven_posts_a_report_under_its_own_name(ven_client, ven, subject):
    sent = report(*subject, "ven-1")
    assert "objectType" not in sent
    stored = await ven_client.post("/reports", sent, status=201)
    assert stored["objectType"] == "REPORT" and stored["id"].startswith("report-")
    assert {k: stored[k] for k in sent} == sent
    assert await ven_client.get(f"/reports/{stored['id']}") == stored
    assert await ven_client.get("/reports", params={"eventID": subject[1],
                                                    "clientName": "ven-1"}) == [stored]


async def test_report_under_another_name_is_403(ven_client, ven, make_client, subject):
    problem = await ven_client.post("/reports", report(*subject, "ven-2"), status=403)
    assert "ven-1" in problem["detail"]
    lonely = await make_client("ven-2")
    problem = await lonely.post("/reports", report(*subject, "ven-2"), status=403)
    assert "no ven" in problem["detail"]


async def test_report_for_an_unknown_event_is_400(ven_client, ven, subject):
    problem = await ven_client.post("/reports", report(subject[0], "event-000000000000",
                                                       "ven-1"), status=400)
    assert "eventID" in problem["detail"]
    problem = await ven_client.post("/reports", report("program-000000000000", subject[1],
                                                       "ven-1"), status=400)
    assert "programID" in problem["detail"]
    # The schema's required fields.
    body = report(*subject, "ven-1")
    del body["resources"]
    await ven_client.post("/reports", body, status=400)


async def test_report_event_must_be_in_its_program(bl_client, ven_client, ven, subject):
    other = await bl_client.post("/programs", program("prog-2"), status=201)
    problem = await ven_client.post("/reports", report(other["id"], subject[1], "ven-1"),
                                    status=400)
    assert "not in program" in problem["detail"]


async def test_ven_reads_only_its_own_reports(ven_client, ven, make_client, bl_client,
                                              subject):
    mine = await ven_client.post("/reports", report(*subject, "ven-1"), status=201)
    other_client = await make_client("ven-2")
    await other_client.post("/vens", {"venName": "ven-2"}, status=201)
    theirs = await other_client.post("/reports", report(*subject, "ven-2"), status=201)

    assert await ven_client.get("/reports") == [mine]
    assert await ven_client.get("/reports", params={"clientName": "ven-2"}) == []
    await ven_client.get(f"/reports/{theirs['id']}", status=404)
    await ven_client.delete(f"/reports/{theirs['id']}", status=404)
    assert await other_client.get("/reports") == [theirs]
    assert [r["id"] for r in await bl_client.get(
        "/reports", params={"eventID": subject[1]})] == [mine["id"], theirs["id"]]

    # A VEN may correct its own report, but not move it to another name.
    await ven_client.put(f"/reports/{mine['id']}", report(*subject, "ven-2"), status=403)
    corrected = await ven_client.put(f"/reports/{mine['id']}",
                                     report(*subject, "ven-1", reportName="again"))
    assert corrected["reportName"] == "again"


async def test_control_api_lists_reports(api, ven_client, ven, subject):
    # Posting the same report twice stores it twice: there is no 409.
    first = await ven_client.post("/reports", report(*subject, "ven-1"), status=201)
    second = await ven_client.post("/reports", report(*subject, "ven-1"), status=201)
    listed = await api.call("GET", "/reports")
    assert [r["id"] for r in listed] == [first["id"], second["id"]]
    assert listed[0]["reportName"] == listed[1]["reportName"]
    assert await api.call("GET", "/reports", params={"eventID": subject[1],
                                                     "clientName": "ven-1",
                                                     "programID": subject[0]}) == listed
    assert await api.call("GET", "/reports", params={"clientName": "ven-2"}) == []

    # Deleting the ven through the control API takes its reports with it.
    await api.call("DELETE", "/vens/ven-1", status=204)
    assert await api.call("GET", "/reports") == []
