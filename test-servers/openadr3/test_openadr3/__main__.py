"""Runs the OpenADR 3 test VTN.

Configured through the environment:

    TEST_OPENADR3_PORT, PORT         HTTP port (default 8080)
    TEST_OPENADR3_BASE_PATH          where the OpenADR 3 API is served
                                     (default /openadr3/3.0.1); tokens come
                                     from <base path>/auth/token
    TEST_OPENADR3_TOKEN_SECONDS      expires_in of tokens for clients that set
                                     none (default 3600)
    TEST_OPENADR3_CONTROL_TOKEN      bearer token for /api; unset leaves it open
    TEST_OPENADR3_LOG_LEVEL          debug, info, warning or error (default info)
"""

import logging
import os

from aiohttp import web
from test_common.control import control_middleware
from test_common.solarnetwork import FakeSolarNetwork

from test_openadr3.control import ControlApi
from test_openadr3.openadr import OpenadrEndpoints
from test_openadr3.state import Vtn

DEFAULT_BASE_PATH = "/openadr3/3.0.1"


def base_path(text: str) -> str:
    """A path that starts with / and does not end with one; empty for the root."""
    path = text.strip().strip("/")
    return f"/{path}" if path else ""


def build_app(vtn: Vtn, token: str | None) -> web.Application:
    solarnetwork = FakeSolarNetwork()
    app = web.Application(middlewares=[control_middleware(token)])
    app.add_routes(OpenadrEndpoints(vtn).routes())
    app.add_routes(solarnetwork.routes())
    app.add_routes(ControlApi(vtn).routes())
    app.add_routes(solarnetwork.control_routes())
    return app


def main() -> None:
    level = os.environ.get("TEST_OPENADR3_LOG_LEVEL", "info").upper()
    logging.basicConfig(level=level, format="%(asctime)s %(levelname)s %(name)s: %(message)s")

    token_seconds = int(os.environ.get("TEST_OPENADR3_TOKEN_SECONDS", 3600))
    if token_seconds <= 0:
        raise SystemExit("TEST_OPENADR3_TOKEN_SECONDS must be positive")
    vtn = Vtn(base_path=base_path(os.environ.get("TEST_OPENADR3_BASE_PATH", DEFAULT_BASE_PATH)),
              default_token_seconds=token_seconds)
    token = os.environ.get("TEST_OPENADR3_CONTROL_TOKEN") or None
    if token is None:
        logging.getLogger("test_openadr3").warning(
            "TEST_OPENADR3_CONTROL_TOKEN is not set; the control API is open")
    port = int(os.environ.get("TEST_OPENADR3_PORT") or os.environ.get("PORT") or 8080)
    logging.getLogger("test_openadr3").info("serving OpenADR 3.0.1 under %s on port %d",
                                            vtn.base_path or "/", port)
    web.run_app(build_app(vtn, token), host="0.0.0.0", port=port, access_log=None)


if __name__ == "__main__":
    main()
