"""How each test server's events read on the page."""

import pytest

from playground.servers import PROGRAM_NAME, CsipAus, OpenAdr2b, OpenAdr3, ends_at
from playground.worker import site_id, understood

AT = "2026-12-16T01:00:00Z"


def openadr2b(responses=(), **signal):
    return OpenAdr2b.sent({
        "event_id": "ev-1", "created_at": AT, "start": AT, "duration_seconds": 60,
        "status": "active", "responses": list(responses),
        "signals": [{"name": "SIMPLE", "intervals": [{"value": 2}], **signal}]})


def answer(opt, code, description="OK"):
    return {"opt": opt, "response_code": code, "response_description": description, "at": AT}


def test_openadr2b_text():
    assert openadr2b().text == "SIMPLE level 2"
    assert openadr2b(intervals=[{"value": 1}, {"value": 3}]).text == "SIMPLE level 1, then 3"
    assert openadr2b(name="ELECTRICITY_PRICE", intervals=[{"value": 0.45}]).text \
        == "Price 0.45 per kWh"


def test_openadr2b_answers():
    assert openadr2b().answers == []
    accepted = openadr2b([answer("optIn", 200)])
    assert accepted.answers[0]["text"] == "opted in (200)" and accepted.refused is None
    refused = openadr2b([answer("optIn", 200), answer("optOut", 460, "not accepted")])
    assert [a["text"] for a in refused.answers] == ["opted out (460)"]
    assert refused.refused == "not accepted"
    # Opting out later, with no code, is not a refusal.
    opted_out = openadr2b([answer("optIn", 200), answer("optOut", None, "economic")])
    assert opted_out.answers[0]["text"] == "opted out" and opted_out.refused is None


def test_csipaus_text_and_answers():
    sent = CsipAus.sent({
        "id": 1, "mrid": "AB", "created_at": AT, "start": AT, "duration_seconds": 60,
        "status": "active", "base": {"opModExpLimW": 1500, "opModConnect": False},
        "responses": [{"status": 1, "status_name": "event_received", "at": AT},
                      {"status": 99, "status_name": None, "at": AT}]})
    assert sent.text == "Export limit 1500 W, Disconnect"
    assert [a["text"] for a in sent.answers] == ["received", "status 99"]


def openadr3_event(**fields):
    return {"id": "event-1", "createdDateTime": AT,
            "intervalPeriod": {"start": AT, "duration": "PT5M"},
            "intervals": [{"id": 0, "payloads": [{"type": "EXPORT_CAPACITY_LIMIT",
                                                  "values": [1.5]}]}], **fields}


def test_openadr3_text_and_times():
    sent = OpenAdr3.sent(openadr3_event(), cancelled=False)
    assert (sent.text, sent.duration_seconds, sent.answers) == ("Export limit 1.5 kW", 300, None)
    # Two intervals of the event's own length.
    two = [{"id": i, "payloads": [{"type": "SIMPLE", "values": [i]}]} for i in (1, 2)]
    sent = OpenAdr3.sent(openadr3_event(intervals=two), cancelled=True)
    assert (sent.text, sent.duration_seconds) == ("SIMPLE level 1, then 2", 600)
    assert sent.cancelled


@pytest.mark.parametrize("duration, seconds", [
    ("PT60S", 60), ("PT1H30M", 5400), ("P1DT1S", 86401), ("PT0S", 0), ("P9999Y", 0)])
def test_openadr3_durations(duration, seconds):
    assert OpenAdr3.seconds(duration) == seconds


def test_an_event_without_an_end():
    endless = openadr3_event(intervalPeriod={"start": AT, "duration": "P9999Y"})
    assert ends_at(OpenAdr3.sent(endless, cancelled=False)) is None


@pytest.mark.parametrize("fields", [
    {"intervals": [], "intervalPeriod": None},
    {"intervalPeriod": {"start": "2026-12-16t01:00:00z", "duration": "PT1M"}},
    {"intervalPeriod": {"start": "9999-12-31T23:59:00Z", "duration": "PT1H"}}])
def test_odd_openadr3_events_are_still_shown(fields):
    """The VTN accepts these, so they must not break the page."""
    sent = OpenAdr3.sent(openadr3_event(**fields), cancelled=False)
    ends_at(sent)
    assert sent.text


async def test_a_deleted_openadr3_event_stays_with_its_vens():
    class Vtn(OpenAdr3):
        events = [openadr3_event(targets=None)]
        vens = ["site-1", "site-2"]

        async def call(self, method, path, body=None):
            if method == "DELETE":
                self.events = []
                return None
            if path == "/api/programs":
                return [{"id": "p", "programName": PROGRAM_NAME}]
            if path == "/api/vens":
                return [{"ven": {"venName": v}} for v in self.vens]
            return self.events[0] if path == "/api/events/event-1" else self.events

    vtn = Vtn(None, "http://vtn", "http://vtn")
    await vtn.cancel("site-1", "event-1")
    await vtn.forget("site-1")
    assert (await vtn.view("site-1")).events == []
    assert [e.cancelled for e in (await vtn.view("site-2")).events] == [True]
    assert (await vtn.view("connected-later")).events == []


def test_openadr3_targets():
    def for_site_1(targets):
        return OpenAdr3.targets({"targets": targets}, "site-1")

    ven = {"type": "VEN_NAME", "values": ["site-1", "site-2"]}
    assert for_site_1(None) and for_site_1([]) and for_site_1([ven])
    assert for_site_1([ven, {"type": "PROGRAM_NAME", "values": [PROGRAM_NAME]}])
    assert not for_site_1([{"type": "VEN_NAME", "values": ["site-2"]}])
    # Every target has to match.
    assert not for_site_1([ven, {"type": "GROUP", "values": ["north"]}])


def test_understood():
    def signal(name, kind, *values):
        return {"name": name, "type": kind, "intervals": [{"value": v} for v in values]}

    assert understood([signal("SIMPLE", "level", 2)]) == "level 2"
    assert understood([signal("export", "limit", 1500), signal("connect", "switch", 0)]) \
        == "export limit 1500 W, disconnect"
    assert understood([signal("max_output", "limit", 50)]) == "max output limit 50 %"


def test_a_name_always_has_the_same_site():
    assert site_id("site-1") == site_id("site-1") != site_id("site-2")
