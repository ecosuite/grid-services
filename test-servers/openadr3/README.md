# test-openadr3

An OpenADR 3.0.1 VTN for testing grid-services' `openadr3` connections, and
the home of their end-to-end suite.

It plays the utility's two OpenADR 3 parts. Toward the worker it is the
VTN: it issues OAuth tokens and serves programs, events, vens and reports
the way the 3.0.1 OpenAPI spec describes them. Toward a test or a person it
is the business logic (BL) side: through a control API and a page you
provision OAuth clients, write programs and events, see the reports VENs
send, and make requests fail on purpose.

## Running

From the repository root:

```sh
docker compose up --build test-openadr3
```

It runs only locally and in CI; unlike the other two test servers, it is
not deployed to Render's Test environment.

The page and control API are on <http://127.0.0.1:8082>. Give a
connection this `vtn_url`:

```
http://test-openadr3:8080/openadr3/3.0.1
```

Its token URL is the default, `<vtn_url>/auth/token`. A connection's OAuth
client must exist on the VTN first; provision it with its secret:

```sh
curl -X PUT http://127.0.0.1:8082/api/clients/site-1 \
  -H 'Content-Type: application/json' -d '{"secret": "a secret"}'
```

## What it does

It keeps everything in memory, so a restart forgets every client, token,
program, event, ven and report.

- OAuth 2.0 client credentials at `POST <base>/auth/token`, with the
  credentials in a form-encoded body. Bad client credentials get 400
  `invalid_client`; a missing, unknown or expired bearer token gets 401
  with `WWW-Authenticate`; a token without the operation's scope gets 403.
- Programs, events, vens, ven resources and reports, with every write
  checked against the spec's schemas: objectIDs, RFC 3339 times with a
  zone, ISO 8601 durations, valuesMaps and required fields. A bad body is a
  400 problem that names the field. Unknown fields are dropped. A ven's
  resources are written under `/vens/{id}/resources`, not inside the ven.
- Its own timestamps are RFC 3339 in UTC with milliseconds, and
  `modificationDateTime` moves on every change.
- Lists page with `skip` and `limit` (at most 50) after filtering, in
  creation order.
- Per-VEN access control. A VEN client owns the one ven it creates or is
  given, and sees only that ven and the reports under its name. It sees an
  event that has no targets, or one whose every target entry matches its
  ven: VEN_NAME, PROGRAM_NAME of the event's program, RESOURCE_NAME of its
  resources, or any other type among the ven's own targets. This is the
  worker's AND rule, so the worker's own target filter is only exercised by
  clients that turn the VTN's off. BL clients see everything.
- A report must be posted under the caller's ven's name, about a known
  event in the given program. Duplicates are kept, never refused with 409,
  so a test can see a report sent twice.
- Every request to the OpenADR 3 API is logged, with the client secret and
  access tokens redacted, and can be failed by a fault from the control
  API.
- It also serves the fake SolarNetwork from [test-common](../common/README.md)
  for the worker's reports.

Not implemented: subscriptions, which answer 501 once the token checks
out, because the worker polls and has no address for a webhook; HTTP Basic
client authentication at the token endpoint; refresh tokens. There is no
TLS.

## Configuration

| Variable | Default | Purpose |
| --- | --- | --- |
| `TEST_OPENADR3_PORT`, `PORT` | `8080` | HTTP port |
| `TEST_OPENADR3_BASE_PATH` | `/openadr3/3.0.1` | Where the OpenADR 3 API is served. Tokens come from `<base path>/auth/token` |
| `TEST_OPENADR3_TOKEN_SECONDS` | `3600` | `expires_in` of tokens for clients that set none. Must be positive |
| `TEST_OPENADR3_CONTROL_TOKEN` | unset | Bearer token for `/api`. Unset leaves the API open |
| `TEST_OPENADR3_LOG_LEVEL` | `info` | `debug`, `info`, `warning` or `error` |

## Control API

JSON under `/api`. Programs, events and vens in it are OpenADR 3 objects,
checked as the spec API checks a BL write. There is no server-wide
switch: each behaviour switch belongs to a client, so suites can share one
server. Times are ISO 8601 in UTC.

| Method and path | Effect |
| --- | --- |
| `GET /api/vtn` | `base_path`, `token_path` and `default_token_seconds` |
| `GET /api/clients` | Every OAuth client, without its secret |
| `PUT /api/clients/{client_id}` | Adds or replaces a client (below). Replacing revokes its tokens but keeps its ven |
| `GET`, `DELETE /api/clients/{client_id}` | One client. Deleting revokes its tokens and unbinds its ven |
| `POST /api/clients/{client_id}/expire-tokens` | Expires the client's live tokens: `{"expired": n}` |
| `GET`, `POST /api/programs` | Programs; a duplicate `programName` is 409 |
| `GET`, `PUT`, `DELETE /api/programs/{id}` | One program. Deleting it deletes its events |
| `GET /api/events?programID=` | Every event, whoever it targets |
| `POST /api/events` | Creates an event |
| `GET`, `PUT`, `DELETE /api/events/{id}` | One event. `PUT` replaces it and moves `modificationDateTime` |
| `GET /api/vens` | Every ven with its client and resources |
| `GET /api/vens/{ven_name}` | One ven |
| `PUT /api/vens/{ven_name}` | `{"client_id"?, "targets"?, "attributes"?}` provisions or updates a ven as the BL would. Fields left out keep their values; `client_id` binds the ven to that client, and null unbinds it |
| `DELETE /api/vens/{ven_name}` | Deletes the ven, its resources and its reports |
| `GET /api/reports?clientName=&eventID=&programID=` | Reports in arrival order |
| `GET /api/messages?client_id=&method=&path=&after=` | The exchange log, oldest first. `path` is a prefix below the base path; `after` a `seq` |
| `GET`, `POST`, `DELETE /api/faults` | Faults (below). `DELETE` takes `?client_id=` to clear only that client's |
| `PUT /api/solarnetwork/tokens/{token}`, `PUT /api/solarnetwork/streams`, `GET /api/solarnetwork/requests` | The fake SolarNetwork's control routes |

A client:

```json
{"secret": "a secret", "role": "ven", "token_seconds": null,
 "page_cap": null, "filter_events_by_target": true}
```

`secret` is required. `role` is `ven` (the default) or `bl`. `scopes`
defaults to `read_all write_reports write_vens` for a VEN and adds
`write_programs write_events` for the BL. The three switches change what
the VTN does for this client only:

- `token_seconds` is the lifetime of its tokens.
- `page_cap` (1 to 50) shortens every page it reads, to test paging.
- `filter_events_by_target: false` shows it every event, as the reference
  implementation does, so that the worker's own target filter is tested.

An event, starting at a fixed time with two five-minute SIMPLE intervals:

```json
{"programID": "program-3f2a9c01b7de",
 "intervalPeriod": {"start": "2026-12-08T10:00:00Z", "duration": "PT5M"},
 "intervals": [{"id": 0, "payloads": [{"type": "SIMPLE", "values": [1]}]},
               {"id": 1, "payloads": [{"type": "SIMPLE", "values": [2]}]}]}
```

A fault fails the next `count` OpenADR 3 requests that match its
`method`, `path` prefix and `client_id` (each optional), the token endpoint
included, with a problem body of its `status`:

```json
{"status": 503, "count": 1, "method": "POST", "path": "/reports",
 "client_id": "site-1", "after": false}
```

With `after: true` the request is carried out first, and only its answer
is replaced: a report posted that way is stored although the VEN hears 503,
as when an answer is lost.

## Tests

`tests/` drives the server in process with an OpenADR 3 client for each
side and the control API. It needs neither the worker nor the database:

```sh
uv run pytest                                               # here
docker run --rm grid-services-test-openadr3:latest pytest   # in the image
```

`e2e/` holds the suite that runs the worker against this VTN, driven
through the database as the API does and through the control API as a
utility does:

```sh
docker compose --profile e2e run --rm e2e-openadr3
```

`e2e/test_registration.py`, `e2e/test_events.py` and `e2e/test_reports.py`
cover tokens and registration, events (new, changed, deleted, targeted,
paged, refused, and token expiry and refusal), and reports read from the
fake SolarNetwork. Each test makes its own OAuth client, program, ven,
connection and SolarNetwork stream with unique names, sets only its own
client's switches, names its client in every fault, and deletes what it
made afterwards (a stream is emptied), so the
suite is safe to run against a database, worker and VTN other people are
using. Deleting connections needs more than the API role's grants, though.
The suite is configured through the environment; see `e2e/conftest.py`.
It takes about five minutes, a minute of which is the lost-answer report
test waiting out the worker's first retry.

## Why not the reference implementation

The OpenADR Alliance's reference VTN shows how the API is meant to behave,
but tests against it would pass or fail for the wrong reasons. Its
timestamps are not ISO 8601, its `skip` ignores the filters, it has no
per-VEN access control, its credentials are hard-coded, it answers bad
tokens with 403 rather than 401, and its webhooks do not work. This VTN is
written from the 3.0.1 OpenAPI spec instead.

The VTN uses Python 3.12, with dependencies locked in `uv.lock`. Its image
is built from `test-servers/` so it can include test-common:

```sh
docker build -f test-servers/openadr3/Dockerfile test-servers
```
