"""The two sides the tests play: `OpenadrClient` is an OpenADR 3 client (a
VEN or the BL) that fetches a token and calls the spec API with it, and
`ControlClient` the operator, through the control API.

Every object the spec API returns goes through `check_object`, an
independent reading of the 3.0.1 YAML's schemas (required fields, objectID
pattern, RFC 3339 timestamps, durations, valuesMaps and objectType), so a
test fails when the VTN serves something a strict VEN would reject.
"""

from __future__ import annotations

import re
from datetime import datetime, timedelta, timezone
from typing import Any
from urllib.parse import quote

TOKEN = "test-token"
BASE = "/openadr3/3.0.1"
OBJECT_ID = re.compile(r"^[a-zA-Z0-9_-]{1,128}$")
VTN_TIME = re.compile(r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z$")
CLIENT_TIME = re.compile(r"^\d{4}-\d{2}-\d{2}[Tt]\d{2}:\d{2}:\d{2}(\.\d+)?([Zz]|[+-]\d{2}:\d{2})$")
DURATION = re.compile(r"^(-?)P(?=\d|T\d)(?:(\d+)Y)?(?:(\d+)M)?(?:(\d+)([DW]))?"
                      r"(?:T(?:(\d+)H)?(?:(\d+)M)?(?:(\d+(?:\.\d+)?)S)?)?$")


# -- Schema checks ----------------------------------------------------------

def check_values_map(entry: Any) -> None:
    assert isinstance(entry, dict), entry
    assert isinstance(entry["type"], str) and 1 <= len(entry["type"]) <= 128, entry
    assert isinstance(entry["values"], list), entry
    for value in entry["values"]:
        if isinstance(value, dict):
            assert set(value) == {"x", "y"}, value
        else:
            assert isinstance(value, (int, float, str, bool)), value


def check_values_maps(entries: Any) -> None:
    if entries is not None:
        assert isinstance(entries, list), entries
        for entry in entries:
            check_values_map(entry)


def check_interval_period(period: Any) -> None:
    if period is None:
        return
    assert CLIENT_TIME.match(period["start"]), period
    for name in ("duration", "randomizeStart"):
        if period.get(name) is not None:
            assert DURATION.match(period[name]), period


def check_intervals(intervals: Any) -> None:
    assert isinstance(intervals, list), intervals
    for interval in intervals:
        assert isinstance(interval["id"], int) and not isinstance(interval["id"], bool)
        assert -2**31 <= interval["id"] < 2**31
        check_interval_period(interval.get("intervalPeriod"))
        assert isinstance(interval["payloads"], list)
        check_values_maps(interval["payloads"])


def check_payload_descriptor(descriptor: Any, kinds: tuple[str, ...]) -> None:
    assert isinstance(descriptor["payloadType"], str), descriptor
    assert descriptor.get("objectType") in (None, *kinds), descriptor
    if descriptor.get("confidence") is not None:
        assert 0 <= descriptor["confidence"] <= 100


REQUIRED = {
    "PROGRAM": ("programName",),
    "EVENT": ("programID", "intervals"),
    "VEN": ("venName",),
    "RESOURCE": ("resourceName",),
    "REPORT": ("programID", "eventID", "clientName", "resources"),
}


def check_object(kind: str, obj: Any) -> None:
    """Asserts that `obj` is a schema-valid OpenADR 3.0.1 `kind` as the VTN
    serves it."""
    assert isinstance(obj, dict), obj
    assert OBJECT_ID.match(obj["id"]), obj
    assert VTN_TIME.match(obj["createdDateTime"]), obj
    assert VTN_TIME.match(obj["modificationDateTime"]), obj
    assert obj["modificationDateTime"] >= obj["createdDateTime"], obj
    assert obj["objectType"] == kind, obj
    for name in REQUIRED[kind]:
        assert obj.get(name) is not None, f"{kind} lacks {name}: {obj}"
    check_values_maps(obj.get("targets"))
    check_values_maps(obj.get("attributes"))
    if kind == "PROGRAM":
        assert 1 <= len(obj["programName"]) <= 128
        check_interval_period(obj.get("intervalPeriod"))
        if obj.get("timeZoneOffset") is not None:
            assert DURATION.match(obj["timeZoneOffset"])
        for descriptor in obj.get("payloadDescriptors") or []:
            check_payload_descriptor(descriptor, ("EVENT_PAYLOAD_DESCRIPTOR",
                                                  "REPORT_PAYLOAD_DESCRIPTOR"))
    elif kind == "EVENT":
        assert OBJECT_ID.match(obj["programID"])
        if obj.get("priority") is not None:
            assert isinstance(obj["priority"], int) and obj["priority"] >= 0
        check_interval_period(obj.get("intervalPeriod"))
        check_intervals(obj["intervals"])
        for descriptor in obj.get("payloadDescriptors") or []:
            check_payload_descriptor(descriptor, ("EVENT_PAYLOAD_DESCRIPTOR",))
        for descriptor in obj.get("reportDescriptors") or []:
            assert isinstance(descriptor["payloadType"], str)
            check_values_maps(descriptor.get("targets"))
    elif kind == "RESOURCE":
        assert OBJECT_ID.match(obj["venID"])
    elif kind == "REPORT":
        assert OBJECT_ID.match(obj["programID"]) and OBJECT_ID.match(obj["eventID"])
        for descriptor in obj.get("payloadDescriptors") or []:
            check_payload_descriptor(descriptor, ("REPORT_PAYLOAD_DESCRIPTOR",))
        for resource in obj["resources"]:
            assert 1 <= len(resource["resourceName"]) <= 128
            check_interval_period(resource.get("intervalPeriod"))
            check_intervals(resource["intervals"])


# Which kind of object each collection holds.
KINDS = {"programs": "PROGRAM", "events": "EVENT", "vens": "VEN", "reports": "REPORT",
         "resources": "RESOURCE"}


def kind_of(path: str) -> str | None:
    segments = [s for s in path.split("?")[0].split("/") if s]
    for segment in reversed(segments):
        if segment in KINDS:
            return KINDS[segment]
    return None


# -- Clients ----------------------------------------------------------------

class OpenadrClient:
    """An OAuth client calling the spec API with its own token."""

    def __init__(self, http, client_id: str, secret: str):
        self.http = http
        self.client_id = client_id
        self.secret = secret
        self.access_token: str | None = None
        # Every object the VTN returned, as (kind, object).
        self.seen: list[tuple[str, dict[str, Any]]] = []

    async def request_token(self, scope: str | None = None, status: int = 200,
                            secret: str | None = None) -> dict[str, Any]:
        form = (f"grant_type=client_credentials&client_id={quote(self.client_id, safe='')}"
                f"&client_secret={quote(secret or self.secret, safe='')}")
        if scope is not None:
            form += f"&scope={quote(scope, safe='')}"
        response = await self.http.post(
            f"{BASE}/auth/token", data=form.encode(),
            headers={"Content-Type": "application/x-www-form-urlencoded"})
        body = await response.json()
        assert response.status == status, f"token: {response.status} {body}"
        if status == 200:
            assert response.headers["Cache-Control"] == "no-store"
            self.access_token = body["access_token"]
        return body

    async def raw(self, method: str, path: str, **kwargs: Any):
        if self.access_token is None:
            await self.request_token()
        headers = {"Authorization": f"Bearer {self.access_token}",
                   "Accept": "application/json", **kwargs.pop("headers", {})}
        return await self.http.request(method, f"{BASE}{path}", headers=headers, **kwargs)

    async def call(self, method: str, path: str, status: int | None = None,
                   **kwargs: Any) -> Any:
        response = await self.raw(method, path, **kwargs)
        body = await response.json(content_type=None)
        if status is not None:
            assert response.status == status, f"{method} {path}: {response.status} {body}"
        elif response.status >= 400:
            raise AssertionError(f"{method} {path}: {response.status} {body}")
        if response.status >= 400:
            assert response.content_type == "application/problem+json", response.content_type
            assert body["status"] == response.status and body["detail"], body
            return body
        assert response.content_type == "application/json"
        kind = kind_of(path)
        if kind is not None:
            for obj in body if isinstance(body, list) else [body]:
                check_object(kind, obj)
                self.seen.append((kind, obj))
        return body

    async def get(self, path: str, status: int | None = None, params: Any = None) -> Any:
        """`params` is a dict, or a list of pairs to repeat a parameter."""
        return await self.call("GET", path, status, params=params)

    async def post(self, path: str, body: Any, status: int | None = None) -> Any:
        return await self.call("POST", path, status, json=body)

    async def put(self, path: str, body: Any, status: int | None = None) -> Any:
        return await self.call("PUT", path, status, json=body)

    async def delete(self, path: str, status: int | None = None) -> Any:
        return await self.call("DELETE", path, status)


class ControlClient:
    def __init__(self, http):
        self.http = http

    async def call(self, method: str, path: str, status: int | None = None,
                   **kwargs: Any) -> Any:
        response = await self.http.request(method, f"/api{path}",
                                           headers={"Authorization": f"Bearer {TOKEN}"},
                                           **kwargs)
        text = await response.text()
        if status is not None:
            assert response.status == status, f"{method} {path}: {response.status} {text}"
        elif response.status >= 400:
            raise AssertionError(f"{method} {path}: {response.status} {text}")
        return await response.json() if text and response.content_type.endswith("json") \
            else None

    async def put_client(self, client_id: str, secret: str = "secret", **fields: Any) -> Any:
        return await self.call("PUT", f"/clients/{client_id}",
                               json={"secret": secret, **fields})


# -- Objects ----------------------------------------------------------------

def iso(at: datetime) -> str:
    return at.astimezone(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def program(name: str = "prog-1", **fields: Any) -> dict[str, Any]:
    return {"programName": name, **fields}


def event(program_id: str, levels: tuple[int, ...] = (1,), **fields: Any) -> dict[str, Any]:
    """A SIMPLE event starting in a minute, one 5 minute interval per level."""
    start = datetime.now(timezone.utc).replace(microsecond=0) + timedelta(minutes=1)
    return {
        "programID": program_id,
        "intervalPeriod": {"start": iso(start), "duration": "PT5M"},
        "intervals": [{"id": i, "payloads": [{"type": "SIMPLE", "values": [level]}]}
                      for i, level in enumerate(levels)],
        **fields,
    }


def report(program_id: str, event_id: str, client_name: str, **fields: Any) -> dict[str, Any]:
    """A usage report as the worker sends one: no objectType."""
    return {
        "programID": program_id,
        "eventID": event_id,
        "clientName": client_name,
        "reportName": f"{event_id}-d0-r0",
        "payloadDescriptors": [{"objectType": "REPORT_PAYLOAD_DESCRIPTOR",
                                "payloadType": "USAGE", "readingType": "DIRECT_READ",
                                "units": "KWH"}],
        "resources": [{"resourceName": "site", "intervals": [{
            "id": 0,
            "intervalPeriod": {"start": "2026-12-08T10:00:00.000Z", "duration": "PT5M"},
            "payloads": [{"type": "USAGE", "values": [1.234]},
                         {"type": "DATA_QUALITY", "values": ["OK"]}],
        }]}],
        **fields,
    }


def targets(**by_type: list[str]) -> list[dict[str, Any]]:
    return [{"type": kind, "values": values} for kind, values in by_type.items()]
