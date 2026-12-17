"""The page's API, with a fake worker and test servers."""

import re
from datetime import datetime, timedelta, timezone

import pytest
from aiohttp import web

from playground.control import Playground, errors, no_cache, state_of
from playground.servers import Sent, ServerError, VenView

NOW = datetime.now(timezone.utc)
MINUTE = timedelta(minutes=1)


class FakeServer:
    def __init__(self, protocol):
        self.protocol = self.title = protocol
        self.page = "http://127.0.0.1"
        self.calls = []
        self.down = False
        self.events = []

    async def call(self, method, path, body=None):
        if self.down:
            raise ServerError(502, f"the {self.title} test server did not answer")
        self.calls.append((method, path, body))
        return {"event_id": "ev-1"}

    async def view(self, ven):
        await self.call("GET", f"/{ven}")
        return VenView(f"/api/vens/{ven}/events", self.events)


class FakeWorker:
    def __init__(self):
        self.rows = [{"id": i, "name": name, "protocol": protocol, "health": "healthy",
                      "last_error": "an old error", "config_error": None,
                      "polled_seconds_ago": 1.0, "poll_seconds": 2}
                     for i, (name, protocol) in enumerate(
                         [("site-1", "openadr2b"), ("site-2", "openadr3")], 1)]
        self.heard = []
        self.refusals = {}

    async def connections(self):
        return self.rows

    async def events(self, ids):
        return self.heard

    async def activity(self, ids):
        return [{"id": 1, "connection_id": 1, "message": "Registered", "at": NOW}]

    async def ignored(self, ids):
        return self.refusals


@pytest.fixture
def worker():
    return FakeWorker()


@pytest.fixture
def servers():
    return {p: FakeServer(p) for p in ("openadr2b", "openadr3")}


@pytest.fixture
async def http(aiohttp_client, worker, servers):
    playground = Playground(worker)
    playground.servers = servers
    app = web.Application(middlewares=[errors])
    app.add_routes(playground.routes())
    app.on_response_prepare.append(no_cache)
    return await aiohttp_client(app)


def sent(**fields):
    return Sent(**{"id": "ev-1", "text": "SIMPLE level 2", "at": NOW, "start": NOW - MINUTE,
                   "duration_seconds": 600, "cancelled": False, "native": {}, **fields})


def heard(**fields):
    return {"connection_id": 1, "program_event_id": "ev-1", "start_at": NOW - MINUTE,
            "end_at": NOW + MINUTE, "signals": [], "lifecycle": "received",
            "program_status": "active", "received_at": NOW, "refused": None, **fields}


async def state(http):
    answer = await http.get("/api/state")
    assert answer.status == 200
    return await answer.json()


async def test_the_page_and_its_files_are_served(http):
    page = await (await http.get("/")).text()
    files = re.findall(r'(?:href|src)="(static/[^"]+)"', page)
    assert files
    for path in files:
        answer = await http.get(f"/{path}")
        assert answer.status == 200, path
        assert answer.headers["Cache-Control"] == "no-cache"


async def test_an_event_goes_to_its_own_server(http, servers):
    body = {"start_in_seconds": 5}
    answer = await http.post("/api/vens/site-1/events", json=body)
    assert (answer.status, await answer.json()) == (201, {"id": "ev-1"})
    assert servers["openadr2b"].calls[-1] == ("POST", "/api/vens/site-1/events", body)
    assert servers["openadr3"].calls == []

    servers["openadr2b"].events = [sent()]
    [event] = (await state(http))["events"]
    assert event["request"] == {"method": "POST", "path": "/api/vens/site-1/events",
                                "body": body}


async def test_only_json_is_taken(http, servers):
    """Other sites can make a browser POST here, but not as JSON."""
    answer = await http.post("/api/vens/site-1/events", data="{}",
                             headers={"Content-Type": "text/plain"})
    assert answer.status == 415
    assert servers["openadr2b"].calls == []


async def test_unknown_and_unusable_vens(http):
    assert (await http.post("/api/vens/nope/events", json={})).status == 404
    assert (await http.delete("/api/vens/nope")).status == 404
    for name in ("", "Site", "-a", "a/b", "a" * 41):
        answer = await http.post("/api/vens", json={"name": name, "protocol": "openadr2b"})
        assert answer.status == 400, name
    answer = await http.post("/api/vens", json={"name": "site-3", "protocol": "dnp3"})
    assert answer.status == 400
    answer = await http.post("/api/vens", json={"name": "site-1", "protocol": "openadr2b"})
    assert answer.status == 409


async def test_a_server_that_is_down(http, servers, worker):
    """The rest of the page still works."""
    servers["openadr2b"].down = True
    worker.heard = [heard()]
    page = await state(http)
    assert {s["protocol"]: s["up"] for s in page["servers"]} \
        == {"openadr2b": False, "openadr3": True}
    assert [v["send_path"] is None for v in page["vens"]] == [True, False]
    assert (page["events"][0]["sent"], page["events"][0]["answers"]) == (None, None)
    assert (await http.post("/api/vens/site-1/events", json={})).status == 502


async def test_a_reset_with_the_server_down_keeps_the_ven(http, servers, worker):
    removed = []
    worker.remove = removed.append
    servers["openadr2b"].down = True
    for answer in (await http.post("/api/vens/site-1/reset", json={}),
                   await http.delete("/api/vens/site-1")):
        assert answer.status == 502
    assert removed == []


async def test_both_sides_of_an_event_are_one_row(http, servers, worker):
    servers["openadr2b"].events = [sent(answers=[])]
    page = await state(http)
    assert (page["events"][0]["understood"], page["events"][0]["state"]) == (None, "active")

    worker.heard = [heard(signals=[{"name": "SIMPLE", "type": "level",
                                    "intervals": [{"value": 2}]}])]
    [event] = (await state(http))["events"]
    assert (event["sent"], event["understood"]) == ("SIMPLE level 2", "level 2")


async def test_an_ignored_event_says_why(http, servers, worker):
    servers["openadr3"].events = [sent(id="event-9")]
    worker.refusals = {(2, "event-9"): "PRICE is not accepted"}
    [event] = (await state(http))["events"]
    assert (event["refused"], event["state"]) == ("PRICE is not accepted", "refused")


async def test_an_old_error_is_not_shown_once_healthy(http, worker):
    assert (await state(http))["vens"][0]["problem"] is None
    worker.rows[0]["health"] = "error"
    assert (await state(http))["vens"][0]["problem"] == "an old error"


@pytest.mark.parametrize("ours, theirs, refused, start, end, expected", [
    (sent(), None, None, NOW + MINUTE, None, "upcoming"),
    (sent(), None, None, NOW - MINUTE, NOW + MINUTE, "active"),
    (sent(), None, None, NOW - MINUTE, None, "active"),
    (sent(), None, None, NOW - 2 * MINUTE, NOW - MINUTE, "finished"),
    (sent(), None, "why", NOW - MINUTE, None, "refused"),
    (sent(cancelled=True), None, None, NOW - MINUTE, None, "cancelled"),
    (None, heard(program_status="cancelled"), None, NOW - MINUTE, None, "cancelled"),
    (None, heard(program_status="superseded"), None, NOW - MINUTE, None, "superseded"),
])
def test_states(ours, theirs, refused, start, end, expected):
    assert state_of(ours, theirs, refused, start, end) == expected
