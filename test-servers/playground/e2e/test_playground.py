"""One event over each protocol, through the playground's API."""

from datetime import datetime, timedelta, timezone

import pytest


def openadr3_event(ven: dict, kind: str, value: float, **descriptor) -> dict:
    # Whole seconds, because the worker refuses fractions.
    start = datetime.now(timezone.utc) + timedelta(seconds=1)
    return {
        "programID": ven["context"]["program_id"],
        "targets": [{"type": "VEN_NAME", "values": [ven["name"]]}],
        "payloadDescriptors": [{"objectType": "EVENT_PAYLOAD_DESCRIPTOR", "payloadType": kind,
                                **descriptor}],
        "intervalPeriod": {"start": start.strftime("%Y-%m-%dT%H:%M:%SZ"),
                           "duration": "PT60S"},
        "intervals": [{"id": 0, "payloads": [{"type": kind, "values": [value]}]}],
    }


def signal_event(name: str, kind: str, value: float, **signal) -> dict:
    return {"start_in_seconds": 1, "signals": [
        {"name": name, "type": kind, **signal,
         "intervals": [{"duration_seconds": 60, "value": value}]}]}


def control(**base) -> dict:
    return {"start_in_seconds": 1, "duration_seconds": 60, "base": base}


def answers(event: dict) -> list[str]:
    return [answer["text"] for answer in event["answers"]]


def test_the_page_is_served(playground):
    page = playground.http.get(str(playground.http.base_url).removesuffix("/api/") + "/")
    assert page.status_code == 200 and "<!doctype html>" in page.text
    assert all(server["up"] for server in playground.state()["servers"])


def test_openadr2b(playground, connected):
    ven = connected("openadr2b")["name"]
    event = playground.send(ven, signal_event("SIMPLE", "level", 2))
    row = playground.wait_for_event(ven, event, lambda e: e["answers"], "to be answered")
    assert (row["sent"], row["understood"]) == ("SIMPLE level 2", "level 2")
    assert answers(row) == ["opted in (200)"]

    playground.cancel(ven, event)
    row = playground.wait_for_event(ven, event, lambda e: e["withdrawn"], "to be withdrawn")
    assert row["state"] == "cancelled"


def test_openadr2b_refusal(playground, connected):
    ven = connected("openadr2b")["name"]
    event = playground.send(ven, signal_event(
        "ELECTRICITY_PRICE", "price", 0.45,
        measurement={"name": "currencyPerKWh", "unit": "USD", "scale": "none"}))
    row = playground.wait_for_event(ven, event, lambda e: e["refused"], "to be refused")
    assert "ELECTRICITY_PRICE is not accepted" in row["refused"]
    assert (row["state"], answers(row)) == ("refused", ["opted out (460)"])


def test_openadr3(playground, connected):
    ven = connected("openadr3")
    event = playground.send(ven["name"],
                            openadr3_event(ven, "EXPORT_CAPACITY_LIMIT", 1.5, units="KW"))
    row = playground.wait_for_event(ven["name"], event, lambda e: e["understood"],
                                    "to be understood")
    assert (row["sent"], row["understood"]) == ("Export limit 1.5 kW", "export limit 1500 W")
    assert row["answers"] is None

    # The VTN forgets a deleted event, but the playground still shows it.
    playground.cancel(ven["name"], event)
    row = playground.wait_for_event(ven["name"], event, lambda e: e["withdrawn"],
                                    "to be withdrawn")
    assert (row["state"], row["sent"]) == ("cancelled", "Export limit 1.5 kW")


def test_openadr3_refusal(playground, connected):
    ven = connected("openadr3")
    event = playground.send(ven["name"], openadr3_event(ven, "PRICE", 0.45, units="KWH",
                                                        currency="USD"))
    row = playground.wait_for_event(ven["name"], event, lambda e: e["refused"],
                                    "to be refused")
    assert row["refused"] == "PRICE is not accepted by this connection"
    assert row["state"] == "refused"


def test_csipaus(playground, connected):
    ven = connected("csipaus")["name"]
    event = playground.send(ven, control(opModExpLimW=1500))
    row = playground.wait_for_event(ven, event, lambda e: e["answers"] and e["state"] == "active",
                                    "to be received and start")
    assert (row["sent"], row["understood"]) == ("Export limit 1500 W", "export limit 1500 W")
    assert answers(row) == ["received"]

    for did, heard in (("started", "started"), ("finished", "completed")):
        playground.site(ven, event, did)
        playground.wait_for_event(ven, event, lambda e: heard in answers(e), f"to be {heard}")


def test_csipaus_disconnect(playground, connected):
    ven = connected("csipaus")["name"]
    event = playground.send(ven, control(opModConnect=False))
    row = playground.wait_for_event(ven, event, lambda e: e["understood"], "to be understood")
    assert (row["sent"], row["understood"]) == ("Disconnect", "disconnect")

    playground.cancel(ven, event)
    playground.wait_for_event(ven, event, lambda e: "cancelled" in answers(e),
                              "to have its cancellation answered")


@pytest.mark.parametrize("protocol", ["openadr2b", "openadr3", "csipaus"])
def test_reset(playground, connected, protocol):
    """The VEN comes back under its name, registered and without its event."""
    ven = connected(protocol)
    body = {"openadr2b": lambda: signal_event("SIMPLE", "level", 1),
            "openadr3": lambda: openadr3_event(ven, "SIMPLE", 1),
            "csipaus": lambda: control(opModImpLimW=3000)}[protocol]
    event = playground.send(ven["name"], body())
    playground.wait_for_event(ven["name"], event, lambda e: e["understood"], "to be understood")

    playground.reset(ven["name"])
    ven = playground.wait_for_ven(ven["name"])
    assert (ven["name"], event) not in [(e["ven"], e["id"]) for e in playground.state()["events"]]
    again = playground.send(ven["name"], body())
    playground.wait_for_event(ven["name"], again, lambda e: e["understood"],
                              "to be understood after the reset")
