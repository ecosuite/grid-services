# syntax=docker/dockerfile:1
#
# The OpenADR 3 test VTN, with its tests and the end-to-end suite alongside
# it so that both can run anywhere the VTN is deployed. Built from
# test-servers/, so that it can take in test-servers/common:
#
#   docker build -f test-servers/openadr3/Dockerfile test-servers
#   docker compose up test-openadr3                         the VTN on 127.0.0.1:8082
#   docker run --rm grid-services-test-openadr3:latest pytest   its tests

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

WORKDIR /app/openadr3
COPY common/ /app/common/
COPY openadr3/pyproject.toml openadr3/uv.lock ./
RUN uv sync --locked --no-install-project
COPY openadr3/test_openadr3/ test_openadr3/
COPY openadr3/tests/ tests/
COPY openadr3/e2e/ e2e/

RUN useradd --system --no-create-home test-openadr3
USER test-openadr3

EXPOSE 8080
HEALTHCHECK --interval=5s --timeout=3s --retries=10 \
    CMD python -c "import os, urllib.request; port = os.environ.get('TEST_OPENADR3_PORT') or os.environ.get('PORT') or 8080; urllib.request.urlopen(f'http://127.0.0.1:{port}/healthz')"
CMD ["python", "-m", "test_openadr3"]
