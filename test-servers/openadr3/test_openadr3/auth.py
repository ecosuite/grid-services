"""OAuth 2.0 client credentials, as the OpenADR 3.0.1 YAML describes them.

`POST <base>/auth/token` takes a form-encoded body with the client's
credentials in it, never HTTP Basic, and answers bad credentials with 400
invalid_client, which RFC 6749 section 5.2 allows and the YAML lists. Every
other spec request needs a bearer token the VTN issued and has not expired
(401 with WWW-Authenticate otherwise), carrying the scope the YAML's
security block names for the operation (403 otherwise).
"""

from __future__ import annotations

import hmac
import json
import logging
from typing import Any
from urllib.parse import parse_qsl, unquote_plus

from test_openadr3.model import Problem
from test_openadr3.state import Client, Token, Vtn

log = logging.getLogger("test_openadr3.auth")

TOKEN_PATH = "/auth/token"
FORM = "application/x-www-form-urlencoded"
REDACTED = "[redacted]"
UNAUTHORIZED_HEADERS = {"WWW-Authenticate": 'Bearer error="invalid_token"'}

# The scope a write needs, by the first segment of its path.
WRITE_SCOPES = {
    "programs": "write_programs",
    "events": "write_events",
    "reports": "write_reports",
    "subscriptions": "write_subscriptions",
    "vens": "write_vens",
}


class TokenError(Exception):
    """A refused token request, answered with an RFC 6749 error body."""

    def __init__(self, error: str, description: str):
        super().__init__(description)
        self.error = error
        self.description = description

    def body(self) -> dict[str, Any]:
        return {"error": self.error, "error_description": self.description}


def required_scope(method: str, path: str) -> str:
    """The scope an operation needs. `path` is relative to the base path."""
    if method.upper() == "GET":
        return "read_all"
    segment = path.lstrip("/").split("/", 1)[0]
    return WRITE_SCOPES.get(segment, "read_all")


def parse_form(content_type: str, raw: bytes) -> dict[str, str]:
    """A token request's form. Repeated parameters are refused, as RFC 6749
    section 3.2 asks. Both %20 and + decode to a space."""
    if content_type.lower() != FORM:
        raise TokenError("invalid_request", f"the token request must be {FORM}")
    try:
        pairs = parse_qsl(raw.decode("utf-8"), keep_blank_values=True, strict_parsing=False)
    except UnicodeDecodeError:
        raise TokenError("invalid_request", "the form is not UTF-8") from None
    form: dict[str, str] = {}
    for name, value in pairs:
        if name in form:
            raise TokenError("invalid_request", f"{name} is repeated")
        form[name] = value
    return form


def redact_form(form: dict[str, str]) -> dict[str, str]:
    return {k: REDACTED if k == "client_secret" else v for k, v in form.items()}


def redact_unparsed(raw: bytes) -> Any:
    """What the log keeps of a token request that was not a form the VTN
    accepts, such as JSON or a repeated parameter: JSON with every member
    named like a secret redacted, at any depth, or other text unless it
    names a secret, in which case only its length."""
    try:
        return _redact_secrets(json.loads(raw))
    except (ValueError, UnicodeDecodeError):
        pass
    text = raw.decode(errors="replace")
    if "secret" in unquote_plus(text).lower():
        return f"[{len(raw)} bytes that are not a form, withheld]"
    return text


def _redact_secrets(value: Any) -> Any:
    if isinstance(value, dict):
        return {k: REDACTED if "secret" in str(k).lower() else _redact_secrets(v)
                for k, v in value.items()}
    if isinstance(value, list):
        return [_redact_secrets(v) for v in value]
    return value


def issue(vtn: Vtn, form: dict[str, str]) -> tuple[Token, Client]:
    """Checks a client credentials request and issues a token."""
    grant_type = form.get("grant_type")
    if not grant_type:
        raise TokenError("invalid_request", "grant_type is required")
    if grant_type != "client_credentials":
        raise TokenError("unsupported_grant_type",
                         f"grant_type {grant_type!r} is not supported; use client_credentials")
    client_id = form.get("client_id")
    secret = form.get("client_secret")
    if not client_id or not secret:
        raise TokenError("invalid_request", "client_id and client_secret are required")
    client = vtn.clients.get(client_id)
    if client is None or not hmac.compare_digest(client.secret.encode(), secret.encode()):
        log.info("refused a token for %s: unknown client or wrong secret", client_id)
        raise TokenError("invalid_client", "unknown client or wrong secret")
    requested = form.get("scope")
    if requested is None:
        scopes = list(client.scopes)
    else:
        scopes = requested.split()
        refused = [s for s in scopes if s not in client.scopes]
        if refused or not scopes:
            raise TokenError("invalid_scope",
                             f"client {client_id} may not have scope {' '.join(refused)}")
    return vtn.issue_token(client, scopes), client


def bearer(header: str | None) -> str | None:
    """The token in an Authorization header, if it is a bearer token."""
    if not header:
        return None
    scheme, _, value = header.partition(" ")
    if scheme.lower() != "bearer" or not value.strip():
        return None
    return value.strip()


def authorize(token: Token | None, client: Client | None, scope: str | None) -> None:
    """Raises the 401 or 403 a request gets, unless its token is live and
    carries `scope`. With no scope only the token is checked."""
    if token is None or client is None:
        raise Problem(401, "a valid bearer token is required", UNAUTHORIZED_HEADERS)
    if not token.live():
        raise Problem(401, "the bearer token has expired", UNAUTHORIZED_HEADERS)
    if scope is not None and scope not in token.scopes:
        raise Problem(403, f"needs scope {scope}")
