"""Reports the events ask for, read from SolarNetwork and posted to the VTN."""

import uuid
from datetime import datetime, timedelta, timezone
from typing import Any, Iterator

import pytest
from support import Connection, simple, whole_seconds
from test_common.e2e import parse_time, wait_for

NODE_ID = 603


def points(source_id: str) -> list[dict[str, Any]]:
    """What the site measures: energy, growing by one watt-hour a second,
    and constant power, from one stream."""
    return [
        {"point_id": "site-energy", "kind": "energy_real", "units": "Wh",
         "source": {"node_id": NODE_ID, "source_id": source_id, "property": "wattHours",
                    "property_class": "accumulating"}},
        {"point_id": "site-power", "kind": "power_real", "units": "W",
         "source": {"node_id": NODE_ID, "source_id": source_id, "property": "watts",
                    "property_class": "instantaneous"}},
    ]

USAGE = {"payloadType": "USAGE", "units": "KWH"}
EACH_INTERVAL = {"startInterval": 0, "numIntervals": 1, "frequency": 1, "repeat": -1}


def now() -> datetime:
    return whole_seconds(datetime.now(timezone.utc))


def seed_stream(solarnetwork, source_id: str, start: datetime, end: datetime) -> None:
    """A datum every second from `start` to `end`: energy growing by one
    watt-hour a second, and 100 W of power."""
    datums = []
    at = start
    while at < end:
        datums.append({"created": at.isoformat().replace("+00:00", "Z"),
                       "wattHours": 1_000_000 + int(at.timestamp()), "watts": 100.0})
        at += timedelta(seconds=1)
    solarnetwork.set_stream(NODE_ID, source_id, datums)


def seed_around_now(solarnetwork, source_id: str) -> None:
    seed_stream(solarnetwork, source_id, now() - timedelta(minutes=15),
                now() + timedelta(minutes=5))


def payloads(interval: dict[str, Any]) -> dict[str, list]:
    return {p["type"]: p["values"] for p in interval["payloads"]}


@pytest.fixture
def stream(solarnetwork) -> Iterator[str]:
    """The source id of this test's own SolarNetwork stream, so that tests
    against a shared VTN never read each other's datums. Its datums go when
    the test ends."""
    source_id = f"/E2E/OADR3/{uuid.uuid4().hex[:8]}"
    yield source_id
    solarnetwork.set_stream(NODE_ID, source_id, [])


@pytest.fixture
def credentialed(make_connection, program, solarnetwork, stream) -> Connection:
    """A connection with a SolarNetwork token the fake accepts and the
    site's telemetry points, not yet registered, so a test can map report
    points first."""
    token = f"tok-{uuid.uuid4().hex[:8]}"
    secret = uuid.uuid4().hex
    solarnetwork.set_token(token, secret)
    connection: Connection = make_connection(program_name=program["programName"])
    connection.set_data_credential(solarnetwork.worker_facing_url, token, secret)
    connection.add_points(points(stream))
    return connection


@pytest.fixture
def reporting(credentialed) -> Connection:
    """A registered connection that reports USAGE from its energy point."""
    credentialed.add_report_point("USAGE", "site-energy", resource_name="site")
    credentialed.register()
    return credentialed


def short_event(vtn, program: dict, descriptor: dict[str, Any], seconds: int = 4,
                start: datetime | None = None) -> dict[str, Any]:
    """An event of two intervals of `seconds` each, starting now, that asks
    for one report."""
    return vtn.create_event(program["id"], [simple(1), simple(1)], start=start or now(),
                            duration=f"PT{seconds}S", reportDescriptors=[descriptor])


def test_usage_is_reported_after_the_event(reporting, vtn, program, solarnetwork, stream):
    seed_around_now(solarnetwork, stream)

    event = short_event(vtn, program, USAGE)

    report = vtn.wait_for_report(event["id"], reporting.ven_name)
    assert (report["programID"], report["eventID"], report["clientName"]) == (
        program["id"], event["id"], reporting.ven_name)
    assert report["reportName"] == f"{event['id']}-d0-r0"
    assert report["payloadDescriptors"] == [
        {"objectType": "REPORT_PAYLOAD_DESCRIPTOR", "payloadType": "USAGE",
         "readingType": "DIRECT_READ", "units": "KWH"}]
    [resource] = report["resources"]
    assert resource["resourceName"] == "site"
    start = parse_time(event["intervalPeriod"]["start"])
    assert [(i["id"], parse_time(i["intervalPeriod"]["start"]), i["intervalPeriod"]["duration"])
            for i in resource["intervals"]] == [(0, start, "PT4S"),
                                               (1, start + timedelta(seconds=4), "PT4S")]
    for interval in resource["intervals"]:
        values = payloads(interval)
        # Four watt-hours in four seconds.
        assert values["USAGE"] == [pytest.approx(0.004)]
        assert values["DATA_QUALITY"] == ["OK"]

    # What the API sees.
    row = reporting.wait_for_report(lambda r: r["status"] == "sent", "a sent report")
    assert (row["report_name"], row["vtn_report_id"]) == (report["reportName"], report["id"])
    assert row["outcome_unknown"] is False
    assert (row["payload_type"], row["units"], row["resource_name"]) == ("USAGE", "KWH", "site")
    [delivery] = reporting.wait_for_deliveries(1)
    assert delivery["report"] == row["report_name"]
    assert delivery["request_id"] is None
    assert (delivery["status"], delivery["response_code"]) == ("sent", "201")
    assert [(p["interval_id"], p["point_id"], p["quality"]) for p in delivery["payload"]] == [
        (0, "site-energy", "good"), (1, "site-energy", "good")]
    assert delivery["payload"][0]["value"] == pytest.approx(0.004)
    # The worker signed its SolarNetwork requests properly.
    reads = [r for r in solarnetwork.requests() if r["query"].get("sourceId") == stream]
    assert reads and all(r["authorized"] for r in reads), reads


def test_missing_data_is_reported_as_missing(reporting, vtn, program, solarnetwork, stream):
    start = now()
    end = start + timedelta(seconds=8)
    # Nothing was measured during the event; datums resume after it.
    seed_stream(solarnetwork, stream, end + timedelta(seconds=1), end + timedelta(minutes=5))

    event = short_event(vtn, program, USAGE, start=start)

    report = vtn.wait_for_report(event["id"], reporting.ven_name)
    [resource] = report["resources"]
    # No value is made up: only the quality is sent.
    assert [i["payloads"] for i in resource["intervals"]] == [
        [{"type": "DATA_QUALITY", "values": ["MISSING"]}]] * 2
    [delivery] = reporting.wait_for_deliveries(1)
    assert [(p["value"], p["quality"]) for p in delivery["payload"]] == [
        (None, "no_value"), (None, "no_value")]


def test_each_interval_is_reported_when_asked(reporting, vtn, program, solarnetwork, stream):
    seed_around_now(solarnetwork, stream)

    event = short_event(vtn, program, {**USAGE, **EACH_INTERVAL})

    reports = wait_for(lambda: vtn.reports(eventID=event["id"])
                       if len(vtn.reports(eventID=event["id"])) == 2 else None,
                       "both reports", vtn.timeout)
    assert [r["reportName"] for r in reports] == [f"{event['id']}-d0-r0",
                                                  f"{event['id']}-d0-r1"]
    assert [[i["id"] for i in r["resources"][0]["intervals"]] for r in reports] == [[0], [1]]
    rows = wait_for(lambda: [r for r in reporting.reports() if r["status"] == "sent"]
                    if len([r for r in reporting.reports() if r["status"] == "sent"]) == 2
                    else None, "both reports sent", vtn.timeout)
    assert [r["sequence"] for r in rows] == [0, 1]


def test_aggregate_report_uses_aggregated_report(reporting, vtn, program, solarnetwork, stream):
    seed_around_now(solarnetwork, stream)

    event = short_event(vtn, program, {**USAGE, "aggregate": True})

    report = vtn.wait_for_report(event["id"], reporting.ven_name)
    assert [r["resourceName"] for r in report["resources"]] == ["AGGREGATED_REPORT"]


def test_demand_is_reported_in_kw(credentialed, vtn, program, solarnetwork, stream):
    credentialed.add_report_point("DEMAND", "site-power", resource_name="meter")
    credentialed.register()
    seed_around_now(solarnetwork, stream)

    event = short_event(vtn, program, {"payloadType": "DEMAND"})

    report = vtn.wait_for_report(event["id"], credentialed.ven_name)
    assert report["payloadDescriptors"][0]["units"] == "KW"
    [resource] = report["resources"]
    assert resource["resourceName"] == "meter"
    # 100 W throughout.
    assert [payloads(i)["DEMAND"] for i in resource["intervals"]] == [
        [pytest.approx(0.1)]] * 2


def test_forecast_request_is_skipped(registered, vtn, program):
    event = vtn.create_event(program["id"], [simple(1)],
                             reportDescriptors=[{**USAGE, "historical": False}])

    row = registered.wait_for_report(lambda r: r["program_event_id"] == event["id"],
                                     "the planned report")
    assert (row["status"], row["message"]) == ("skipped", "forecast reports are not supported")
    assert row["due_at"] is None
    registered.wait_for_activity(f"Event {event['id']} asks for 1 report(s) this connection "
                                 "will not send")
    assert vtn.reports(eventID=event["id"]) == []


def test_report_points_without_a_credential_are_an_invalid_configuration(make_connection,
                                                                         program):
    connection: Connection = make_connection(program_name=program["programName"])
    connection.add_points(points("/E2E/OADR3/unread"))
    connection.add_report_point("USAGE", "site-energy")

    state = connection.wait_for_state(lambda s: s["config_error"] is not None,
                                      "to report a configuration error")
    assert "no SolarNetwork credential" in state["config_error"]
    assert connection.health() == "invalid_config"


def test_lost_report_answer_is_not_posted_twice(reporting, vtn, program, solarnetwork, stream):
    seed_around_now(solarnetwork, stream)
    # The VTN stores the report, but its answer is lost.
    vtn.add_fault(503, reporting.oauth_client_id, method="POST", path="/reports", after=True)

    event = short_event(vtn, program, USAGE)

    vtn.wait_for_report(event["id"], reporting.ven_name)
    pending = reporting.wait_for_report(lambda r: r["outcome_unknown"],
                                        "a report whose outcome is unknown")
    assert (pending["status"], pending["attempts"]) == ("pending", 1)
    # The retry waits out the first backoff (a minute) and looks for the
    # report on the VTN before posting it again.
    row = reporting.wait_for_report(lambda r: r["status"] == "sent", "the report to be found",
                                    timeout=reporting.api.timeout + 60)
    assert row["message"] == "found on the VTN"
    assert row["outcome_unknown"] is False
    [stored] = vtn.reports(eventID=event["id"])
    assert row["vtn_report_id"] == stored["id"]
    sent = [(m["method"], m["path"], m["status"])
            for m in vtn.messages(reporting.oauth_client_id, path="/reports")]
    assert sent[0] == ("POST", "/reports", 503)
    assert ("GET", "/reports", 200) in sent[1:]
    assert [s for s in sent if s[0] == "POST"] == [("POST", "/reports", 503)]
    [delivery] = reporting.report_deliveries()
    assert (delivery["status"], delivery["response_code"]) == ("failed", "503")


def test_reports_survive_re_registration(reporting, vtn, program, solarnetwork, stream):
    seed_around_now(solarnetwork, stream)
    event = short_event(vtn, program, USAGE, seconds=8)
    pending = reporting.wait_for_report(lambda r: r["program_event_id"] == event["id"],
                                        "the planned report")
    assert pending["status"] == "pending"

    reporting.run("unregister")
    assert reporting.reports()[0]["status"] == "pending"
    reporting.register()

    report = vtn.wait_for_report(event["id"], reporting.ven_name)
    assert report["reportName"] == pending["report_name"]
    row = reporting.wait_for_report(lambda r: r["status"] == "sent", "the report to be sent")
    assert row["id"] == pending["id"]
