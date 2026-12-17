"""Clients for the test servers' control APIs."""

from __future__ import annotations

import re
from dataclasses import dataclass, field
from datetime import datetime, timedelta
from typing import Any
from urllib.parse import quote

from aiohttp import ClientError, ClientSession, ClientTimeout

# The OpenADR 3 program every VEN here follows.
PROGRAM_NAME = "playground"


class ServerError(Exception):
    """A test server refused a request, or could not be reached."""

    def __init__(self, status: int, message: str):
        super().__init__(message)
        self.status = status


@dataclass
class Sent:
    """An event as the utility sent it."""

    id: str
    text: str
    at: datetime
    start: datetime
    # 0 when the event has no end.
    duration_seconds: float
    cancelled: bool
    # The event as the server holds it.
    native: dict[str, Any]
    # What the VEN answered, oldest first. None if the protocol has no answers.
    answers: list[dict[str, Any]] | None = None
    refused: str | None = None


@dataclass
class VenView:
    """A VEN as its test server knows it."""

    # The path to post its events to.
    send_path: str
    events: list[Sent] = field(default_factory=list)
    # Anything else the page needs to build an event.
    context: dict[str, Any] = field(default_factory=dict)


def ends_at(sent: Sent) -> datetime | None:
    """When the event ends, or None if it has no end."""
    if sent.duration_seconds <= 0:
        return None
    try:
        return sent.start + timedelta(seconds=sent.duration_seconds)
    except OverflowError:
        return None


def parse_time(text: str) -> datetime:
    return datetime.fromisoformat(text.upper().replace("Z", "+00:00"))


def number(value: float) -> str:
    return f"{value:g}" if abs(value) < 1e6 else f"{value:.0f}"


def listed(values: list[Any]) -> str:
    return ", then ".join(number(v) if isinstance(v, (int, float)) else str(v) for v in values)


class TestServer:
    # Stops pytest collecting it because of its name.
    __test__ = False

    protocol: str
    title: str

    def __init__(self, http: ClientSession, url: str, page: str):
        self.http = http
        # For the playground and the worker.
        self.url = url.rstrip("/")
        # For the browser.
        self.page = page

    async def call(self, method: str, path: str, body: Any = None) -> Any:
        try:
            async with self.http.request(method, self.url + path, json=body,
                                         timeout=ClientTimeout(total=5)) as response:
                answer = await response.json() if response.content_type == "application/json" \
                    else await response.text()
        except (ClientError, TimeoutError, ValueError) as problem:
            raise ServerError(502, f"the {self.title} test server did not answer: "
                                   f"{str(problem) or 'timed out'}") from None
        if response.status >= 400:
            message = answer.get("error") if isinstance(answer, dict) else answer
            raise ServerError(response.status, message or f"{method} {path} failed")
        return answer

    async def find(self, path: str) -> Any:
        """Gets `path`, or None if it is not there."""
        try:
            return await self.call("GET", path)
        except ServerError as problem:
            if problem.status == 404:
                return None
            raise

    async def delete(self, path: str) -> None:
        """Deletes `path`, if it is there."""
        try:
            await self.call("DELETE", path)
        except ServerError as problem:
            if problem.status != 404:
                raise

    async def prepare(self, ven: str) -> None:
        """Sets up what the server needs before the VEN can connect."""

    async def view(self, ven: str) -> VenView | None:
        """The VEN and its events, or None if it has not registered."""
        raise NotImplementedError

    async def cancel(self, ven: str, event_id: str) -> None:
        raise NotImplementedError

    async def forget(self, ven: str) -> None:
        """Removes the VEN and its events."""
        raise NotImplementedError


class OpenAdr2b(TestServer):
    protocol = "openadr2b"
    title = "OpenADR 2.0b"

    async def view(self, ven: str) -> VenView | None:
        found = await self.find(f"/api/vens/{ven}")
        if found is None or not found["registered"]:
            return None
        return VenView(f"/api/vens/{ven}/events", [self.sent(e) for e in found["events"]])

    @staticmethod
    def sent(event: dict[str, Any]) -> Sent:
        parts = []
        for signal in event["signals"]:
            values = listed([i["value"] for i in signal["intervals"]])
            if signal["name"] == "SIMPLE":
                parts.append(f"SIMPLE level {values}")
            elif signal["name"] == "ELECTRICITY_PRICE":
                parts.append(f"Price {values} per kWh")
            else:
                parts.append(f"{signal['name']} {values}")
        answers, refused = [], None
        # A VEN answers again when an event changes, so only the last counts.
        for response in event["responses"][-1:]:
            code = response["response_code"]
            ok = response["opt"] == "optIn"
            text = "opted in" if ok else "opted out"
            answers.append({"text": f"{text} ({code})" if code else text, "ok": ok,
                            "at": response["at"]})
            if code and str(code) != "200":
                refused = response["response_description"] or f"code {code}"
        return Sent(id=event["event_id"], text=", ".join(parts),
                    at=parse_time(event["created_at"]), start=parse_time(event["start"]),
                    duration_seconds=event["duration_seconds"],
                    cancelled=event["status"] == "cancelled", native=event,
                    answers=answers, refused=refused)

    async def cancel(self, ven: str, event_id: str) -> None:
        await self.call("POST", f"/api/vens/{ven}/events/{quote(event_id, safe='')}/cancel")

    async def forget(self, ven: str) -> None:
        await self.delete(f"/api/vens/{ven}")


class CsipAus(TestServer):
    protocol = "csipaus"
    title = "CSIP-AUS"

    LIMITS = {"opModExpLimW": "Export limit", "opModImpLimW": "Import limit",
              "opModGenLimW": "Generation limit", "opModLoadLimW": "Load limit"}
    SWITCHES = {"opModConnect": ("Connect", "Disconnect"),
                "opModEnergize": ("Energize", "De-energize")}

    async def view(self, ven: str) -> VenView | None:
        found = await self.find(f"/api/clients/{ven}")
        if found is None or not found["end_devices"]:
            return None
        # Each VEN registers one device.
        device = found["end_devices"][0]
        return VenView(f"/api/clients/{ven}/devices/{device['id']}/controls",
                       [self.sent(c) for c in device["controls"]])

    @classmethod
    def sent(cls, control: dict[str, Any]) -> Sent:
        parts = []
        for name, value in control["base"].items():
            if name in cls.SWITCHES:
                parts.append(cls.SWITCHES[name][0 if value else 1])
            else:
                parts.append(f"{cls.LIMITS.get(name, name)} {number(value)} W")
        return Sent(id=control["mrid"], text=", ".join(parts),
                    at=parse_time(control["created_at"]), start=parse_time(control["start"]),
                    duration_seconds=control["duration_seconds"],
                    cancelled=control["status"] == "cancelled", native=control,
                    answers=[{"text": cls.answer(r), "ok": True, "at": r["at"]}
                             for r in control["responses"]])

    @staticmethod
    def answer(response: dict[str, Any]) -> str:
        name = response["status_name"] or f"status {response['status']}"
        return name.removeprefix("event_").replace("_", " ")

    async def cancel(self, ven: str, event_id: str) -> None:
        view = await self.view(ven)
        control = next((e for e in view.events if e.id == event_id), None) if view else None
        if control is None:
            raise KeyError(event_id)
        await self.call("POST", f"{view.send_path}/{control.native['id']}/cancel")

    async def forget(self, ven: str) -> None:
        await self.delete(f"/api/clients/{ven}")


class OpenAdr3(TestServer):
    protocol = "openadr3"
    title = "OpenADR 3"

    PAYLOADS = {"SIMPLE": ("SIMPLE level", ""), "PRICE": ("Price", " per kWh"),
                "EXPORT_PRICE": ("Export price", " per kWh"),
                "IMPORT_CAPACITY_LIMIT": ("Import limit", " kW"),
                "EXPORT_CAPACITY_LIMIT": ("Export limit", " kW"),
                "DISPATCH_SETPOINT": ("Setpoint", " kW")}

    def __init__(self, http: ClientSession, url: str, page: str):
        super().__init__(http, url, page)
        # OpenADR 3 cancels an event by deleting it. These are kept, with the
        # VENs they were for, so the page can still show them.
        self.deleted: dict[str, tuple[dict[str, Any], set[str]]] = {}

    @staticmethod
    def secret(ven: str) -> str:
        """The VEN's OAuth client secret. Predictable, so it survives a restart."""
        return f"{ven}-secret"

    async def prepare(self, ven: str) -> None:
        if await self.find(f"/api/clients/{ven}") is None:
            await self.call("PUT", f"/api/clients/{ven}", {"secret": self.secret(ven)})
        if await self.program() is None:
            await self.call("POST", "/api/programs", {"programName": PROGRAM_NAME})

    async def program(self) -> dict[str, Any] | None:
        return next((p for p in await self.call("GET", "/api/programs")
                     if p["programName"] == PROGRAM_NAME), None)

    async def view(self, ven: str) -> VenView | None:
        program = await self.program()
        if program is None or await self.find(f"/api/vens/{ven}") is None:
            return None
        events = await self.call("GET", f"/api/events?programID={program['id']}")
        return VenView("/api/events", [
            *(self.sent(e, cancelled=False) for e in events if self.targets(e, ven)),
            *(self.sent(e, cancelled=True) for e, vens in self.deleted.values() if ven in vens),
        ], {"program_id": program["id"]})

    @staticmethod
    def targets(event: dict[str, Any], ven: str) -> bool:
        """Whether the event is for this VEN. Every target has to match."""
        names = {"VEN_NAME": ven, "PROGRAM_NAME": PROGRAM_NAME}
        return all(names.get(t["type"]) in t["values"] for t in event.get("targets") or [])

    @staticmethod
    def seconds(duration: str) -> float:
        """The length of an ISO 8601 duration, or 0 for P9999Y, which is how
        OpenADR 3 writes "no end".
        """
        parts = re.fullmatch(r"P(?:(\d+)Y)?(?:(\d+)M)?(?:(\d+)W)?(?:(\d+)D)?"
                             r"(?:T(?:(\d+)H)?(?:(\d+)M)?(?:(\d+(?:\.\d+)?)S)?)?", duration)
        if parts is None:
            return 0
        units = (31536000, 2592000, 604800, 86400, 3600, 60, 1)
        total = sum(float(n or 0) * unit for n, unit in zip(parts.groups(), units))
        return total if total < 100 * units[0] else 0

    @classmethod
    def sent(cls, event: dict[str, Any], cancelled: bool) -> Sent:
        values: dict[str, list[Any]] = {}
        for interval in event["intervals"]:
            for payload in interval["payloads"]:
                values.setdefault(payload["type"], []).extend(payload["values"])
        parts = []
        for kind, sent in values.items():
            label, unit = cls.PAYLOADS.get(kind, (kind, ""))
            parts.append(f"{label} {listed(sent)}{unit}")
        # An interval without a period of its own uses the event's.
        default = event.get("intervalPeriod") or {}
        periods = [i.get("intervalPeriod") or default for i in event["intervals"]]
        start = (default or next(iter(periods), {})).get("start") or event["createdDateTime"]
        return Sent(id=event["id"], text=", ".join(parts) or "No intervals",
                    at=parse_time(event["createdDateTime"]), start=parse_time(start),
                    duration_seconds=sum(cls.seconds(p.get("duration") or "PT0S")
                                         for p in periods),
                    cancelled=cancelled, native=event)

    async def cancel(self, ven: str, event_id: str) -> None:
        path = f"/api/events/{quote(event_id, safe='')}"
        event = await self.call("GET", path)
        vens = {v["ven"]["venName"] for v in await self.call("GET", "/api/vens")}
        await self.call("DELETE", path)
        self.deleted[event_id] = event, {v for v in vens if self.targets(event, v)}

    async def forget(self, ven: str) -> None:
        only_this = [{"type": "VEN_NAME", "values": [ven]}]
        for event in await self.call("GET", "/api/events"):
            if event.get("targets") == only_this:
                await self.delete(f"/api/events/{event['id']}")
        self.deleted = {i: (event, vens - {ven}) for i, (event, vens) in self.deleted.items()
                        if vens - {ven}}
        await self.delete(f"/api/vens/{ven}")
        await self.delete(f"/api/clients/{ven}")
