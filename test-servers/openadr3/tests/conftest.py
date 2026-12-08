"""Runs the VTN in process for each test. `api` is the control API,
`ven_client` an OpenADR 3 VEN client (ven-1) and `bl_client` a business
logic client (bl-1), both provisioned through the control API; see
support.py."""

import pytest
from support import TOKEN, ControlClient, OpenadrClient

from test_openadr3.__main__ import build_app
from test_openadr3.state import Vtn


@pytest.fixture
def vtn() -> Vtn:
    return Vtn(base_path="/openadr3/3.0.1", default_token_seconds=3600)


@pytest.fixture
async def http(aiohttp_client, vtn):
    return await aiohttp_client(build_app(vtn, TOKEN))


@pytest.fixture
def api(http) -> ControlClient:
    return ControlClient(http)


@pytest.fixture
async def ven_client(http, api) -> OpenadrClient:
    await api.put_client("ven-1", "ven-secret", role="ven")
    return OpenadrClient(http, "ven-1", "ven-secret")


@pytest.fixture
async def bl_client(http, api) -> OpenadrClient:
    await api.put_client("bl-1", "bl-secret", role="bl")
    return OpenadrClient(http, "bl-1", "bl-secret")


@pytest.fixture
async def make_client(http, api):
    """Provisions another client and returns it."""

    async def make(client_id: str, role: str = "ven", **fields) -> OpenadrClient:
        await api.put_client(client_id, f"{client_id}-secret", role=role, **fields)
        return OpenadrClient(http, client_id, f"{client_id}-secret")

    return make


@pytest.fixture
async def prog(bl_client) -> dict:
    """A program, prog-1, as the BL created it."""
    return await bl_client.post("/programs", {"programName": "prog-1"}, status=201)
