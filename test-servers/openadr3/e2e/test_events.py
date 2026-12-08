"""Events from the program to the database."""

import re
from datetime import datetime, timedelta, timezone

from support import iso, requests, simple, whole_seconds
from test_common.e2e import wait_for

LIMIT_DESCRIPTOR = {"objectType": "EVENT_PAYLOAD_DESCRIPTOR",
                    "payloadType": "IMPORT_CAPACITY_LIMIT", "units": "KW"}


def now() -> datetime:
    return whole_seconds(datetime.now(timezone.utc))


def wait_for_poll(connection, vtn, after: int) -> None:
    """Waits for a whole poll that started after `after`: its event listing
    has ended on an empty page."""
    vtn.wait_for_message(connection.oauth_client_id, "GET", "/events", after,
                         lambda m: m["status"] == 200 and m["response"] == [])


def test_event_is_stored_with_level_signals(registered, vtn, program):
    start = now() + timedelta(minutes=2)
    event = vtn.create_event(program["id"], [simple(1), simple(2)], start=start,
                             duration="PT1M", eventName="first", priority=1)

    row = registered.wait_for_event(event["id"])
    assert row["source"] == "program"
    assert row["site_code"] == registered.site_code
    assert row["modification_number"] == 0
    assert row["program_status"] == "pending"
    assert row["start_at"] == start
    assert row["duration_seconds"] == 120
    assert row["start_after_seconds"] is None
    assert row["market_context"] == program["programName"]
    assert row["program_comment"] == "first"
    assert row["response_required"] is False
    assert row["declinable"] is True
    assert row["program_request_id"] is None
    [signal] = row["signals"]
    assert (signal["name"], signal["type"], signal["id"]) == ("SIMPLE", "level", "SIMPLE")
    assert [(i["offset_seconds"], i["duration_seconds"], i["value"])
            for i in signal["intervals"]] == [(0, 60, 1), (60, 60, 2)]
    assert (row["opt"], row["opt_source"]) == ("in", "default")

    detail = registered.event_detail(row["id"])
    assert re.fullmatch(r"[0-9a-f]{64}", detail["content_hash"])
    assert detail["program_id"] == program["id"]
    assert (detail["event_name"], detail["priority"]) == ("first", 1)
    assert detail["ends_at"] == start + timedelta(seconds=120)
    assert detail["refused"] is None
    assert detail["payloads"] == [{"type": "SIMPLE", "signal": "SIMPLE"}]
    assert detail["event"]["id"] == event["id"]
    assert detail["event"]["intervals"] == event["intervals"]
    registered.wait_for_activity("Received events from the program (1 changed, 0 ignored)")


def test_changed_event_bumps_the_modification_number(registered, vtn, program):
    event = vtn.create_event(program["id"], [simple(1)])
    registered.wait_for_event(event["id"])

    vtn.replace_event(event["id"], vtn.event_body(program["id"], [simple(3), simple(2)],
                                                  start=now() + timedelta(minutes=5),
                                                  duration="PT30M"))

    row = registered.wait_for_event(event["id"], lambda r: r["modification_number"] == 1)
    assert row["duration_seconds"] == 3600
    assert [i["value"] for i in row["signals"][0]["intervals"]] == [3, 2]
    assert row["program_status"] == "pending"


def test_deleted_event_is_cancelled(registered, vtn, program):
    event = vtn.create_event(program["id"], [simple(1)])
    registered.wait_for_event(event["id"])
    after = vtn.last_seq()

    vtn.delete_event(event["id"])

    row = registered.wait_for_event(event["id"], lambda r: r["program_status"] == "cancelled",
                                    "to be cancelled")
    assert row["modification_number"] == 0
    # The VEN asked for the event the listing no longer had before ending it.
    [confirmation] = vtn.messages(registered.oauth_client_id, "GET", f"/events/{event['id']}",
                                  after)
    assert confirmation["status"] == 404


def test_ended_event_is_completed(registered, vtn, program):
    event = vtn.create_event(program["id"], [simple(1)], start=now(), duration="PT8S")
    row = registered.wait_for_event(event["id"])
    assert row["program_status"] == "active"

    row = registered.wait_for_event(event["id"], lambda r: r["program_status"] == "completed",
                                    "to be completed")
    assert row["modification_number"] == 0


def test_past_events_are_not_stored_or_logged(connection, vtn, program):
    past = [vtn.create_event(program["id"], [simple(1)],
                             start=now() - timedelta(hours=2), duration="PT1H")
            for _ in range(2)]
    current = vtn.create_event(program["id"], [simple(1)])

    connection.register()

    # The listing that carried the current event carried the past ones too.
    # Its summary is written once the poll is done, after the event's row.
    connection.wait_for_event(current["id"])
    summary = connection.wait_for_activity("Received events from the program")
    assert summary == "Received events from the program (1 changed, 0 ignored)"
    for event in past:
        assert connection.event(event["id"]) is None
        assert not [m for m in connection.activity() if event["id"] in m]


def test_capacity_limits_are_limit_signals_in_watts(make_connection, vtn, program):
    connection = make_connection(program_name=program["programName"],
                                 accepted_payloads=["IMPORT_CAPACITY_LIMIT"])
    connection.register()

    event = vtn.create_event(program["id"], [[{"type": "IMPORT_CAPACITY_LIMIT", "values": [5]}]],
                             payloadDescriptors=[LIMIT_DESCRIPTOR])

    row = connection.wait_for_event(event["id"])
    [signal] = row["signals"]
    assert (signal["name"], signal["type"], signal["id"]) == (
        "import", "limit", "IMPORT_CAPACITY_LIMIT")
    assert [(i["offset_seconds"], i["duration_seconds"], i["value"])
            for i in signal["intervals"]] == [(0, 3600, 5000)]
    assert connection.event_detail(row["id"])["payloads"] == [
        {"type": "IMPORT_CAPACITY_LIMIT", "signal": "import", "units": "KW"}]


def test_unaccepted_limit_refuses_the_event(registered, vtn, program):
    # The connection accepts only SIMPLE; acting on part of the event could
    # hide the limit.
    event = vtn.create_event(program["id"], [[*simple(1), {"type": "IMPORT_CAPACITY_LIMIT",
                                                            "values": [5]}]],
                             payloadDescriptors=[LIMIT_DESCRIPTOR])

    registered.wait_for_activity(f"Ignored event {event['id']} from the program: "
                                 "IMPORT_CAPACITY_LIMIT is not accepted by this connection")
    assert registered.event(event["id"]) is None


def test_unsupported_payload_is_listed_but_the_event_kept(registered, vtn, program):
    event = vtn.create_event(program["id"], [[*simple(2), {"type": "GHG", "values": [0.4]}]])

    row = registered.wait_for_event(event["id"])
    assert [s["name"] for s in row["signals"]] == ["SIMPLE"]
    assert registered.event_detail(row["id"])["payloads"] == [
        {"type": "SIMPLE", "signal": "SIMPLE"},
        {"type": "GHG", "ignored": "not supported by this worker"}]
    registered.wait_for_activity(f"Event {event['id']}: payloads not acted on: "
                                 "GHG (not supported by this worker)")


def test_event_for_another_group_is_ignored(make_connection, vtn, program):
    # The VTN shows this client every event, so the worker's own target
    # check decides.
    connection = make_connection(program_name=program["programName"],
                                 filter_events_by_target=False)
    connection.register()
    after = vtn.last_seq()

    elsewhere = vtn.create_event(program["id"], [simple(1)],
                                 targets=[{"type": "GROUP", "values": ["e2e-other-group"]}])
    untargeted = vtn.create_event(program["id"], [simple(1)])

    connection.wait_for_event(untargeted["id"])
    listed = [e["id"] for m in vtn.messages(connection.oauth_client_id, "GET", "/events",
                                            after)
              if m["path"] == "/events" for e in m["response"]]
    assert elsewhere["id"] in listed
    assert connection.event(elsewhere["id"]) is None
    assert not [m for m in connection.activity() if elsewhere["id"] in m]


def test_event_for_the_vens_group_is_stored(registered, vtn, program):
    group = f"{registered.ven_name}-group"
    vtn.put_ven(registered.ven_name, targets=[{"type": "GROUP", "values": [group]}])

    event = vtn.create_event(program["id"], [simple(1)],
                             targets=[{"type": "GROUP", "values": [group]},
                                      {"type": "VEN_NAME", "values": [registered.ven_name]}])

    row = registered.wait_for_event(event["id"])
    assert row["program_status"] == "pending"


def test_more_than_fifty_events_are_read_through_short_pages(make_connection, vtn, program):
    connection = make_connection(program_name=program["programName"], page_cap=7)
    connection.register()
    start = now() + timedelta(minutes=10)

    events = [vtn.create_event(program["id"], [simple(1)], start=start + timedelta(minutes=i))
              for i in range(60)]

    wait_for(lambda: len(connection.events()) == 60, "all 60 events in the database",
             connection.api.timeout)
    assert {r["program_event_id"] for r in connection.events()} == {e["id"] for e in events}
    after = vtn.last_seq()
    pages = [m for m in vtn.messages(connection.oauth_client_id, "GET", "/events")
             if m["path"] == "/events"]
    assert {len(m["response"]) for m in pages} <= {0, 1, 2, 3, 4, 5, 6, 7}

    gone = events[30]["id"]
    vtn.delete_event(gone)

    connection.wait_for_event(gone, lambda r: r["program_status"] == "cancelled",
                              "to be cancelled")
    [confirmation] = vtn.messages(connection.oauth_client_id, "GET", f"/events/{gone}", after)
    assert confirmation["status"] == 404
    assert [r["program_event_id"] for r in connection.events()
            if r["program_status"] == "cancelled"] == [gone]


def test_expired_token_is_replaced(registered, vtn, program):
    wait_for_poll(registered, vtn, 0)
    after = vtn.last_seq()

    assert vtn.expire_tokens(registered.oauth_client_id) >= 1
    event = vtn.create_event(program["id"], [simple(1)])

    registered.wait_for_event(event["id"])
    sent = vtn.messages(registered.oauth_client_id, after=after)
    refused = next(i for i, m in enumerate(sent) if m["status"] == 401)
    assert ("POST", "/auth/token") in requests(sent[refused:])
    assert "Lost contact with the program" not in " ".join(registered.activity())


def test_forbidden_answer_fetches_a_fresh_token(registered, vtn, program):
    wait_for_poll(registered, vtn, 0)
    after = vtn.last_seq()

    vtn.add_fault(403, registered.oauth_client_id, method="GET", path="/events")
    event = vtn.create_event(program["id"], [simple(1)])

    registered.wait_for_event(event["id"])
    sent = vtn.messages(registered.oauth_client_id, after=after)
    forbidden = next(i for i, m in enumerate(sent) if m["status"] == 403)
    assert (sent[forbidden]["method"], sent[forbidden]["path"]) == ("GET", "/events")
    retried = sent[forbidden + 1:forbidden + 3]
    assert [(m["method"], m["path"], m["status"]) for m in retried] == [
        ("POST", "/auth/token", 200), ("GET", "/events", 200)]
    assert "Lost contact with the program" not in " ".join(registered.activity())


def test_server_errors_are_retried(registered, vtn, program):
    wait_for_poll(registered, vtn, 0)

    vtn.add_fault(503, registered.oauth_client_id, method="GET", path="/events")

    registered.wait_for_activity("Lost contact with the program")
    registered.wait_for_activity("Contact with the program restored")
    event = vtn.create_event(program["id"], [simple(1)])
    registered.wait_for_event(event["id"])


def test_randomized_start_is_passed_on(registered, vtn, program):
    start = now() + timedelta(minutes=2)
    event = vtn.create_event(program["id"], [simple(1)],
                             intervalPeriod={"start": iso(start), "duration": "PT10M",
                                             "randomizeStart": "PT2M"})

    row = registered.wait_for_event(event["id"])
    assert row["start_after_seconds"] == 120
    assert registered.event_detail(row["id"])["ends_at"] == start + timedelta(minutes=12)


def test_opt_out_is_local(registered, vtn, program):
    event = vtn.create_event(program["id"], [simple(1)])
    row = registered.wait_for_event(event["id"])
    after = vtn.last_seq()

    command = registered.run("opt_out", event_id=row["id"])

    assert command["result"] == {"opt": "out", "program_told": False}
    row = registered.event(event["id"])
    assert (row["opt"], row["opt_source"]) == ("out", "operator")
    # OpenADR 3 has no opt answers; the VEN only ever reads.
    assert [m for m in vtn.messages(registered.oauth_client_id, after=after)
            if m["method"] != "GET" and m["path"] != "/auth/token"] == []


def test_paused_connection_opts_out_of_new_events(registered, vtn, program):
    registered.run("pause")
    paused = vtn.create_event(program["id"], [simple(1)])

    row = registered.wait_for_event(paused["id"])
    assert (row["opt"], row["opt_source"]) == ("out", "paused")

    registered.run("resume")
    resumed = vtn.create_event(program["id"], [simple(1)])

    row = registered.wait_for_event(resumed["id"])
    assert (row["opt"], row["opt_source"]) == ("in", "default")


def test_events_signal_grid_services_events(registered, vtn, program, listen):
    events = listen("grid_services_events")

    event = vtn.create_event(program["id"], [simple(1)])
    row = registered.wait_for_event(event["id"])
    events.wait_for(row["id"])

    events.payloads.clear()
    vtn.delete_event(event["id"])
    registered.wait_for_event(event["id"], lambda r: r["program_status"] == "cancelled",
                              "to be cancelled")
    events.wait_for(row["id"])
