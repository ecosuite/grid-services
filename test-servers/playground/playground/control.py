"""The page and its API."""

from __future__ import annotations

import asyncio
import logging
import re
from collections import OrderedDict
from dataclasses import asdict, dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Awaitable, Callable

import psycopg
from aiohttp import web
from test_common.control import InvalidRequest, error, json_response, read_body, typed_field

from playground.servers import Sent, ServerError, TestServer, VenView, ends_at
from playground.worker import AlreadyConnected, Worker, understood

log = logging.getLogger("playground")

STATIC = Path(__file__).with_name("static")

# Connected at start-up if there are no VENs.
DEMO_VENS = {"demo-building": "openadr2b", "demo-workshop": "openadr3",
             "demo-solar-home": "csipaus"}
# Used in URL paths, and as the OAuth client id and site code.
VEN_NAME = re.compile(r"[a-z0-9][a-z0-9-]{0,39}")
# How many event requests to remember.
REQUEST_LIMIT = 500


@web.middleware
async def errors(request: web.Request,
                 handler: Callable[[web.Request], Awaitable[web.StreamResponse]]
                 ) -> web.StreamResponse:
    """Turns exceptions into JSON errors."""
    # Other sites can make a browser POST here, but not as JSON.
    if request.method == "POST" and request.content_type != "application/json":
        return error(415, "send JSON, as application/json")
    try:
        return await handler(request)
    except InvalidRequest as problem:
        return error(400, str(problem))
    except KeyError as missing:
        return error(404, f"not found: {missing.args[0]}")
    except AlreadyConnected as problem:
        return error(409, str(problem))
    except ServerError as problem:
        return error(problem.status, str(problem))
    except psycopg.OperationalError as problem:
        return error(503, f"the worker's database did not answer: {problem}")


async def no_cache(request: web.Request, response: web.StreamResponse) -> None:
    """Has browsers check for new versions of the page's files."""
    response.headers.setdefault("Cache-Control", "no-cache")


@dataclass(frozen=True)
class Request:
    """The request that created an event."""

    method: str
    path: str
    body: dict[str, Any]


class Playground:
    def __init__(self, worker: Worker):
        self.worker = worker
        # By protocol. Set when the application starts.
        self.servers: dict[str, TestServer] = {}
        self.requests: OrderedDict[str, Request] = OrderedDict()
        # Held while connecting or removing a VEN.
        self.changing = asyncio.Lock()

    def routes(self) -> list[web.AbstractRouteDef]:
        return [
            web.get("/", self.page),
            web.static("/static", STATIC),
            web.get("/healthz", self.health),
            web.get("/api/state", self.state),
            web.post("/api/vens", self.connect),
            web.delete("/api/vens/{ven}", self.remove),
            web.post("/api/vens/{ven}/reset", self.reset),
            web.post("/api/vens/{ven}/events", self.send),
            web.post("/api/vens/{ven}/events/{event}/cancel", self.cancel),
            web.post("/api/vens/{ven}/events/{event}/site", self.site),
        ]

    async def set_up(self) -> None:
        """Connects the demo VENs if there are none. Otherwise restores what the
        test servers lost in a restart.
        """
        async with self.changing:
            connections = await self.worker.connections()
            if not connections:
                # Check every server first. If one failed after some VENs were
                # connected, a retry would skip the rest.
                for protocol in DEMO_VENS.values():
                    await self.servers[protocol].call("GET", "/healthz")
                for ven, protocol in DEMO_VENS.items():
                    await self.start(ven, self.servers[protocol])
            for connection in connections:
                server = self.servers[connection["protocol"]]
                await server.prepare(connection["name"])
                if await server.view(connection["name"]) is None:
                    await self.worker.register(connection["id"])

    async def set_up_when_ready(self) -> None:
        while True:
            try:
                await self.set_up()
                return
            except (ServerError, psycopg.OperationalError) as problem:
                log.warning("not ready, trying again: %s", problem)
                await asyncio.sleep(2)

    async def page(self, request: web.Request) -> web.FileResponse:
        return web.FileResponse(STATIC / "index.html")

    async def health(self, request: web.Request) -> web.Response:
        return json_response({"ok": True})

    async def connection(self, request: web.Request) -> tuple[dict[str, Any], TestServer]:
        ven = request.match_info["ven"]
        for connection in await self.worker.connections():
            if connection["name"] == ven:
                return connection, self.servers[connection["protocol"]]
        raise KeyError(ven)

    async def start(self, ven: str, server: TestServer) -> None:
        await server.prepare(ven)
        await self.worker.connect(ven, server)
        log.info("connected %s to the %s test server", ven, server.title)

    async def stop(self, connection: dict[str, Any], server: TestServer) -> None:
        # Fail before removing anything if the server is down.
        await server.call("GET", "/healthz")
        # The worker has to sign in to an OpenADR 3 server to unregister.
        await server.prepare(connection["name"])
        await self.worker.remove(connection["id"])
        await server.forget(connection["name"])
        log.info("removed %s", connection["name"])

    async def connect(self, request: web.Request) -> web.Response:
        """Takes {"name", "protocol"}."""
        body = await read_body(request)
        name = typed_field(body, "name", str, "")
        protocol = typed_field(body, "protocol", str, "")
        if not VEN_NAME.fullmatch(name):
            raise InvalidRequest("a name is up to 40 lower-case letters, numbers and hyphens, "
                                 "and does not start with a hyphen")
        if protocol not in self.servers:
            raise InvalidRequest(f"protocol must be one of {', '.join(self.servers)}")
        async with self.changing:
            if any(c["name"] == name for c in await self.worker.connections()):
                raise AlreadyConnected(f"there is already a VEN called {name}")
            await self.start(name, self.servers[protocol])
        return json_response({"name": name}, status=201)

    async def remove(self, request: web.Request) -> web.Response:
        async with self.changing:
            await self.stop(*await self.connection(request))
        return web.Response(status=204)

    async def reset(self, request: web.Request) -> web.Response:
        """Removes the VEN and its events, and connects it again."""
        async with self.changing:
            connection, server = await self.connection(request)
            await self.stop(connection, server)
            await self.start(connection["name"], server)
        return json_response({"name": connection["name"]})

    async def send(self, request: web.Request) -> web.Response:
        """Passes an event to the VEN's test server, in that server's own JSON."""
        connection, server = await self.connection(request)
        body = await read_body(request)
        view = await server.view(connection["name"])
        if view is None:
            raise InvalidRequest(f"{connection['name']} has not registered yet")
        answer = await server.call("POST", view.send_path, body)
        event_id = answer.get("event_id") or answer.get("mrid") or answer["id"]
        self.requests[event_id] = Request("POST", view.send_path, body)
        while len(self.requests) > REQUEST_LIMIT:
            self.requests.popitem(last=False)
        return json_response({"id": event_id}, status=201)

    async def cancel(self, request: web.Request) -> web.Response:
        connection, server = await self.connection(request)
        await server.cancel(connection["name"], request.match_info["event"])
        return json_response({"id": request.match_info["event"]})

    async def site(self, request: web.Request) -> web.Response:
        """Records what the site did about an event, as Ecosuite would. Takes
        {"did": "started"} or {"did": "finished"}.
        """
        connection, _ = await self.connection(request)
        did = typed_field(await read_body(request), "did", str)
        lifecycle = {"started": "control", "finished": "completed"}.get(did or "")
        if lifecycle is None:
            raise InvalidRequest("did must be started or finished")
        event = request.match_info["event"]
        if not await self.worker.set_lifecycle(connection["id"], event, lifecycle):
            raise KeyError(event)
        return json_response({"id": event})

    async def state(self, request: web.Request) -> web.Response:
        """Everything the page shows."""
        connections = await self.worker.connections()
        ids = [c["id"] for c in connections]
        events, activity, ignored, *sides = await asyncio.gather(
            self.worker.events(ids), self.worker.activity(ids), self.worker.ignored(ids),
            *(self.look(server, [c["name"] for c in connections
                                 if c["protocol"] == server.protocol])
              for server in self.servers.values()))
        up = {server: side is not None for server, side in zip(self.servers, sides)}
        views = {ven: view for side in sides if side for ven, view in side.items()}
        names = {c["id"]: c["name"] for c in connections}
        rows = []
        for c in connections:
            heard = [e for e in events if e["connection_id"] == c["id"]]
            rows += self.join(c, views.get(c["name"]), heard, ignored)
        rows.sort(key=lambda row: row["sent_at"], reverse=True)
        return json_response({
            "servers": [{"protocol": s.protocol, "title": s.title, "page": s.page,
                         "up": up[s.protocol]} for s in self.servers.values()],
            "vens": [self.ven(c, views.get(c["name"])) for c in connections],
            "events": rows[:100],
            "activity": [{"ven": names[a["connection_id"]], "message": a["message"],
                          "at": a["at"], "id": a["id"]} for a in activity],
        })

    async def look(self, server: TestServer,
                   vens: list[str]) -> dict[str, VenView | None] | None:
        """The server's view of each VEN, or None when it is not answering."""
        try:
            if not vens:
                await server.call("GET", "/healthz")
            return dict(zip(vens, await asyncio.gather(*(server.view(v) for v in vens))))
        except ServerError as problem:
            log.debug("%s: %s", server.title, problem)
            return None

    @staticmethod
    def ven(connection: dict[str, Any], view: VenView | None) -> dict[str, Any]:
        health = connection["health"]
        # A healthy connection can still hold an old error.
        problem = None if health in ("healthy", "unregistered") \
            else connection["config_error"] or connection["last_error"]
        return {
            "name": connection["name"], "protocol": connection["protocol"], "health": health,
            "problem": problem,
            "polled_seconds_ago": connection["polled_seconds_ago"],
            "poll_seconds": connection["poll_seconds"],
            "send_path": view.send_path if view else None,
            "context": view.context if view else {},
        }

    def join(self, connection: dict[str, Any], view: VenView | None,
             worker_rows: list[dict[str, Any]],
             ignored: dict[tuple[int, str], str]) -> list[dict[str, Any]]:
        """The VEN's events. Either side can be missing: a server forgets its
        events in a restart, and the worker may not have polled yet.
        """
        sent = {e.id: e for e in view.events} if view else {}
        heard = {e["program_event_id"]: e for e in worker_rows}
        return [self.row(connection["name"], event_id, sent.get(event_id), heard.get(event_id),
                         ignored.get((connection["id"], event_id)))
                for event_id in dict.fromkeys([*sent, *heard])]

    def row(self, ven: str, event_id: str, sent: Sent | None, heard: dict[str, Any] | None,
            ignored: str | None) -> dict[str, Any]:
        """One event, from what its server sent and what the worker heard."""
        refused = (heard and heard["refused"]) or (sent and sent.refused) \
            or (None if heard else ignored)
        start = heard["start_at"] if heard else sent.start
        end = heard["end_at"] if heard else ends_at(sent)
        request = self.requests.get(event_id)
        return {
            "id": event_id, "ven": ven,
            "sent": sent.text if sent else None,
            "sent_at": sent.at if sent else heard["received_at"],
            "start": start, "end": end,
            "state": state_of(sent, heard, refused, start, end),
            "understood": understood(heard["signals"]) if heard else None,
            "refused": refused,
            "withdrawn": bool(heard and heard["program_status"] == "cancelled"),
            "lifecycle": heard["lifecycle"] if heard else None,
            "answers": sent.answers if sent else None,
            "request": asdict(request) if request else None,
            "native": sent.native if sent else None,
        }


def state_of(sent: Sent | None, heard: dict[str, Any] | None, refused: str | None,
             start: datetime, end: datetime | None) -> str:
    """Where an event is now, in one word."""
    if sent and sent.cancelled or heard and heard["program_status"] == "cancelled":
        return "cancelled"
    if heard and heard["program_status"] == "superseded":
        return "superseded"
    if refused:
        return "refused"
    now = datetime.now(timezone.utc)
    if now < start:
        return "upcoming"
    return "active" if end is None or now < end else "finished"
