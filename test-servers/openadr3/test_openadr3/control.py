"""The control API: plays the utility's part, and sets the VTN up.

JSON over HTTP under /api, with the token check and errors from
`test_common.control`. The page at / is a thin client for the same API.

Programs, events and vens in bodies and answers are OpenADR 3 wire objects,
checked exactly as the spec API checks a BL write. OAuth clients are the
VTN's own records: their secrets, scopes and behaviour switches. Every
switch belongs to one client, so suites can share the server. Times are
ISO 8601 in UTC.
"""

from __future__ import annotations

import logging
from importlib import resources
from typing import Any

from aiohttp import web
from test_common.control import (InvalidRequest, error, json_response, read_body,
                                 typed_field)

from test_openadr3.model import validate
from test_openadr3.state import (DEFAULT_SCOPES, ROLES, SCOPES, Client, Conflict, Fault, Ven,
                                 Vtn)

log = logging.getLogger("test_openadr3.control")

MAX_PAGE_CAP = 50


def client_json(vtn: Vtn, client: Client) -> dict[str, Any]:
    ven = vtn.ven_of(client)
    return {
        "client_id": client.client_id,
        "role": client.role,
        "scopes": client.scopes,
        "ven_name": ven.name if ven else None,
        "tokens": len(vtn.live_tokens(client.client_id)),
        "token_seconds": client.token_seconds,
        "page_cap": client.page_cap,
        "filter_events_by_target": client.filter_events_by_target,
    }


def ven_json(vtn: Vtn, ven: Ven) -> dict[str, Any]:
    owner = vtn.client_of(ven)
    return {"ven": ven.to_wire(), "client_id": owner.client_id if owner else None,
            "resources": [r.to_wire() for r in ven.resources.values()]}


def fault_json(fault: Fault) -> dict[str, Any]:
    return {"id": fault.id, "status": fault.status, "remaining": fault.remaining,
            "method": fault.method, "path": fault.path, "client_id": fault.client_id,
            "after": fault.after}


def parse_client(client_id: str, body: dict[str, Any]) -> Client:
    secret = typed_field(body, "secret", str)
    if not secret:
        raise InvalidRequest("secret is required")
    role = typed_field(body, "role", str, "ven")
    if role not in ROLES:
        raise InvalidRequest(f"role must be one of {', '.join(ROLES)}")
    scopes = typed_field(body, "scopes", list)
    if scopes is None:
        scopes = list(DEFAULT_SCOPES[role])
    unknown = [s for s in scopes if s not in SCOPES]
    if unknown:
        raise InvalidRequest(f"unknown scopes {unknown}; scopes are {', '.join(SCOPES)}")
    token_seconds = typed_field(body, "token_seconds", int)
    if token_seconds is not None and token_seconds <= 0:
        raise InvalidRequest("token_seconds must be positive")
    page_cap = typed_field(body, "page_cap", int)
    if page_cap is not None and not 1 <= page_cap <= MAX_PAGE_CAP:
        raise InvalidRequest(f"page_cap must be from 1 to {MAX_PAGE_CAP}")
    filtering = typed_field(body, "filter_events_by_target", bool, True)
    return Client(client_id=client_id, secret=secret, role=role, scopes=list(scopes),
                  token_seconds=token_seconds, page_cap=page_cap,
                  filter_events_by_target=filtering)


class ControlApi:
    def __init__(self, vtn: Vtn):
        self.vtn = vtn

    def routes(self) -> list[web.RouteDef]:
        return [
            web.get("/", self.page),
            web.get("/healthz", self.health),
            web.get("/api/vtn", self.describe_vtn),
            web.get("/api/clients", self.list_clients),
            web.get("/api/clients/{client_id}", self.get_client),
            web.put("/api/clients/{client_id}", self.put_client),
            web.delete("/api/clients/{client_id}", self.delete_client),
            web.post("/api/clients/{client_id}/expire-tokens", self.expire_tokens),
            web.get("/api/programs", self.list_programs),
            web.post("/api/programs", self.create_program),
            web.get("/api/programs/{id}", self.get_program),
            web.put("/api/programs/{id}", self.replace_program),
            web.delete("/api/programs/{id}", self.delete_program),
            web.get("/api/events", self.list_events),
            web.post("/api/events", self.create_event),
            web.get("/api/events/{id}", self.get_event),
            web.put("/api/events/{id}", self.replace_event),
            web.delete("/api/events/{id}", self.delete_event),
            web.get("/api/vens", self.list_vens),
            web.get("/api/vens/{ven_name}", self.get_ven),
            web.put("/api/vens/{ven_name}", self.put_ven),
            web.delete("/api/vens/{ven_name}", self.delete_ven),
            web.get("/api/reports", self.list_reports),
            web.get("/api/messages", self.list_messages),
            web.get("/api/faults", self.list_faults),
            web.post("/api/faults", self.add_fault),
            web.delete("/api/faults", self.clear_faults),
        ]

    def named_ven(self, request: web.Request) -> Ven:
        name = request.match_info["ven_name"]
        ven = self.vtn.ven_named(name)
        if ven is None:
            raise KeyError(name)
        return ven

    # -- Handlers -----------------------------------------------------------

    async def page(self, request: web.Request) -> web.Response:
        html = resources.files("test_openadr3").joinpath("static/index.html").read_text()
        return web.Response(text=html, content_type="text/html")

    async def health(self, request: web.Request) -> web.Response:
        return json_response({"ok": True})

    async def describe_vtn(self, request: web.Request) -> web.Response:
        return json_response({
            "base_path": self.vtn.base_path,
            "token_path": self.vtn.token_path,
            "default_token_seconds": self.vtn.default_token_seconds,
        })

    # Clients

    async def list_clients(self, request: web.Request) -> web.Response:
        return json_response([client_json(self.vtn, c) for c in self.vtn.clients.values()])

    async def get_client(self, request: web.Request) -> web.Response:
        return json_response(client_json(self.vtn,
                                         self.vtn.clients[request.match_info["client_id"]]))

    async def put_client(self, request: web.Request) -> web.Response:
        client = parse_client(request.match_info["client_id"], await read_body(request))
        created = self.vtn.put_client(client)
        log.info("%s %s client %s", "added" if created else "replaced", client.role,
                 client.client_id)
        return json_response(client_json(self.vtn, client), status=201 if created else 200)

    async def delete_client(self, request: web.Request) -> web.Response:
        self.vtn.delete_client(request.match_info["client_id"])
        return web.Response(status=204)

    async def expire_tokens(self, request: web.Request) -> web.Response:
        expired = self.vtn.expire_tokens(request.match_info["client_id"])
        return json_response({"expired": expired})

    # Programs

    async def list_programs(self, request: web.Request) -> web.Response:
        return json_response([p.to_wire() for p in self.vtn.programs.values()])

    async def create_program(self, request: web.Request) -> web.Response:
        body = validate("PROGRAM", await read_body(request))
        try:
            program = self.vtn.create_program(body)
        except Conflict as conflict:
            return error(409, str(conflict))
        log.info("created program %s (%s)", program.id, program.name)
        return json_response(program.to_wire(), status=201)

    async def get_program(self, request: web.Request) -> web.Response:
        return json_response(self.vtn.program(request.match_info["id"]).to_wire())

    async def replace_program(self, request: web.Request) -> web.Response:
        body = validate("PROGRAM", await read_body(request))
        try:
            program = self.vtn.replace_program(request.match_info["id"], body)
        except Conflict as conflict:
            return error(409, str(conflict))
        return json_response(program.to_wire())

    async def delete_program(self, request: web.Request) -> web.Response:
        return json_response(self.vtn.delete_program(request.match_info["id"]).to_wire())

    # Events

    async def list_events(self, request: web.Request) -> web.Response:
        program_id = request.query.get("programID")
        return json_response([e.to_wire() for e in self.vtn.events.values()
                              if program_id is None or e.program_id == program_id])

    async def create_event(self, request: web.Request) -> web.Response:
        event = self.vtn.create_event(validate("EVENT", await read_body(request)))
        log.info("created event %s in program %s", event.id, event.program_id)
        return json_response(event.to_wire(), status=201)

    async def get_event(self, request: web.Request) -> web.Response:
        return json_response(self.vtn.event(request.match_info["id"]).to_wire())

    async def replace_event(self, request: web.Request) -> web.Response:
        body = validate("EVENT", await read_body(request))
        return json_response(self.vtn.replace_event(request.match_info["id"], body).to_wire())

    async def delete_event(self, request: web.Request) -> web.Response:
        return json_response(self.vtn.delete_event(request.match_info["id"]).to_wire())

    # Vens

    async def list_vens(self, request: web.Request) -> web.Response:
        return json_response([ven_json(self.vtn, v) for v in self.vtn.vens.values()])

    async def get_ven(self, request: web.Request) -> web.Response:
        return json_response(ven_json(self.vtn, self.named_ven(request)))

    async def put_ven(self, request: web.Request) -> web.Response:
        """Provisions a ven as the BL would. {"client_id"?, "targets"?,
        "attributes"?}; fields left out keep their values, and a null
        client_id leaves the ven with no client."""
        name = request.match_info["ven_name"]
        body = await read_body(request)
        client_id = typed_field(body, "client_id", str)
        client = None
        if client_id is not None:
            client = self.vtn.clients.get(client_id)
            if client is None:
                raise InvalidRequest(f"client {client_id} is not known")
        ven = self.vtn.ven_named(name)
        fields = {**(ven.body if ven else {}), "venName": name}
        for key in ("targets", "attributes"):
            if key in body:
                fields[key] = body[key]
        fields = validate("VEN", fields)
        created = ven is None
        if ven is None:
            ven = self.vtn.create_ven(fields)
        else:
            self.vtn.replace_ven(ven.id, fields)
        if "client_id" in body:
            self.vtn.bind(ven, client)
        log.info("%s ven %s", "provisioned" if created else "updated", name)
        return json_response(ven_json(self.vtn, ven), status=201 if created else 200)

    async def delete_ven(self, request: web.Request) -> web.Response:
        self.vtn.delete_ven(self.named_ven(request).id, with_reports=True)
        return web.Response(status=204)

    # Reports, messages and faults

    async def list_reports(self, request: web.Request) -> web.Response:
        wanted = {k: request.query[k] for k in ("clientName", "eventID", "programID")
                  if k in request.query}
        return json_response([r.to_wire() for r in self.vtn.reports.values()
                              if all(r.body.get(k) == v for k, v in wanted.items())])

    async def list_messages(self, request: web.Request) -> web.Response:
        """?client_id=, ?method=, ?path= (a prefix below the base path) and
        ?after= (a seq) narrow the log, oldest first."""
        query = request.query
        try:
            after = int(query.get("after", "0"))
        except ValueError:
            raise InvalidRequest("after must be a sequence number") from None
        method = query.get("method", "").upper()
        selected = [m for m in self.vtn.log
                    if m["seq"] > after
                    and ("client_id" not in query or m["client_id"] == query["client_id"])
                    and (not method or m["method"] == method)
                    and m["path"].startswith(query.get("path", ""))]
        return json_response(selected)

    async def list_faults(self, request: web.Request) -> web.Response:
        return json_response([fault_json(f) for f in self.vtn.faults])

    async def add_fault(self, request: web.Request) -> web.Response:
        body = await read_body(request)
        status = typed_field(body, "status", int)
        if status is None or not 400 <= status <= 599:
            raise InvalidRequest("status must be an HTTP status from 400 to 599")
        count = typed_field(body, "count", int, 1)
        if count < 1:
            raise InvalidRequest("count must be at least 1")
        fault = self.vtn.add_fault(status, count, method=typed_field(body, "method", str),
                                   path=typed_field(body, "path", str),
                                   client_id=typed_field(body, "client_id", str),
                                   after=bool(typed_field(body, "after", bool, False)))
        log.info("added fault %s", fault_json(fault))
        return json_response(fault_json(fault), status=201)

    async def clear_faults(self, request: web.Request) -> web.Response:
        self.vtn.clear_faults(request.query.get("client_id"))
        return web.Response(status=204)
