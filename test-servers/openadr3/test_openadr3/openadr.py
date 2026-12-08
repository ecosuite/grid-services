"""The OpenADR 3.0.1 API, under the VTN's base path.

Everything a polling VEN uses, and the BL writes for programs and events, is
served the way the 3.0.1 YAML describes it: RFC 3339 timestamps, `skip` and
`limit` that page after filtering, scopes, and per-VEN access control, so a
VEN client sees only its own ven and reports and the events that target it.
Subscriptions are not implemented; they answer 501 once the token checks
out, because the worker polls and has nowhere to receive a webhook.

Every request, the token endpoint's included, is logged with secrets and
tokens redacted, and can be failed by a fault from the control API, before
it is handled or after (a lost answer).
"""

from __future__ import annotations

import json
import logging
import re
from dataclasses import dataclass, field
from functools import partial
from typing import Any, Awaitable, Callable

from aiohttp import web
from test_common.control import InvalidRequest

from test_openadr3 import auth
from test_openadr3.model import Invalid, Problem, problem_body, validate
from test_openadr3.state import (Client, Conflict, Event, Fault, Record, Report, Token, Ven,
                                 Vtn, has_target)

log = logging.getLogger("test_openadr3.openadr")

MAX_LIMIT = 50
INTEGER = re.compile(r"^-?\d+$")
JSON = "application/json"
PROBLEM = "application/problem+json"


@dataclass
class Reply:
    status: int
    body: Any
    content_type: str = JSON
    headers: dict[str, str] = field(default_factory=dict)


@dataclass
class Call:
    """One spec request, with what the VTN worked out about its caller."""

    request: web.Request
    # The path below the base path, such as /events/event-3f2a9c01b7de.
    path: str
    raw: bytes
    token: Token | None = None
    client: Client | None = None
    form: dict[str, str] | None = None
    # A token request, whose body carries the client's secret.
    token_request: bool = False

    def param(self, name: str) -> str:
        return self.request.match_info[name]

    @property
    def query(self):
        return self.request.query

    def json(self) -> Any:
        """The body as JSON. Writes must say they are JSON."""
        content_type = self.request.content_type.lower()
        if content_type != JSON and not content_type.endswith("+json"):
            raise Invalid(f"Content-Type must be {JSON}")
        try:
            return json.loads(self.raw)
        except (ValueError, UnicodeDecodeError):
            raise Invalid("the body is not JSON") from None


def problem(status: int, detail: str, headers: dict[str, str] | None = None) -> Reply:
    return Reply(status, problem_body(status, detail), PROBLEM, dict(headers or {}))


def fault_reply(fault: Fault) -> Reply:
    headers = auth.UNAUTHORIZED_HEADERS if fault.status == 401 else None
    return problem(fault.status, f"fault {fault.id} injected by the test VTN", headers)


Handler = Callable[[Call], Awaitable[Reply]]


class OpenadrEndpoints:
    def __init__(self, vtn: Vtn):
        self.vtn = vtn

    def routes(self) -> list[web.RouteDef]:
        base = self.vtn.base_path
        table: list[tuple[str, str, Handler]] = [
            ("POST", auth.TOKEN_PATH, self.token),
            ("GET", "/programs", self.list_programs),
            ("POST", "/programs", self.create_program),
            ("GET", "/programs/{id}", self.get_program),
            ("PUT", "/programs/{id}", self.replace_program),
            ("DELETE", "/programs/{id}", self.delete_program),
            ("GET", "/events", self.list_events),
            ("POST", "/events", self.create_event),
            ("GET", "/events/{id}", self.get_event),
            ("PUT", "/events/{id}", self.replace_event),
            ("DELETE", "/events/{id}", self.delete_event),
            ("GET", "/vens", self.list_vens),
            ("POST", "/vens", self.create_ven),
            ("GET", "/vens/{id}", self.get_ven),
            ("PUT", "/vens/{id}", self.replace_ven),
            ("DELETE", "/vens/{id}", self.delete_ven),
            ("GET", "/vens/{id}/resources", self.list_resources),
            ("POST", "/vens/{id}/resources", self.create_resource),
            ("GET", "/vens/{id}/resources/{rid}", self.get_resource),
            ("PUT", "/vens/{id}/resources/{rid}", self.replace_resource),
            ("DELETE", "/vens/{id}/resources/{rid}", self.delete_resource),
            ("GET", "/reports", self.list_reports),
            ("POST", "/reports", self.create_report),
            ("GET", "/reports/{id}", self.get_report),
            ("PUT", "/reports/{id}", self.replace_report),
            ("DELETE", "/reports/{id}", self.delete_report),
            ("*", "/subscriptions", self.subscriptions),
            ("*", "/subscriptions/{id}", self.subscriptions),
        ]
        return [web.route(method, f"{base}{path}", partial(self.serve, handler))
                for method, path, handler in table]

    # -- HTTP ---------------------------------------------------------------

    async def serve(self, handler: Handler, request: web.Request) -> web.Response:
        call = Call(request, request.path[len(self.vtn.base_path):], await request.read())
        form_error: auth.TokenError | None = None
        if handler == self.token:
            call.token_request = True
            # A fault can name the client asking for a token.
            try:
                call.form = auth.parse_form(request.content_type, call.raw)
            except auth.TokenError as error:
                form_error = error
            client_id = (call.form or {}).get("client_id")
        else:
            call.token = self.vtn.tokens.get(auth.bearer(request.headers.get("Authorization"))
                                             or "")
            call.client = self.vtn.clients.get(call.token.client_id) if call.token else None
            client_id = call.token.client_id if call.token else None

        fault = self.vtn.take_fault(request.method, call.path, client_id)
        if fault is not None and not fault.after:
            log.info("fault %s fails %s %s", fault.id, request.method, call.path)
            reply = fault_reply(fault)
        else:
            reply = await self.handle(handler, call, form_error)
            if fault is not None:
                log.info("fault %s loses the answer to %s %s", fault.id, request.method,
                         call.path)
                reply = fault_reply(fault)

        self.vtn.record({
            "client_id": client_id,
            "method": request.method,
            "path": call.path,
            "query": {k: request.query.getall(k) for k in dict.fromkeys(request.query)},
            "status": reply.status,
            "request": self.logged_request(call),
            "response": self.logged_response(reply),
        })
        return web.Response(status=reply.status, text=json.dumps(reply.body),
                            content_type=reply.content_type, headers=reply.headers)

    async def handle(self, handler: Handler, call: Call,
                     form_error: auth.TokenError | None) -> Reply:
        try:
            if form_error is not None:
                raise form_error
            if handler != self.token:
                scope = None if handler == self.subscriptions else auth.required_scope(
                    call.request.method, call.path)
                auth.authorize(call.token, call.client, scope)
            return await handler(call)
        except auth.TokenError as refused:
            return Reply(400, refused.body(), headers={"Cache-Control": "no-store"})
        except Problem as refused:
            return problem(refused.status, refused.detail, refused.headers)
        except InvalidRequest as invalid:
            return problem(400, str(invalid))
        except KeyError as missing:
            return problem(404, f"not found: {missing.args[0]}")
        except Conflict as conflict:
            return problem(409, str(conflict))
        except Exception:
            log.exception("failed to handle %s %s", call.request.method, call.path)
            return problem(500, "the test VTN failed; see its log")

    @staticmethod
    def logged_request(call: Call) -> Any:
        if call.form is not None:
            return auth.redact_form(call.form)
        if not call.raw:
            return None
        if call.token_request:
            return auth.redact_unparsed(call.raw)
        try:
            return json.loads(call.raw)
        except (ValueError, UnicodeDecodeError):
            return call.raw.decode(errors="replace")

    @staticmethod
    def logged_response(reply: Reply) -> Any:
        if isinstance(reply.body, dict) and "access_token" in reply.body:
            return {**reply.body, "access_token": auth.REDACTED}
        return reply.body

    # -- Lists --------------------------------------------------------------

    @staticmethod
    def query_int(call: Call, name: str, default: int) -> int:
        text = call.query.get(name)
        if text is None:
            return default
        if not INTEGER.match(text):
            raise Invalid(f"{name} must be an integer")
        value = int(text)
        if value < 0:
            raise Invalid(f"{name} cannot be negative")
        return value

    def page(self, call: Call, records: list[Record]) -> Reply:
        """Filters by targetType and targetValues, then applies skip and
        limit, capped at 50 and at the client's page cap."""
        skip = self.query_int(call, "skip", 0)
        limit = self.query_int(call, "limit", MAX_LIMIT)
        if limit > MAX_LIMIT:
            raise Invalid(f"limit cannot be more than {MAX_LIMIT}")
        if call.client is not None and call.client.page_cap is not None:
            limit = min(limit, call.client.page_cap)
        target_type = call.query.get("targetType")
        target_values = call.query.getall("targetValues", [])
        if bool(target_type) != bool(target_values):
            raise Invalid("targetType and targetValues go together")
        if target_type:
            records = [r for r in records if has_target(r, target_type, target_values)]
        return Reply(200, [r.to_wire() for r in records[skip:skip + limit]])

    @staticmethod
    def matching(call: Call, records: list[Any], **fields: str) -> list[Any]:
        """Records whose body has each query parameter's value, for the
        parameters given."""
        for param, name in fields.items():
            wanted = call.query.get(param)
            if wanted is not None:
                records = [r for r in records if r.body.get(name) == wanted]
        return records

    # -- Auth ---------------------------------------------------------------

    async def token(self, call: Call) -> Reply:
        token, client = auth.issue(self.vtn, call.form or {})
        seconds = client.token_seconds or self.vtn.default_token_seconds
        log.info("issued a token to %s for %s", client.client_id, " ".join(token.scopes))
        return Reply(200, {"access_token": token.value, "token_type": "Bearer",
                           "expires_in": seconds, "scope": " ".join(token.scopes)},
                     headers={"Cache-Control": "no-store", "Pragma": "no-cache"})

    async def subscriptions(self, call: Call) -> Reply:
        raise Problem(501, "subscriptions are not implemented by this test VTN")

    # -- Programs -----------------------------------------------------------

    async def list_programs(self, call: Call) -> Reply:
        return self.page(call, list(self.vtn.programs.values()))

    async def create_program(self, call: Call) -> Reply:
        program = self.vtn.create_program(validate("PROGRAM", call.json()))
        log.info("created program %s (%s)", program.id, program.name)
        return Reply(201, program.to_wire())

    async def get_program(self, call: Call) -> Reply:
        return Reply(200, self.vtn.program(call.param("id")).to_wire())

    async def replace_program(self, call: Call) -> Reply:
        body = validate("PROGRAM", call.json())
        return Reply(200, self.vtn.replace_program(call.param("id"), body).to_wire())

    async def delete_program(self, call: Call) -> Reply:
        return Reply(200, self.vtn.delete_program(call.param("id")).to_wire())

    # -- Events -------------------------------------------------------------

    def visible_event(self, call: Call, event_id: str) -> Event:
        event = self.vtn.event(event_id)
        if not self.vtn.event_visible(event, call.client):
            raise KeyError(event_id)
        return event

    async def list_events(self, call: Call) -> Reply:
        events = self.matching(call, list(self.vtn.events.values()), programID="programID")
        return self.page(call, [e for e in events if self.vtn.event_visible(e, call.client)])

    async def create_event(self, call: Call) -> Reply:
        event = self.vtn.create_event(validate("EVENT", call.json()))
        log.info("created event %s in program %s", event.id, event.program_id)
        return Reply(201, event.to_wire())

    async def get_event(self, call: Call) -> Reply:
        return Reply(200, self.visible_event(call, call.param("id")).to_wire())

    async def replace_event(self, call: Call) -> Reply:
        body = validate("EVENT", call.json())
        return Reply(200, self.vtn.replace_event(call.param("id"), body).to_wire())

    async def delete_event(self, call: Call) -> Reply:
        return Reply(200, self.vtn.delete_event(call.param("id")).to_wire())

    # -- Vens and resources -------------------------------------------------

    def visible_vens(self, call: Call) -> list[Ven]:
        """A VEN client sees its own ven only; BL clients see them all."""
        if call.client is not None and call.client.is_ven:
            own = self.vtn.ven_of(call.client)
            return [own] if own is not None else []
        return list(self.vtn.vens.values())

    def visible_ven(self, call: Call) -> Ven:
        ven_id = call.param("id")
        for ven in self.visible_vens(call):
            if ven.id == ven_id:
                return ven
        raise KeyError(ven_id)

    async def list_vens(self, call: Call) -> Reply:
        return self.page(call, self.matching(call, self.visible_vens(call), venName="venName"))

    async def create_ven(self, call: Call) -> Reply:
        body = validate("VEN", call.json())
        owner = call.client if call.client is not None and call.client.is_ven else None
        ven = self.vtn.create_ven(body, owner)
        log.info("created ven %s (%s)%s", ven.id, ven.name,
                 f" for client {owner.client_id}" if owner else "")
        return Reply(201, ven.to_wire())

    async def get_ven(self, call: Call) -> Reply:
        return Reply(200, self.visible_ven(call).to_wire())

    async def replace_ven(self, call: Call) -> Reply:
        ven = self.visible_ven(call)
        return Reply(200, self.vtn.replace_ven(ven.id, validate("VEN", call.json())).to_wire())

    async def delete_ven(self, call: Call) -> Reply:
        return Reply(200, self.vtn.delete_ven(self.visible_ven(call).id).to_wire())

    async def list_resources(self, call: Call) -> Reply:
        resources = self.matching(call, list(self.visible_ven(call).resources.values()),
                                  resourceName="resourceName")
        return self.page(call, resources)

    async def create_resource(self, call: Call) -> Reply:
        ven = self.visible_ven(call)
        resource = self.vtn.create_resource(ven, validate("RESOURCE", call.json()))
        return Reply(201, resource.to_wire())

    async def get_resource(self, call: Call) -> Reply:
        return Reply(200, self.vtn.resource(self.visible_ven(call), call.param("rid")).to_wire())

    async def replace_resource(self, call: Call) -> Reply:
        ven = self.visible_ven(call)
        body = validate("RESOURCE", call.json())
        return Reply(200, self.vtn.replace_resource(ven, call.param("rid"), body).to_wire())

    async def delete_resource(self, call: Call) -> Reply:
        ven = self.visible_ven(call)
        return Reply(200, self.vtn.delete_resource(ven, call.param("rid")).to_wire())

    # -- Reports ------------------------------------------------------------

    def visible_reports(self, call: Call) -> list[Report]:
        """A VEN client sees the reports under its ven's name; BL clients
        see them all."""
        reports = list(self.vtn.reports.values())
        if call.client is not None and call.client.is_ven:
            own = self.vtn.ven_of(call.client)
            return [r for r in reports if own is not None and r.client_name == own.name]
        return reports

    def visible_report(self, call: Call) -> Report:
        report_id = call.param("id")
        for report in self.visible_reports(call):
            if report.id == report_id:
                return report
        raise KeyError(report_id)

    def check_reporter(self, call: Call, body: dict[str, Any]) -> None:
        """A report is posted under the caller's own ven's name."""
        own = self.vtn.ven_of(call.client)
        if own is None:
            raise Problem(403, "the client has no ven to report as")
        if body["clientName"] != own.name:
            raise Problem(403, f"clientName must be the client's venName, {own.name!r}")

    async def list_reports(self, call: Call) -> Reply:
        reports = self.matching(call, self.visible_reports(call), programID="programID",
                                eventID="eventID", clientName="clientName")
        return self.page(call, reports)

    async def create_report(self, call: Call) -> Reply:
        body = validate("REPORT", call.json())
        self.check_reporter(call, body)
        report = self.vtn.create_report(body)
        log.info("stored report %s (%s) from %s for event %s", report.id,
                 body.get("reportName"), report.client_name, body["eventID"])
        return Reply(201, report.to_wire())

    async def get_report(self, call: Call) -> Reply:
        return Reply(200, self.visible_report(call).to_wire())

    async def replace_report(self, call: Call) -> Reply:
        report = self.visible_report(call)
        body = validate("REPORT", call.json())
        # The BL may correct a report; its owner may not move it to another name.
        if call.client is None or call.client.is_ven:
            self.check_reporter(call, body)
        return Reply(200, self.vtn.replace_report(report.id, body).to_wire())

    async def delete_report(self, call: Call) -> Reply:
        return Reply(200, self.vtn.delete_report(self.visible_report(call).id).to_wire())
