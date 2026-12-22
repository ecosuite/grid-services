# syntax=docker/dockerfile:1
#
# The playground, with its tests and its end-to-end smoke test alongside
# it.

ARG PYTHON_VERSION=3.12
ARG UV_VERSION=0.8.3

FROM ghcr.io/astral-sh/uv:${UV_VERSION} AS uv

FROM python:${PYTHON_VERSION}-slim-bookworm

COPY --from=uv /uv /usr/local/bin/uv

ENV UV_COMPILE_BYTECODE=1 \
    UV_LINK_MODE=copy \
    UV_PYTHON_DOWNLOADS=never \
    UV_PROJECT_ENVIRONMENT=/opt/venv \
    PATH=/opt/venv/bin:$PATH \
    PYTHONUNBUFFERED=1

WORKDIR /app/playground
COPY common/ /app/common/
COPY playground/pyproject.toml playground/uv.lock ./
RUN uv sync --locked --no-install-project
COPY playground/playground/ playground/
COPY playground/tests/ tests/
COPY playground/e2e/ e2e/

RUN useradd --system --no-create-home playground
USER playground

EXPOSE 8080
HEALTHCHECK --interval=5s --timeout=3s --retries=10 \
    CMD python -c "import os, urllib.request; port = os.environ.get('PLAYGROUND_PORT') or os.environ.get('PORT') or 8080; urllib.request.urlopen(f'http://127.0.0.1:{port}/healthz')"
CMD ["python", "-m", "playground"]
