"""Runs the playground. The README lists its settings."""

import asyncio
import logging
import os
from contextlib import suppress
from typing import AsyncIterator

from aiohttp import ClientSession, web

from playground.control import Playground, errors, no_cache
from playground.servers import CsipAus, OpenAdr2b, OpenAdr3
from playground.worker import Worker


def required(name: str) -> str:
    value = os.environ.get(name)
    if not value:
        raise SystemExit(f"{name} is not set")
    return value


# Each test server's URL setting, its default, and its page in the browser.
SERVERS = [
    (OpenAdr2b, "PLAYGROUND_OPENADR2B_URL", "http://test-vtn:8080", "http://127.0.0.1:8080"),
    (OpenAdr3, "PLAYGROUND_OPENADR3_URL", "http://test-openadr3:8080", "http://127.0.0.1:8082"),
    (CsipAus, "PLAYGROUND_CSIPAUS_URL", "http://test-csipaus:8080", "http://127.0.0.1:8081"),
]


def build_app(worker: Worker) -> web.Application:
    playground = Playground(worker)

    async def running(app: web.Application) -> AsyncIterator[None]:
        async with ClientSession() as http:
            playground.servers = {
                kind.protocol: kind(http, os.environ.get(name) or url, page)
                for kind, name, url, page in SERVERS}
            setting_up = asyncio.create_task(playground.set_up_when_ready())
            yield
            setting_up.cancel()
            with suppress(asyncio.CancelledError):
                await setting_up

    app = web.Application(middlewares=[errors])
    app.add_routes(playground.routes())
    app.on_response_prepare.append(no_cache)
    app.cleanup_ctx.append(running)
    return app


def main() -> None:
    logging.basicConfig(level=os.environ.get("PLAYGROUND_LOG_LEVEL", "info").upper(),
                        format="%(asctime)s %(levelname)s %(name)s: %(message)s")
    worker = Worker(required("PLAYGROUND_DATABASE_URL"), required("PLAYGROUND_WORKER_PUBLIC_KEY"))
    port = int(os.environ.get("PLAYGROUND_PORT") or os.environ.get("PORT") or 8080)
    web.run_app(build_app(worker), host="0.0.0.0", port=port, access_log=None)


if __name__ == "__main__":
    main()
