"""Configuration for the OpenADR 3 end-to-end suite.

    E2E_DATABASE_URL        the grid-services database, as the API reaches it
    E2E_VTN_URL             the OpenADR 3 test VTN, as the worker reaches it
    E2E_VTN_CONTROL_URL     the test VTN, as the suite reaches it
                            (default E2E_VTN_URL)
    E2E_VTN_CONTROL_TOKEN   the VTN's control token, if it has one
    E2E_WORKER_PUBLIC_KEY   the worker's public key, to seal secrets for it
    E2E_TIMEOUT_SECONDS     how long to wait for anything (default 30)

The fixtures every suite shares come from `test_common.fixtures`.

Each test creates its own OAuth client, program, VEN, connection and
SolarNetwork stream and removes them afterwards, sets only its own client's switches, and names its
client in every fault, so the suite is safe against a database, worker and
VTN that others use.
"""

import os
import uuid
from typing import Iterator

import pytest
from support import Api, Connection, VtnControl
from test_common.e2e import SolarNetworkControl, setting

pytest_plugins = ["test_common.fixtures"]


@pytest.fixture(scope="session")
def vtn(timeout: float) -> Iterator[VtnControl]:
    vtn = VtnControl(setting("E2E_VTN_CONTROL_URL", os.environ.get("E2E_VTN_URL")),
                     os.environ.get("E2E_VTN_CONTROL_TOKEN") or None, timeout)
    yield vtn
    vtn.close()


@pytest.fixture(scope="session")
def api(timeout: float, vtn: VtnControl) -> Iterator[Api]:
    # Connections name the VTN by its versioned base URL, as the worker
    # reaches it.
    api = Api(setting("E2E_DATABASE_URL"),
              setting("E2E_VTN_URL").rstrip("/") + vtn.info()["base_path"], timeout,
              os.environ.get("E2E_WORKER_PUBLIC_KEY") or None)
    yield api
    api.close()


@pytest.fixture(scope="session")
def solarnetwork(timeout: float) -> Iterator[SolarNetworkControl]:
    """The stand-in SolarNetwork, which the test VTN serves."""
    solarnetwork = SolarNetworkControl(
        setting("E2E_VTN_CONTROL_URL", os.environ.get("E2E_VTN_URL")),
        os.environ.get("E2E_VTN_CONTROL_TOKEN") or None, timeout, setting("E2E_VTN_URL"))
    yield solarnetwork
    solarnetwork.close()


@pytest.fixture
def make_program(vtn: VtnControl) -> Iterator:
    """Creates programs on the VTN for one test, and deletes them, and so
    their events, when it ends."""
    created: list[dict] = []

    def make(name: str | None = None, **fields) -> dict:
        program = vtn.create_program(name or f"e2e-prog-{uuid.uuid4().hex[:8]}", **fields)
        created.append(program)
        return program

    yield make
    for program in created:
        vtn.delete_program(program["id"])


@pytest.fixture
def program(make_program) -> dict:
    """A program of this test's own."""
    return make_program()


@pytest.fixture
def make_connection(api: Api, vtn: VtnControl, make_program) -> Iterator:
    """Creates connections for one test, each with an OAuth client of its
    own on the VTN, and removes them, their VENs and their clients when it
    ends, before the test's programs go. Client switches (`page_cap`,
    `filter_events_by_target`, `token_seconds`) go to the VTN; everything
    else to the connection."""
    created: list[Connection] = []

    def make(page_cap: int | None = None, filter_events_by_target: bool = True,
             token_seconds: int | None = None, **options) -> Connection:
        connection = api.create_connection(secret=uuid.uuid4().hex, **options)
        created.append(connection)
        vtn.put_client(connection.oauth_client_id, connection.secret, page_cap=page_cap,
                       filter_events_by_target=filter_events_by_target,
                       token_seconds=token_seconds)
        return connection

    yield make
    for connection in created:
        api.delete_connection(connection)
        vtn.delete_ven(connection.ven_name)
        vtn.clear_faults(connection.oauth_client_id)
        vtn.delete_client(connection.oauth_client_id)


@pytest.fixture
def connection(make_connection, program) -> Connection:
    return make_connection(program_name=program["programName"])


@pytest.fixture
def registered(connection: Connection) -> Connection:
    """A connection registered with the test VTN."""
    state = connection.register()
    assert state["registration"] == "registered"
    return connection
