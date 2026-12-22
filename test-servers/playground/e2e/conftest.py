"""Configuration for the playground's smoke test.

    E2E_PLAYGROUND_URL    the playground (default http://127.0.0.1:8083)
    E2E_TIMEOUT_SECONDS   how long to wait for anything (default 30)
"""

import os
import uuid
from typing import Iterator

import pytest
from test_common.e2e import ControlClient, wait_for

pytest_plugins = ["test_common.fixtures"]


class PlaygroundClient(ControlClient):
    """The playground's API, as its page uses it."""

    def state(self) -> dict:
        return self._call("GET", "/state")

    def ven(self, name: str) -> dict | None:
        return next((v for v in self.state()["vens"] if v["name"] == name), None)

    def connect(self, name: str, protocol: str) -> None:
        self._call("POST", "/vens", json={"name": name, "protocol": protocol})

    def wait_for_ven(self, name: str) -> dict:
        def check():
            ven = self.ven(name)
            return ven if ven and ven["health"] == "healthy" and ven["send_path"] else None
        return wait_for(check, f"{name} to be registered", self.timeout)

    def reset(self, name: str) -> None:
        self._call("POST", f"/vens/{name}/reset", json={})

    def remove(self, name: str) -> None:
        self._call("DELETE", f"/vens/{name}")

    def send(self, name: str, body: dict) -> str:
        return self._call("POST", f"/vens/{name}/events", json=body)["id"]

    def cancel(self, name: str, event_id: str) -> None:
        self._call("POST", f"/vens/{name}/events/{event_id}/cancel", json={})

    def site(self, name: str, event_id: str, did: str) -> None:
        self._call("POST", f"/vens/{name}/events/{event_id}/site", json={"did": did})

    def wait_for_event(self, name: str, event_id: str, where, what: str) -> dict:
        def check():
            event = next((e for e in self.state()["events"]
                          if e["ven"] == name and e["id"] == event_id), None)
            return event if event and where(event) else None
        return wait_for(check, f"event {event_id} of {name} {what}", self.timeout)


@pytest.fixture(scope="session")
def playground(timeout: float) -> Iterator[PlaygroundClient]:
    client = PlaygroundClient(os.environ.get("E2E_PLAYGROUND_URL") or "http://127.0.0.1:8083",
                              None, timeout)

    # Removing a VEN waits for the worker to let go of it.
    client.http.timeout = 40
    yield client
    client.close()


@pytest.fixture
def connected(playground: PlaygroundClient) -> Iterator:
    """Connects VENs for one test and removes them when it ends."""
    names: list[str] = []

    def connect(protocol: str) -> dict:
        name = f"smoke-{uuid.uuid4().hex[:8]}"
        playground.connect(name, protocol)
        names.append(name)
        return playground.wait_for_ven(name)

    yield connect
    for name in names:
        playground.remove(name)
