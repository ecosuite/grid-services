"""What the OpenADR 3 suite adds to the shared end-to-end parts.

`Api` and `Connection` add the openadr3 tables to `test_common.e2e`'s, and
`VtnControl` does what a utility does: it provisions OAuth clients, writes
programs and events through the test VTN's control API, and reads the
requests and reports the VEN sent.
"""

from __future__ import annotations

import json
from dataclasses import dataclass
from datetime import datetime, timedelta, timezone
from typing import Any, Callable

from test_common import e2e
from test_common.e2e import wait_for


def iso(at: datetime) -> str:
    """An OpenADR 3 dateTime to the second: 2026-12-08T10:00:00Z."""
    return at.astimezone(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def whole_seconds(at: datetime) -> datetime:
    return at.replace(microsecond=0)


def simple(level: int) -> list[dict[str, Any]]:
    """The payloads of an interval at one SIMPLE level."""
    return [{"type": "SIMPLE", "values": [level]}]


# -- The API's side ---------------------------------------------------------

@dataclass
class Connection(e2e.Connection):
    ven_name: str
    oauth_client_id: str
    secret: str
    program_name: str

    def update_settings(self, **columns: Any) -> None:
        assignments = ", ".join(f"{name} = %s" for name in columns)
        self.api.execute(f"UPDATE openadr3_connections SET {assignments} "
                         "WHERE connection_id = %s", *columns.values(), self.id)

    def add_report_point(self, payload_type: str, point_id: str, resource_name: str = "site",
                         reading_type: str = "DIRECT_READ") -> None:
        """Maps a report payload type to one of the connection's telemetry
        points."""
        self.api.execute(
            "INSERT INTO openadr3_report_points (connection_id, payload_type, reading_type, "
            "resource_name, point_id) VALUES (%s, %s, %s, %s, %s)",
            self.id, payload_type, reading_type, resource_name, point_id)

    def event_detail(self, event_row_id: int) -> dict[str, Any] | None:
        return self.api.one("SELECT * FROM openadr3_events WHERE event_id = %s", event_row_id)

    def reports(self) -> list[dict[str, Any]]:
        return self.api.all("SELECT * FROM openadr3_reports WHERE connection_id = %s "
                            "ORDER BY id", self.id)

    def wait_for_report(self, where: Callable[[dict[str, Any]], bool],
                        what: str = "a report", timeout: float | None = None
                        ) -> dict[str, Any]:
        return wait_for(lambda: next((r for r in self.reports() if where(r)), None),
                        f"{what} of connection {self.id}",
                        self.api.timeout if timeout is None else timeout)


class Api(e2e.Api):
    def __init__(self, database_url: str, vtn_url: str, timeout: float,
                 worker_public_key: str | None = None):
        super().__init__(database_url, timeout, worker_public_key)
        # The VTN's versioned base URL, as the worker reaches it.
        self.vtn_url = vtn_url.rstrip("/")

    def create_connection(self, program_name: str, secret: str, default_opt: str = "in",
                          accepted_payloads: list[str] | None = None,
                          targets: list[dict[str, Any]] | None = None,
                          token_url: str | None = None,
                          poll_interval_seconds: int = 2) -> Connection:
        """Inserts a connection and its settings in one transaction, as the
        API must. Its site code is also its VEN name and its OAuth client id,
        and its secret is sealed for the worker."""
        with self.db.transaction():
            connection_id, site_code, site_id = self.insert_connection("openadr3",
                                                                       default_opt)
            self.execute("UPDATE connections SET poll_interval_seconds = %s WHERE id = %s",
                         poll_interval_seconds, connection_id)
            self.execute(
                "INSERT INTO openadr3_connections (connection_id, vtn_url, token_url, "
                "oauth_client_id, client_secret_sealed, ven_name, program_name, targets, "
                "accepted_payloads) VALUES (%s, %s, %s, %s, %s, %s, %s, %s::jsonb, %s)",
                connection_id, self.vtn_url, token_url, site_code, self.seal(secret),
                site_code, program_name, json.dumps(targets or []),
                accepted_payloads or ["SIMPLE"])
        return Connection(self, connection_id, site_code, site_id, ven_name=site_code,
                          oauth_client_id=site_code, secret=secret, program_name=program_name)


# -- The utility's side -----------------------------------------------------

class VtnControl(e2e.ControlClient):
    def info(self) -> dict[str, Any]:
        return self._call("GET", "/vtn")

    def _delete(self, path: str) -> Any:
        """Deletes something that may already be gone."""
        response = self.http.delete(path)
        if response.status_code not in (200, 204, 404):
            raise AssertionError(f"DELETE {path}: {response.status_code} {response.text}")
        return response.json() if response.status_code == 200 and response.content else None

    def _get_or_none(self, path: str) -> Any:
        response = self.http.get(path)
        if response.status_code == 404:
            return None
        if response.status_code >= 400:
            raise AssertionError(f"GET {path}: {response.status_code} {response.text}")
        return response.json()

    # OAuth clients

    def put_client(self, client_id: str, secret: str, **switches: Any) -> dict[str, Any]:
        """Adds or replaces a VEN client. Switches are page_cap,
        filter_events_by_target and token_seconds."""
        return self._call("PUT", f"/clients/{client_id}", json={"secret": secret, **switches})

    def delete_client(self, client_id: str) -> None:
        self._delete(f"/clients/{client_id}")

    def expire_tokens(self, client_id: str) -> int:
        return self._call("POST", f"/clients/{client_id}/expire-tokens")["expired"]

    # Programs and events

    def create_program(self, name: str, **fields: Any) -> dict[str, Any]:
        return self._call("POST", "/programs", json={"programName": name, **fields})

    def replace_program(self, program_id: str, **fields: Any) -> dict[str, Any]:
        return self._call("PUT", f"/programs/{program_id}", json=fields)

    def delete_program(self, program_id: str) -> None:
        self._delete(f"/programs/{program_id}")

    @staticmethod
    def event_body(program_id: str, intervals: list[list[dict[str, Any]]],
                   start: datetime | None = None, duration: str = "PT1H",
                   **fields: Any) -> dict[str, Any]:
        """An event whose intervals carry the given payloads, laid out from
        the event's intervalPeriod: by default starting two minutes from now,
        each an hour long."""
        start = start or whole_seconds(datetime.now(timezone.utc)) + timedelta(minutes=2)
        return {"programID": program_id,
                "intervalPeriod": {"start": iso(start), "duration": duration},
                "intervals": [{"id": i, "payloads": payloads}
                              for i, payloads in enumerate(intervals)],
                **fields}

    def create_event(self, program_id: str, intervals: list[list[dict[str, Any]]],
                     start: datetime | None = None, duration: str = "PT1H",
                     **fields: Any) -> dict[str, Any]:
        return self._call("POST", "/events",
                          json=self.event_body(program_id, intervals, start, duration,
                                               **fields))

    def replace_event(self, event_id: str, body: dict[str, Any]) -> dict[str, Any]:
        return self._call("PUT", f"/events/{event_id}", json=body)

    def delete_event(self, event_id: str) -> None:
        self._delete(f"/events/{event_id}")

    def event(self, event_id: str) -> dict[str, Any] | None:
        return self._get_or_none(f"/events/{event_id}")

    # Vens and reports

    def ven(self, ven_name: str) -> dict[str, Any] | None:
        """{"ven", "client_id", "resources"}, or None."""
        return self._get_or_none(f"/vens/{ven_name}")

    def put_ven(self, ven_name: str, **body: Any) -> dict[str, Any]:
        """Provisions a ven as the BL would: client_id, targets, attributes."""
        return self._call("PUT", f"/vens/{ven_name}", json=body)

    def delete_ven(self, ven_name: str) -> None:
        self._delete(f"/vens/{ven_name}")

    def reports(self, **query: str) -> list[dict[str, Any]]:
        return self._call("GET", "/reports", params=query)

    def wait_for_report(self, event_id: str, client_name: str,
                        where: Callable[[dict[str, Any]], bool] = lambda r: True,
                        timeout: float | None = None) -> dict[str, Any]:
        return wait_for(
            lambda: next((r for r in self.reports(eventID=event_id, clientName=client_name)
                          if where(r)), None),
            f"a report from {client_name} for event {event_id}",
            self.timeout if timeout is None else timeout)

    # The request log and faults

    def messages(self, client_id: str | None = None, method: str | None = None,
                 path: str | None = None, after: int = 0) -> list[dict[str, Any]]:
        """Logged spec requests, oldest first. `path` is a prefix below the
        base path."""
        params: dict[str, Any] = {"after": after}
        for name, value in (("client_id", client_id), ("method", method), ("path", path)):
            if value is not None:
                params[name] = value
        return self._call("GET", "/messages", params=params)

    def last_seq(self) -> int:
        messages = self.messages()
        return messages[-1]["seq"] if messages else 0

    def wait_for_message(self, client_id: str, method: str, path: str, after: int = 0,
                         where: Callable[[dict[str, Any]], bool] = lambda m: True
                         ) -> dict[str, Any]:
        """The first request after `after` to exactly this path."""
        return wait_for(
            lambda: next((m for m in self.messages(client_id, method, path, after)
                          if m["path"] == path and where(m)), None),
            f"{method} {path} from client {client_id}", self.timeout)

    def add_fault(self, status: int, client_id: str, count: int = 1,
                  method: str | None = None, path: str | None = None,
                  after: bool = False) -> dict[str, Any]:
        body: dict[str, Any] = {"status": status, "client_id": client_id, "count": count,
                                "after": after}
        if method:
            body["method"] = method
        if path:
            body["path"] = path
        return self._call("POST", "/faults", json=body)

    def clear_faults(self, client_id: str) -> None:
        self._call("DELETE", "/faults", params={"client_id": client_id})


def requests(messages: list[dict[str, Any]]) -> list[tuple[str, str]]:
    """(method, path) of each logged request."""
    return [(m["method"], m["path"]) for m in messages]
