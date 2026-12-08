"""What OpenADR 3.0.1 objects look like on the wire.

Every body a client writes is checked here against the 3.0.1 OpenAPI
schemas, the same way for the spec API and the control API, so that a VEN
bug fails loudly instead of being stored. A violation is an `Invalid`, which
both APIs answer with a 400 naming the field. Unknown fields are dropped;
fields sent as null are kept as null, because the schemas mark nearly every
optional field nullable and the worker treats absent and null alike.

The VTN's own timestamps are RFC 3339 in UTC with milliseconds. Times a
client sends are kept as it sent them, once checked.
"""

from __future__ import annotations

import math
import re
from datetime import datetime, timedelta, timezone
from http import HTTPStatus
from typing import Any, Callable

from test_common.control import InvalidRequest

OBJECT_ID = re.compile(r"^[a-zA-Z0-9_-]{1,128}$")
# The schemas' duration pattern, as the YAML gives it.
DURATION = re.compile(r"^(-?)P(?=\d|T\d)(?:(\d+)Y)?(?:(\d+)M)?(?:(\d+)([DW]))?"
                      r"(?:T(?:(\d+)H)?(?:(\d+)M)?(?:(\d+(?:\.\d+)?)S)?)?$")
DATE_TIME = re.compile(r"^(\d{4})-(\d{2})-(\d{2})[Tt](\d{2}):(\d{2}):(\d{2})(\.\d+)?"
                       r"([Zz]|[+-]\d{2}:\d{2})$")
INT32 = (-2**31, 2**31 - 1)
NAME_LENGTH = (1, 128)


class Invalid(InvalidRequest):
    """A body or query the spec does not allow. A 400 on either API."""


class Problem(Exception):
    """Answers a spec request with an RFC 7807 problem."""

    def __init__(self, status: int, detail: str, headers: dict[str, str] | None = None):
        super().__init__(detail)
        self.status = status
        self.detail = detail
        self.headers = headers or {}


def problem_body(status: int, detail: str) -> dict[str, Any]:
    try:
        title = HTTPStatus(status).phrase
    except ValueError:
        title = "Error"
    return {"type": "about:blank", "title": title, "status": status, "detail": detail}


# -- Times ------------------------------------------------------------------

def now() -> datetime:
    """The current time, to the millisecond the wire carries."""
    at = datetime.now(timezone.utc)
    return at.replace(microsecond=at.microsecond // 1000 * 1000)


def stamp(at: datetime) -> str:
    """2026-12-08T10:00:00.123Z"""
    at = at.astimezone(timezone.utc)
    return at.strftime("%Y-%m-%dT%H:%M:%S.") + f"{at.microsecond // 1000:03d}Z"


def parse_date_time(text: str) -> datetime:
    """An RFC 3339 date-time, which must carry its zone. Raises ValueError."""
    match = DATE_TIME.match(text)
    if not match:
        raise ValueError(f"{text!r} is not an RFC 3339 date-time with a zone")
    year, month, day, hour, minute, second = (int(g) for g in match.groups()[:6])
    fraction = (match.group(7) or ".0")[1:7].ljust(6, "0")
    zone = match.group(8)
    if zone in ("Z", "z"):
        offset = timedelta(0)
    else:
        sign = -1 if zone[0] == "-" else 1
        offset = sign * timedelta(hours=int(zone[1:3]), minutes=int(zone[4:6]))
        if abs(offset) >= timedelta(hours=24):
            raise ValueError(f"{text!r} has an impossible offset")
    return datetime(year, month, day, hour, minute, second, int(fraction),
                    tzinfo=timezone(offset)).astimezone(timezone.utc)


# -- Validators -------------------------------------------------------------
#
# Each takes the value and where it is ("intervals[0].id"), and returns the
# value to store or raises Invalid.

Validator = Callable[[Any, str], Any]


def string(length: tuple[int, int] | None = None) -> Validator:
    def check(value: Any, where: str) -> str:
        if not isinstance(value, str):
            raise Invalid(f"{where} must be a string")
        if length and not length[0] <= len(value) <= length[1]:
            raise Invalid(f"{where} must be {length[0]} to {length[1]} characters")
        return value
    return check


def integer(minimum: int = INT32[0], maximum: int = INT32[1]) -> Validator:
    def check(value: Any, where: str) -> int:
        # A bool is an int in Python, but not in JSON.
        if isinstance(value, bool) or not isinstance(value, int):
            raise Invalid(f"{where} must be an integer")
        if not minimum <= value <= maximum:
            raise Invalid(f"{where} must be from {minimum} to {maximum}")
        return value
    return check


def number(value: Any, where: str) -> float | int:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise Invalid(f"{where} must be a number")
    if isinstance(value, float) and not math.isfinite(value):
        raise Invalid(f"{where} must be a finite number")
    return value


def boolean(value: Any, where: str) -> bool:
    if not isinstance(value, bool):
        raise Invalid(f"{where} must be true or false")
    return value


def object_id(value: Any, where: str) -> str:
    if not isinstance(value, str) or not OBJECT_ID.match(value):
        raise Invalid(f"{where} must be an objectID: 1 to 128 of a-z, A-Z, 0-9, _ and -")
    return value


def date_time(value: Any, where: str) -> str:
    if not isinstance(value, str):
        raise Invalid(f"{where} must be an RFC 3339 date-time string")
    try:
        parse_date_time(value)
    except ValueError as problem:
        raise Invalid(f"{where}: {problem}") from None
    return value


def duration(value: Any, where: str) -> str:
    if not isinstance(value, str) or not DURATION.match(value):
        raise Invalid(f"{where} must be an ISO 8601 duration such as PT1H")
    return value


def constant(expected: str) -> Validator:
    def check(value: Any, where: str) -> str:
        if value != expected:
            raise Invalid(f"{where} must be {expected}")
        return value
    return check


def array(item: Validator) -> Validator:
    def check(value: Any, where: str) -> list[Any]:
        if not isinstance(value, list):
            raise Invalid(f"{where} must be an array")
        return [item(element, f"{where}[{i}]") for i, element in enumerate(value)]
    return check


def schema(fields: dict[str, Validator], required: tuple[str, ...] = ()) -> Validator:
    """An object with these fields. Fields not listed are dropped; optional
    fields may be null."""

    def check(value: Any, where: str) -> dict[str, Any]:
        if not isinstance(value, dict):
            raise Invalid(f"{where or 'the body'} must be an object")
        prefix = f"{where}." if where else ""
        out: dict[str, Any] = {}
        for name, validate in fields.items():
            if name not in value or value[name] is None:
                if name in required:
                    raise Invalid(f"{prefix}{name} is required")
                if name in value:
                    out[name] = None
                continue
            out[name] = validate(value[name], f"{prefix}{name}")
        return out

    return check


def value_item(value: Any, where: str) -> Any:
    if isinstance(value, (str, bool)):
        return value
    if isinstance(value, (int, float)):
        return number(value, where)
    if isinstance(value, dict):
        return POINT(value, where)
    raise Invalid(f"{where} must be a number, string, boolean or {{x, y}} point")


POINT = schema({"x": number, "y": number}, required=("x", "y"))
VALUES_MAP = schema({"type": string(NAME_LENGTH), "values": array(value_item)},
                    required=("type", "values"))
VALUES_MAPS = array(VALUES_MAP)
INTERVAL_PERIOD = schema({"start": date_time, "duration": duration, "randomizeStart": duration},
                         required=("start",))
INTERVAL = schema({"id": integer(), "intervalPeriod": INTERVAL_PERIOD,
                   "payloads": VALUES_MAPS}, required=("id", "payloads"))
EVENT_PAYLOAD_DESCRIPTOR = schema({
    "objectType": constant("EVENT_PAYLOAD_DESCRIPTOR"),
    "payloadType": string(NAME_LENGTH),
    "units": string(),
    "currency": string(),
}, required=("payloadType",))
REPORT_PAYLOAD_DESCRIPTOR = schema({
    "objectType": constant("REPORT_PAYLOAD_DESCRIPTOR"),
    "payloadType": string(NAME_LENGTH),
    "readingType": string(),
    "units": string(),
    "accuracy": number,
    "confidence": integer(0, 100),
}, required=("payloadType",))
REPORT_DESCRIPTOR = schema({
    "payloadType": string(NAME_LENGTH),
    "readingType": string(),
    "units": string(),
    "targets": VALUES_MAPS,
    "aggregate": boolean,
    "startInterval": integer(),
    "numIntervals": integer(),
    "historical": boolean,
    "frequency": integer(),
    "repeat": integer(),
}, required=("payloadType",))


def any_payload_descriptor(value: Any, where: str) -> dict[str, Any]:
    """A program's descriptors are either kind, told apart by objectType.
    Without one, a descriptor is read as an event payload descriptor."""
    if isinstance(value, dict) and value.get("objectType") == "REPORT_PAYLOAD_DESCRIPTOR":
        return REPORT_PAYLOAD_DESCRIPTOR(value, where)
    if isinstance(value, dict) and value.get("objectType") not in (
            None, "EVENT_PAYLOAD_DESCRIPTOR"):
        raise Invalid(f"{where}.objectType must be EVENT_PAYLOAD_DESCRIPTOR or "
                      "REPORT_PAYLOAD_DESCRIPTOR")
    return EVENT_PAYLOAD_DESCRIPTOR(value, where)


# The writable part of each object the API serves, by objectType. The VTN
# sets id, createdDateTime, modificationDateTime and objectType itself.
OBJECTS: dict[str, Validator] = {
    "PROGRAM": schema({
        "programName": string(NAME_LENGTH),
        "programLongName": string(),
        "retailerName": string(),
        "retailerLongName": string(),
        "programType": string(),
        "country": string(),
        "principalSubdivision": string(),
        "timeZoneOffset": duration,
        "intervalPeriod": INTERVAL_PERIOD,
        "programDescriptions": array(schema({"URL": string()}, required=("URL",))),
        "bindingEvents": boolean,
        "localPrice": boolean,
        "payloadDescriptors": array(any_payload_descriptor),
        "targets": VALUES_MAPS,
    }, required=("programName",)),
    "EVENT": schema({
        "programID": object_id,
        "eventName": string(),
        "priority": integer(0),
        "targets": VALUES_MAPS,
        "reportDescriptors": array(REPORT_DESCRIPTOR),
        "payloadDescriptors": array(EVENT_PAYLOAD_DESCRIPTOR),
        "intervalPeriod": INTERVAL_PERIOD,
        "intervals": array(INTERVAL),
    }, required=("programID", "intervals")),
    # A ven's resources are written under /vens/{id}/resources, not inline.
    "VEN": schema({
        "venName": string(NAME_LENGTH),
        "attributes": VALUES_MAPS,
        "targets": VALUES_MAPS,
    }, required=("venName",)),
    # venID comes from the path.
    "RESOURCE": schema({
        "resourceName": string(NAME_LENGTH),
        "attributes": VALUES_MAPS,
        "targets": VALUES_MAPS,
    }, required=("resourceName",)),
    "REPORT": schema({
        "programID": object_id,
        "eventID": object_id,
        "clientName": string(NAME_LENGTH),
        "reportName": string(),
        "payloadDescriptors": array(REPORT_PAYLOAD_DESCRIPTOR),
        "resources": array(schema({
            "resourceName": string(NAME_LENGTH),
            "intervalPeriod": INTERVAL_PERIOD,
            "intervals": array(INTERVAL),
        }, required=("resourceName", "intervals"))),
    }, required=("programID", "eventID", "clientName", "resources")),
}


def validate(object_type: str, body: Any) -> dict[str, Any]:
    """The writable fields of a program, event, ven, resource or report a
    client sent, checked. An objectType, if given, must be the right one."""
    if not isinstance(body, dict):
        raise Invalid("the body must be a JSON object")
    sent = body.get("objectType")
    if sent is not None and sent != object_type:
        raise Invalid(f"objectType must be {object_type}")
    return OBJECTS[object_type](body, "")
