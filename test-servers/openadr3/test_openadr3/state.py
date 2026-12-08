"""The test VTN's state, kept in memory.

The VTN knows OAuth clients, each a VEN or a business logic (BL) client
with its own secret, scopes and behaviour switches, and the tokens it gave
them. It holds the programs and events the BL side writes, the vens and
resources VEN clients create, and the reports they post. A VEN client owns
at most one ven, which is what it may see and report as.

Every behaviour switch belongs to a client rather than to the server, so
suites that share one VTN cannot change each other's view of it. Nothing
survives a restart.
"""

from __future__ import annotations

import itertools
import secrets
from collections import defaultdict, deque
from dataclasses import dataclass, field
from datetime import datetime, timedelta
from typing import Any, ClassVar, Iterable

from test_openadr3.model import Invalid, now, stamp

LOG_SIZE = 2000
# How long a token stays known after it expires, so that the log can still
# say whose it was.
EXPIRED_TOKEN_MEMORY = timedelta(days=1)

SCOPES = ("read_all", "write_programs", "write_events", "write_reports",
          "write_subscriptions", "write_vens")
DEFAULT_SCOPES = {
    "ven": ["read_all", "write_reports", "write_vens"],
    "bl": ["read_all", "write_programs", "write_events", "write_reports", "write_vens"],
}
ROLES = tuple(DEFAULT_SCOPES)


class Conflict(Exception):
    """A write that clashes with what the VTN holds. Maps to HTTP 409."""


# -- Clients ----------------------------------------------------------------

@dataclass
class Client:
    client_id: str
    secret: str
    role: str = "ven"
    scopes: list[str] = field(default_factory=lambda: list(DEFAULT_SCOPES["ven"]))
    # The ven this client created or was given, if any.
    ven_id: str | None = None
    # Switches. None takes the server's default lifetime, or no cap.
    token_seconds: int | None = None
    page_cap: int | None = None
    filter_events_by_target: bool = True

    @property
    def is_ven(self) -> bool:
        return self.role == "ven"


@dataclass
class Token:
    value: str
    client_id: str
    scopes: list[str]
    expires_at: datetime

    def live(self, at: datetime | None = None) -> bool:
        return (at or now()) < self.expires_at


@dataclass
class Fault:
    """Fails the next `remaining` spec requests that match. With `after`, the
    request is carried out first and only its answer is lost."""

    id: str
    status: int
    remaining: int = 1
    method: str | None = None
    # A prefix of the path below the base path, such as /events.
    path: str | None = None
    client_id: str | None = None
    after: bool = False

    def matches(self, method: str, path: str, client_id: str | None) -> bool:
        return (self.remaining > 0
                and (self.method is None or self.method.upper() == method.upper())
                and (self.path is None or path.startswith(self.path))
                and (self.client_id is None or self.client_id == client_id))


# -- Objects ----------------------------------------------------------------

@dataclass
class Record:
    """An object the API serves: the writable fields a client sent, checked,
    and what the VTN adds."""

    OBJECT_TYPE: ClassVar[str] = ""

    id: str
    seq: int
    body: dict[str, Any]
    created: datetime
    modified: datetime

    def to_wire(self) -> dict[str, Any]:
        return {
            "id": self.id,
            "createdDateTime": stamp(self.created),
            "modificationDateTime": stamp(self.modified),
            "objectType": self.OBJECT_TYPE,
            **self.body,
        }

    @property
    def targets(self) -> list[dict[str, Any]]:
        return self.body.get("targets") or []

    def replace(self, body: dict[str, Any]) -> None:
        self.body = body
        # Strictly later than before, at the millisecond the wire carries.
        self.modified = max(now(), self.modified + timedelta(milliseconds=1))


@dataclass
class Program(Record):
    OBJECT_TYPE: ClassVar[str] = "PROGRAM"

    @property
    def name(self) -> str:
        return self.body["programName"]


@dataclass
class Event(Record):
    OBJECT_TYPE: ClassVar[str] = "EVENT"

    @property
    def program_id(self) -> str:
        return self.body["programID"]


@dataclass
class Resource(Record):
    OBJECT_TYPE: ClassVar[str] = "RESOURCE"

    @property
    def name(self) -> str:
        return self.body["resourceName"]


@dataclass
class Ven(Record):
    OBJECT_TYPE: ClassVar[str] = "VEN"

    resources: dict[str, Resource] = field(default_factory=dict)

    @property
    def name(self) -> str:
        return self.body["venName"]


@dataclass
class Report(Record):
    OBJECT_TYPE: ClassVar[str] = "REPORT"

    @property
    def client_name(self) -> str:
        return self.body["clientName"]


def target_values(entries: Iterable[dict[str, Any]], kind: str) -> set[str]:
    """The string values of every entry of type `kind`."""
    return {v for entry in entries if entry.get("type") == kind
            for v in entry.get("values") or [] if isinstance(v, str)}


def has_target(record: Record, kind: str, values: list[str]) -> bool:
    """Whether the record has a `kind` target with any of `values`."""
    return bool(target_values(record.targets, kind) & set(values))


# -- The VTN ----------------------------------------------------------------

class Vtn:
    def __init__(self, base_path: str = "/openadr3/3.0.1", default_token_seconds: int = 3600):
        self.base_path = base_path
        self.default_token_seconds = default_token_seconds
        self.clients: dict[str, Client] = {}
        self.tokens: dict[str, Token] = {}
        self.programs: dict[str, Program] = {}
        self.events: dict[str, Event] = {}
        self.vens: dict[str, Ven] = {}
        self.reports: dict[str, Report] = {}
        self.faults: list[Fault] = []
        self.log: deque[dict[str, Any]] = deque(maxlen=LOG_SIZE)
        self._seq = itertools.count(1)
        self._ids: set[str] = set()

    @property
    def token_path(self) -> str:
        return f"{self.base_path}/auth/token"

    def new_id(self, kind: str) -> str:
        """event-3f2a9c01b7de; never reused."""
        while True:
            candidate = f"{kind}-{secrets.token_hex(6)}"
            if candidate not in self._ids:
                self._ids.add(candidate)
                return candidate

    def new_record(self, cls: type[Record], body: dict[str, Any]) -> Any:
        at = now()
        return cls(id=self.new_id(cls.OBJECT_TYPE.lower()), seq=next(self._seq), body=body,
                   created=at, modified=at)

    # -- Clients and tokens -------------------------------------------------

    def put_client(self, client: Client) -> bool:
        """Adds or replaces a client; True when it is new. Replacing revokes
        its tokens and keeps its ven."""
        old = self.clients.get(client.client_id)
        if old is not None:
            client.ven_id = old.ven_id
            self.revoke_tokens(client.client_id)
        self.clients[client.client_id] = client
        return old is None

    def delete_client(self, client_id: str) -> None:
        del self.clients[client_id]
        self.revoke_tokens(client_id)

    def issue_token(self, client: Client, scopes: list[str]) -> Token:
        at = now()
        for value in [v for v, t in self.tokens.items()
                      if t.expires_at + EXPIRED_TOKEN_MEMORY < at]:
            del self.tokens[value]
        seconds = client.token_seconds or self.default_token_seconds
        token = Token(value=secrets.token_urlsafe(32), client_id=client.client_id,
                      scopes=scopes, expires_at=at + timedelta(seconds=seconds))
        self.tokens[token.value] = token
        return token

    def live_tokens(self, client_id: str) -> list[Token]:
        at = now()
        return [t for t in self.tokens.values() if t.client_id == client_id and t.live(at)]

    def expire_tokens(self, client_id: str) -> int:
        if client_id not in self.clients:
            raise KeyError(client_id)
        expiring = self.live_tokens(client_id)
        at = now()
        for token in expiring:
            token.expires_at = at
        return len(expiring)

    def revoke_tokens(self, client_id: str) -> None:
        for value in [v for v, t in self.tokens.items() if t.client_id == client_id]:
            del self.tokens[value]

    def ven_of(self, client: Client | None) -> Ven | None:
        if client is None or client.ven_id is None:
            return None
        return self.vens.get(client.ven_id)

    def client_of(self, ven: Ven) -> Client | None:
        return next((c for c in self.clients.values() if c.ven_id == ven.id), None)

    def bind(self, ven: Ven, client: Client | None) -> None:
        """Makes `client` the one client that speaks as `ven`, or none."""
        for other in self.clients.values():
            if other.ven_id == ven.id:
                other.ven_id = None
        if client is not None:
            client.ven_id = ven.id

    # -- Programs -----------------------------------------------------------

    def program(self, program_id: str) -> Program:
        return self.programs[program_id]

    def program_named(self, name: str) -> Program | None:
        return next((p for p in self.programs.values() if p.name == name), None)

    def create_program(self, body: dict[str, Any]) -> Program:
        if self.program_named(body["programName"]) is not None:
            raise Conflict(f"a program named {body['programName']!r} already exists")
        program = self.new_record(Program, body)
        self.programs[program.id] = program
        return program

    def replace_program(self, program_id: str, body: dict[str, Any]) -> Program:
        program = self.program(program_id)
        other = self.program_named(body["programName"])
        if other is not None and other is not program:
            raise Conflict(f"a program named {body['programName']!r} already exists")
        program.replace(body)
        return program

    def delete_program(self, program_id: str) -> Program:
        program = self.programs.pop(program_id)
        for event_id in [e.id for e in self.events.values() if e.program_id == program_id]:
            del self.events[event_id]
        return program

    # -- Events -------------------------------------------------------------

    def event(self, event_id: str) -> Event:
        return self.events[event_id]

    def create_event(self, body: dict[str, Any]) -> Event:
        if body["programID"] not in self.programs:
            raise Invalid(f"programID {body['programID']} is not a known program")
        event = self.new_record(Event, body)
        self.events[event.id] = event
        return event

    def replace_event(self, event_id: str, body: dict[str, Any]) -> Event:
        event = self.event(event_id)
        if body["programID"] != event.program_id:
            raise Invalid("an event's programID cannot change")
        if body["programID"] not in self.programs:
            raise Invalid(f"programID {body['programID']} is not a known program")
        event.replace(body)
        return event

    def delete_event(self, event_id: str) -> Event:
        return self.events.pop(event_id)

    def identity(self, ven: Ven, program: Program | None) -> dict[str, set[str]]:
        """What a ven answers to in event targets, by target type."""
        found: dict[str, set[str]] = defaultdict(set)
        for entry in ven.targets:
            if entry.get("type") not in ("VEN_NAME", "PROGRAM_NAME", "RESOURCE_NAME"):
                found[entry["type"]] |= target_values([entry], entry["type"])
        found["VEN_NAME"] = {ven.name}
        found["PROGRAM_NAME"] = {program.name} if program else set()
        found["RESOURCE_NAME"] = {r.name for r in ven.resources.values()}
        return found

    def event_visible(self, event: Event, client: Client | None) -> bool:
        """Whether a client may see an event.

        BL clients, and VEN clients whose target filtering is off, see every
        event. Otherwise an event without targets is for everyone, and one
        with targets is for a ven that matches every entry: the worker's
        AND rule. A client without a ven sees untargeted events only.
        """
        if client is None or not client.is_ven or not client.filter_events_by_target:
            return True
        if not event.targets:
            return True
        ven = self.ven_of(client)
        if ven is None:
            return False
        identity = self.identity(ven, self.programs.get(event.program_id))
        return all(target_values([entry], entry["type"]) & identity.get(entry["type"], set())
                   for entry in event.targets)

    # -- Vens and resources -------------------------------------------------

    def ven(self, ven_id: str) -> Ven:
        return self.vens[ven_id]

    def ven_named(self, name: str) -> Ven | None:
        return next((v for v in self.vens.values() if v.name == name), None)

    def create_ven(self, body: dict[str, Any], owner: Client | None = None) -> Ven:
        """A new ven. A VEN client that creates one owns it, and may own only one."""
        if self.ven_named(body["venName"]) is not None:
            raise Conflict(f"a ven named {body['venName']!r} already exists")
        if owner is not None and self.ven_of(owner) is not None:
            raise Conflict(f"client {owner.client_id} already has a ven, "
                           f"{self.ven_of(owner).name!r}")
        ven = self.new_record(Ven, body)
        self.vens[ven.id] = ven
        if owner is not None:
            self.bind(ven, owner)
        return ven

    def replace_ven(self, ven_id: str, body: dict[str, Any]) -> Ven:
        ven = self.ven(ven_id)
        other = self.ven_named(body["venName"])
        if other is not None and other is not ven:
            raise Conflict(f"a ven named {body['venName']!r} already exists")
        ven.replace(body)
        return ven

    def delete_ven(self, ven_id: str, with_reports: bool = False) -> Ven:
        """Deletes a ven and its resources, and unbinds its client. With
        `with_reports`, its reports go too."""
        ven = self.vens.pop(ven_id)
        self.bind(ven, None)
        if with_reports:
            for report_id in [r.id for r in self.reports.values() if r.client_name == ven.name]:
                del self.reports[report_id]
        return ven

    def resource(self, ven: Ven, resource_id: str) -> Resource:
        return ven.resources[resource_id]

    def check_resource_name(self, ven: Ven, name: str, resource: Resource | None) -> None:
        if any(r.name == name and r is not resource for r in ven.resources.values()):
            raise Conflict(f"ven {ven.name!r} already has a resource named {name!r}")

    def create_resource(self, ven: Ven, body: dict[str, Any]) -> Resource:
        self.check_resource_name(ven, body["resourceName"], None)
        resource = self.new_record(Resource, {**body, "venID": ven.id})
        ven.resources[resource.id] = resource
        return resource

    def replace_resource(self, ven: Ven, resource_id: str, body: dict[str, Any]) -> Resource:
        resource = self.resource(ven, resource_id)
        self.check_resource_name(ven, body["resourceName"], resource)
        resource.replace({**body, "venID": ven.id})
        return resource

    def delete_resource(self, ven: Ven, resource_id: str) -> Resource:
        return ven.resources.pop(resource_id)

    # -- Reports ------------------------------------------------------------

    def report(self, report_id: str) -> Report:
        return self.reports[report_id]

    def check_report_subject(self, body: dict[str, Any]) -> None:
        if body["programID"] not in self.programs:
            raise Invalid(f"programID {body['programID']} is not a known program")
        event = self.events.get(body["eventID"])
        if event is None:
            raise Invalid(f"eventID {body['eventID']} is not a known event")
        if event.program_id != body["programID"]:
            raise Invalid(f"event {event.id} is not in program {body['programID']}")

    def create_report(self, body: dict[str, Any]) -> Report:
        """Stores a report. There is no duplicate check: a VEN that posts the
        same report twice leaves two."""
        self.check_report_subject(body)
        report = self.new_record(Report, body)
        self.reports[report.id] = report
        return report

    def replace_report(self, report_id: str, body: dict[str, Any]) -> Report:
        report = self.report(report_id)
        self.check_report_subject(body)
        report.replace(body)
        return report

    def delete_report(self, report_id: str) -> Report:
        return self.reports.pop(report_id)

    # -- Faults -------------------------------------------------------------

    def add_fault(self, status: int, count: int = 1, method: str | None = None,
                  path: str | None = None, client_id: str | None = None,
                  after: bool = False) -> Fault:
        fault = Fault(id=self.new_id("fault"), status=status, remaining=count,
                      method=method.upper() if method else None, path=path,
                      client_id=client_id, after=after)
        self.faults.append(fault)
        return fault

    def take_fault(self, method: str, path: str, client_id: str | None) -> Fault | None:
        """Uses up the first fault that matches the request, if any."""
        for fault in self.faults:
            if fault.matches(method, path, client_id):
                fault.remaining -= 1
                if fault.remaining == 0:
                    self.faults.remove(fault)
                return fault
        return None

    def clear_faults(self, client_id: str | None = None) -> None:
        self.faults = [f for f in self.faults
                       if client_id is not None and f.client_id != client_id]

    # -- Log ----------------------------------------------------------------

    def record(self, entry: dict[str, Any]) -> dict[str, Any]:
        entry = {"seq": next(self._seq), "at": now(), **entry}
        self.log.append(entry)
        return entry
