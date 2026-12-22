"""The worker's side."""

from __future__ import annotations

import asyncio
import base64
import time
import uuid
from contextlib import asynccontextmanager
from typing import Any, AsyncIterator

import psycopg
from nacl.public import PublicKey, SealedBox
from psycopg.rows import dict_row
from test_common.certificates import DeviceCertificate, fingerprint

from playground.servers import PROGRAM_NAME, OpenAdr3, TestServer, number

# The class of the advisory lock the worker holds on each connection.
ADVISORY_LOCK_CLASS = 0x76766E00
# How long to wait for the worker to let go of a removed connection.
RELEASE_SECONDS = 15
# The most events and activity messages to show.
EVENT_LIMIT = 100
ACTIVITY_LIMIT = 100
# The worker's default of 30 seconds is slow to watch.
OPENADR3_POLL_SECONDS = 2
# What the on and off values of a switch signal mean.
SWITCHES = {"connect": ("connect", "disconnect"), "energize": ("energize", "de-energize")}

Database = psycopg.AsyncConnection[dict[str, Any]]


class AlreadyConnected(Exception):
    """The VEN has a connection already."""


def site_id(ven: str) -> uuid.UUID:
    """The VEN's site id, made from its name. It also marks a connection as the
    playground's.
    """
    return uuid.uuid5(uuid.NAMESPACE_URL, f"grid-services-playground:{ven}")


class Worker:
    def __init__(self, database_url: str, public_key: str):
        self.database_url = database_url
        self.public_key = PublicKey(base64.b64decode(public_key))

    def seal(self, plaintext: str) -> str:
        """Seals a secret so that only the worker can open it."""
        return base64.b64encode(SealedBox(self.public_key).encrypt(plaintext.encode())).decode()

    @asynccontextmanager
    async def database(self) -> AsyncIterator[Database]:
        """Opens a connection, as one transaction."""
        async with await psycopg.AsyncConnection.connect(
                self.database_url, row_factory=dict_row, connect_timeout=5) as db:
            yield db

    async def connections(self) -> list[dict[str, Any]]:
        """The playground's connections, in an order that a reset does not change."""
        async with self.database() as db:
            rows = await (await db.execute("""
                SELECT h.connection_id AS id, h.site_code AS name, h.site_id, h.protocol,
                       h.health, h.last_error, h.config_error,
                       extract(epoch FROM now() - h.last_poll_at)::float AS polled_seconds_ago,
                       COALESCE(c.poll_interval_seconds, s.program_poll_interval_seconds)
                           AS poll_seconds
                FROM connection_health h
                JOIN connections c ON c.id = h.connection_id
                LEFT JOIN connection_state s ON s.connection_id = h.connection_id
                WHERE h.archived_at IS NULL
                ORDER BY (SELECT min(id) FROM connections f WHERE f.site_id = h.site_id)
                """)).fetchall()
        return [row for row in rows if row["site_id"] == site_id(row["name"])]

    async def connect(self, ven: str, server: TestServer) -> None:
        """Adds a connection for the VEN and asks the worker to register it."""
        async with self.database() as db:
            credential = await self.certificate(db, ven) if server.protocol == "csipaus" else None
            poll_seconds = OPENADR3_POLL_SECONDS if server.protocol == "openadr3" else None
            try:
                connection = await self.insert(db, """
                    INSERT INTO connections (site_code, site_id, protocol, client_credential_id,
                                             poll_interval_seconds)
                    VALUES (%s, %s, %s, %s, %s)
                    """, ven, site_id(ven), server.protocol, credential, poll_seconds)
            except psycopg.errors.UniqueViolation:
                raise AlreadyConnected(f"there is already a VEN called {ven}") from None
            await self.add_settings(db, connection, ven, server)
            await self.command(db, connection, "register")

    async def add_settings(self, db: Database, connection: int, ven: str,
                           server: TestServer) -> None:
        """Adds the connection's settings for its protocol."""
        if server.protocol == "openadr2b":
            # The test VTN knows the VEN by the URL, in place of a certificate.
            await db.execute("""
                INSERT INTO openadr2b_connections (connection_id, vtn_url, ven_name)
                VALUES (%s, %s, %s)
                """, (connection, f"{server.url}/v/{ven}", ven))
        elif server.protocol == "csipaus":
            await db.execute("""
                INSERT INTO csipaus_connections (connection_id, dcap_url)
                VALUES (%s, %s)
                """, (connection, f"{server.url}/d/{ven}/dcap"))
        elif server.protocol == "openadr3":
            await db.execute("""
                INSERT INTO openadr3_connections (connection_id, vtn_url, oauth_client_id,
                                                  client_secret_sealed, ven_name, program_name,
                                                  accepted_payloads)
                VALUES (%s, %s, %s, %s, %s, %s, %s)
                """, (connection, f"{server.url}/openadr3/3.0.1", ven,
                      self.seal(OpenAdr3.secret(ven)), ven, PROGRAM_NAME,
                      ["SIMPLE", "IMPORT_CAPACITY_LIMIT", "EXPORT_CAPACITY_LIMIT"]))
        else:
            raise ValueError(f"no settings for {server.protocol}")

    async def certificate(self, db: Database, ven: str) -> int:
        """The VEN's device certificate. A VEN that is connected again keeps
        its old one, and so its LFDI.
        """
        kept = await (await db.execute("""
            SELECT client_credential_id FROM connections
            WHERE site_id = %s AND client_credential_id IS NOT NULL
            ORDER BY client_credential_id DESC LIMIT 1
            """, (site_id(ven),))).fetchone()
        if kept:
            return kept["client_credential_id"]
        name = f"playground {ven}"
        device = DeviceCertificate.generate(name)
        return await self.insert(db, """
            INSERT INTO client_credentials (name, cert_pem, key_sealed, cert_fingerprint,
                                            cert_expires_at)
            VALUES (%s, %s, %s, %s, %s)
            """, name, device.cert_pem, self.seal(device.key_pem), fingerprint(device.cert_pem),
            device.expires_at)

    @staticmethod
    async def insert(db: Database, sql: str, *params: Any) -> int:
        """Inserts a row and returns its id."""
        return (await (await db.execute(sql + " RETURNING id", params)).fetchone())["id"]

    async def register(self, connection: int) -> None:
        async with self.database() as db:
            await self.command(db, connection, "register")

    @staticmethod
    async def command(db: Database, connection: int, kind: str) -> None:
        await db.execute("""
            INSERT INTO connection_commands (connection_id, kind, requested_by)
            VALUES (%s, %s, 'playground')
            """, (connection, kind))

    async def remove(self, connection: int) -> None:
        """Archives the connection, then waits for the worker to unregister it
        and let go, so a new connection with the same name can't clash with it.
        """
        async with self.database() as db:
            await db.execute("UPDATE connections SET archived_at = now() WHERE id = %s",
                             (connection,))
        deadline = time.monotonic() + RELEASE_SECONDS
        while time.monotonic() < deadline:
            async with self.database() as db:
                row = await (await db.execute("""
                    SELECT EXISTS (SELECT 1 FROM connection_state
                                   WHERE connection_id = %s AND registration = 'registered')
                        OR EXISTS (SELECT 1 FROM pg_locks
                                   WHERE locktype = 'advisory' AND objsubid = 2
                                   AND classid::bigint = %s AND objid::bigint = %s) AS held
                    """, (connection, ADVISORY_LOCK_CLASS, connection))).fetchone()
            if not row["held"]:
                return
            await asyncio.sleep(0.25)

    async def events(self, connections: list[int]) -> list[dict[str, Any]]:
        async with self.database() as db:
            return await (await db.execute("""
                SELECT e.connection_id, e.program_event_id, e.start_at, e.end_at, e.signals,
                       e.program_status, e.lifecycle, e.received_at, o.refused
                FROM event_state e LEFT JOIN openadr3_events o ON o.event_id = e.id
                WHERE e.connection_id = ANY(%s) ORDER BY e.id DESC LIMIT %s
                """, (connections, EVENT_LIMIT))).fetchall()

    async def activity(self, connections: list[int]) -> list[dict[str, Any]]:
        async with self.database() as db:
            return await (await db.execute("""
                SELECT id, connection_id, message, created_at AS at FROM activity
                WHERE connection_id = ANY(%s) ORDER BY id DESC LIMIT %s
                """, (connections, ACTIVITY_LIMIT))).fetchall()

    async def ignored(self, connections: list[int]) -> dict[tuple[int, str], str]:
        """Why events were ignored, by connection and the program's event id.
        The worker records an OpenADR 3 event it ignores only as an activity
        message.
        """
        async with self.database() as db:
            rows = await (await db.execute("""
                SELECT connection_id, m[1] AS event_id, m[2] AS reason
                FROM activity,
                     regexp_match(message, '^Ignored event (\\S+) from the program: (.*)$') m
                WHERE connection_id = ANY(%s) AND category = 'events'
                AND message LIKE 'Ignored event %%' ORDER BY id DESC LIMIT %s
                """, (connections, EVENT_LIMIT))).fetchall()
        # Oldest first, so the newest reason for an event wins.
        return {(r["connection_id"], r["event_id"]): r["reason"] for r in reversed(rows)}

    async def set_lifecycle(self, connection: int, program_event_id: str,
                            lifecycle: str) -> bool:
        """Records how far the site has got with an event. Returns whether the
        event exists.
        """
        async with self.database() as db:
            result = await db.execute("""
                UPDATE events SET lifecycle = %s
                WHERE connection_id = %s AND program_event_id = %s
                """, (lifecycle, connection, program_event_id))
            return result.rowcount > 0


def understood(signals: list[dict[str, Any]]) -> str:
    """What the worker made of an event, in words."""
    parts = []
    for signal in signals:
        name, kind = signal["name"], signal["type"]
        values = [i["value"] for i in signal["intervals"]]
        if name in SWITCHES:
            on, off = SWITCHES[name]
            parts.append(", then ".join(on if v else off for v in values))
            continue
        text = ", then ".join(number(v) for v in values)
        if kind == "limit":
            unit = "%" if name == "max_output" else "W"
            parts.append(f"{name.replace('_', ' ')} limit {text} {unit}")
        elif name == "SIMPLE":
            parts.append(f"level {text}")
        else:
            parts.append(f"{name} {text}")
    return ", ".join(parts)
