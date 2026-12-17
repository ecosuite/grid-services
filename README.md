# grid-services

[![CI](https://github.com/ecosuite/grid-services/actions/workflows/ci.yml/badge.svg)](https://github.com/ecosuite/grid-services/actions/workflows/ci.yml)

grid-services connects Ecosuite sites to utility and demand response
programs. For each site it registers with the program, polls it for events
and limits, answers them, and reports the site's telemetry back.

It is a single worker process, and it is open source under the MIT License.

![Where each protocol sits: OpenADR and CSIP-AUS between program servers and grid-services, DNP3 and SunSpec Modbus at SolarNetwork](assets/protocols.svg)

Each protocol is spoken on one link, shown in colour. grid-services
handles the ones that face a program's server, and turns them into the same
events and limits for Ecosuite whichever program they came from.
[SolarNetwork](https://solarnetwork.net) handles the ones at the site:
SunSpec Modbus to the devices and DNP3 to a utility's SCADA. It also
supplies the telemetry that grid-services reports back.

## Protocols

| Protocol | Role | Details |
| --- | --- | --- |
| [OpenADR 2.0b](src/protocols/openadr2b/README.md) | Virtual end node (VEN) | Simple HTTP pull. Events, opt in and out, and telemetry and history reports |
| [CSIP-AUS](src/protocols/csipaus/README.md) v1.1a and v1.2 | IEEE 2030.5 utility client | Registration, dynamic operating envelopes with program primacy, DER capability, settings and status, and readings |
| [OpenADR 3.0.1](src/protocols/openadr3/README.md) | Virtual end node (VEN), polling | In testing |

These run on the client side: the worker connects to a program's server and
is not one itself. OpenADR 3 is JSON over HTTPS with an OAuth 2.0 token, and
the worker polls for events rather than taking webhooks, as it does for
2.0b. We test CSIP-AUS against ANU's
[CACTUS](test-servers/cactus/README.md) conformance harness.

A protocol is an adapter in `src/protocols`, with its own tables. The
runner, the events and the telemetry are shared, so adding one doesn't
touch the others.

## How it works

The worker talks to the rest of Ecosuite only through Postgres. Ecosuite
writes connections, credentials and commands. The worker writes back
connection health, events, the limits in force and a record of every
report it sent.

The worker stops at "event written to the database". Deciding what a site
does about an event, and telling the site to do it, is Ecosuite's job.

Each enabled connection gets its own runner thread, which polls at the rate
the program asks for. That is the VTN's poll interval for OpenADR 2.0b, and
each resource's `pollRate` for CSIP-AUS, 900 seconds when the server gives
none. OpenADR 3 gives no interval, so openadr3 connections poll every
`poll_interval_seconds`, or 30 seconds, with jitter.

## Security

- **No inbound ports.** The worker only makes outbound HTTPS connections,
  and the API reaches it only through the database.
- **TLS 1.2 or newer**, with the cipher suites each standard asks for:
  `ECDHE-ECDSA-AES128-CCM8` for IEEE 2030.5, and the OpenADR 2.0b profile's
  AES-128 SHA-256 suites. OpenADR 3 names none, so it gets libcurl's
  defaults.
- **X.509 certificates in both directions.** The server's certificate is
  checked against the CA you give each connection. The worker presents a
  client certificate, which CSIP-AUS requires and OpenADR allows. A
  CSIP-AUS device's identity, its LFDI, is derived from that certificate.
- **OAuth 2.0 for OpenADR 3.** The worker fetches a token with the
  connection's client credentials and sends it on every request. A client
  certificate can still be added, and is presented to the token endpoint
  too. Neither the secret nor a token is ever written to the audit trail.
- **Secrets are sealed at rest.** Client keys, OAuth client secrets and
  SolarNetwork tokens are encrypted with the worker's public key (libsodium
  `crypto_box_seal`) before they reach the database. Only the worker can
  open them, so the API and a database backup can't.
- **Least privilege.** The API logs in as its own Postgres role, with
  [grants](#deploying) on only the tables it uses.
- **An audit trail.** The `activity` table records who did what to each
  connection and event, with the raw protocol exchange. `report_deliveries`
  records every report sent.

## Reliability

- **Restart at any time.** Everything the worker needs to carry on is in
  the database, and it compares each poll against what's stored, so a
  restart loses nothing.
- **Standby workers.** Each runner holds a Postgres advisory lock on its
  connection. A second worker waits, and takes the connection over if the
  first one stops.
- **Failures are retried.** A failed poll is retried with exponential
  backoff and jitter, from 5 seconds up to 5 minutes. CSIP-AUS uses the
  retry schedule its own guide gives. Errors that need an operator stop the
  retries and show up in `connection_health`.
- **Limits outlive the connection.** If a CSIP-AUS server can't be reached,
  the stored controls keep running, then the program's defaults.
- **Bad data is refused, not guessed at.** The worker rejects an event it
  can't act on, and any CSIP-AUS document it doesn't fully understand,
  because skipping part of one could hide a limit. OpenADR 3 events are
  treated the same way. The one exception is a payload type the worker
  doesn't support at all, such as GHG, which is listed and kept but not acted
  on.

## Running it locally

You need Docker. From the repository root:

```sh
docker compose up --build                                            # Postgres, migrations, worker and test servers
docker compose --profile test run --rm test                          # unit and integration tests
TEST_VTN_REPORT_SECONDS=5 docker compose --profile e2e run --rm e2e  # OpenADR 2.0b end-to-end tests
docker compose --profile e2e run --rm e2e-openadr3                   # OpenADR 3 end-to-end tests
docker compose run --rm worker grid-services keygen                  # a new worker key pair
docker compose --profile playground up --build                       # the same stack and the playground
```

> [!NOTE]
> Give the [playground](test-servers/playground/README.md) a try! It's the
> quickest way to see everything at work.

| Service | Address |
| --- | --- |
| Postgres | `127.0.0.1:5433`. Database, user and password are all `grid_services` |
| OpenADR 2.0b test VTN | <http://127.0.0.1:8080> |
| CSIP-AUS test server | <http://127.0.0.1:8081> |
| OpenADR 3 test VTN (`test-openadr3`) | <http://127.0.0.1:8082> |
| Playground, with its profile | <http://127.0.0.1:8083> |

The compose worker sends OpenADR 3 reports 2 seconds after the data is in,
rather than 20, so the end-to-end tests stay short.

The integration tests drop the schema in `GRID_SERVICES_TEST_DATABASE_URL`,
so never point that at a real database.

## Configuration

| Variable | Purpose |
| --- | --- |
| `GRID_SERVICES_DATABASE_URL` | libpq connection string. Required |
| `GRID_SERVICES_SECRET_KEY` | The worker's secret key, for opening sealed secrets |
| `GRID_SERVICES_WORKER_ID` | Recorded in `connection_state.worker_id`. Defaults to the hostname |
| `GRID_SERVICES_LOG_LEVEL` | `trace`, `debug`, `info`, `warn` or `error` |
| `GRID_SERVICES_CSIPAUS_PEN` | Your IANA Private Enterprise Number, used in CSIP-AUS reading mRIDs. Defaults to 0 |
| `GRID_SERVICES_OPENADR3_REPORT_SETTLE_SECONDS` | How long after a reported interval ends an OpenADR 3 report is sent, 0 to 3600. Defaults to 20 |

## Using the database

The migrations in `db/migrations` are the worker's contract with its
clients. They comment the tables and their less obvious columns, so `\d+`
in psql is a good reference.

To set up and run a connection:

1. Insert the connection and its protocol settings in one transaction.
   `site_id` is Ecosuite's site id and the key everything joins on.
   `site_code` is only for display, because codes repeat across projects.
2. Seal client keys, OAuth client secrets and SolarNetwork secrets with the
   worker's public key, as base64. `grid-services seal PUBLIC_KEY < key.pem`
   does it for you.
3. Send a command by inserting into `connection_commands`: `register`,
   `unregister`, `test`, `pause`, `resume`, `opt_out`, `opt_in` or
   `reload_config`. Wait for the result by listening or polling. A command
   still pending after two minutes fails.
4. Read events from the `event_state` view and health from
   `connection_health`.

To change configuration, update the rows. A trigger tells the worker, and
it restarts the connection. To stop a connection, disable it, or archive it
to retire it. Either way the worker unregisters it first, where the
protocol allows.

The worker sends a Postgres notification when something changes. Each
payload is a single id:

| Channel | Sent when |
| --- | --- |
| `grid_services_config` | A connection or its settings changed |
| `grid_services_commands` | A command was inserted |
| `grid_services_command_results` | A command finished |
| `grid_services_events` | An event changed or was deleted |
| `grid_services_health` | A connection's health may have changed |
| `grid_services_reports` | A report request started or ended, a report was sent, or an OpenADR 3 report was planned or changed status |
| `grid_services_limits` | A CSIP-AUS connection's caps changed |

Notifications aren't queued, so read the tables once after you connect.

## Deploying

The `Dockerfile` builds the worker image, which runs anywhere Docker and
Postgres do: a managed cloud, your own cloud account, or on premises. The
image includes dbmate and the migrations. Run them before each new version
starts:

```sh
dbmate --env=GRID_SERVICES_DATABASE_URL --migrations-dir=/app/db/migrations --no-dump-schema up
```

We deploy on Render, as `render.yaml` describes. `master` deploys to
Production and `stage` to Test once CI passes. Test also runs the OpenADR
2.0b test VTN and the CSIP-AUS test server. The OpenADR 3 test VTN
(`test-openadr3`) and the playground are not in `render.yaml`; they run only
locally and in CI.

For each environment, once:

1. Generate a key pair with `grid-services keygen`. Give the worker the
   secret key and the API the public key.
2. Create the role the API logs in as. It must not be a member of the role
   that owns the tables, because that's how the triggers tell the worker
   apart from a client.

   ```sql
   CREATE ROLE ecosuite_api LOGIN PASSWORD '...';
   GRANT USAGE ON SCHEMA public TO ecosuite_api;
   GRANT SELECT, INSERT, UPDATE, DELETE ON connections, client_credentials, openadr2b_connections,
       csipaus_connections, telemetry_points, openadr2b_report_offers, connection_data_credentials,
       csipaus_der, csipaus_readings, openadr3_connections, openadr3_report_points, events
       TO ecosuite_api;
   GRANT SELECT, INSERT ON connection_commands, activity TO ecosuite_api;
   GRANT SELECT ON connection_state, connection_health, event_state, event_responses,
       csipaus_events, csipaus_limits, openadr2b_report_requests, openadr3_events,
       openadr3_reports, report_deliveries TO ecosuite_api;
   GRANT USAGE ON ALL SEQUENCES IN SCHEMA public TO ecosuite_api;
   ```

   Extend the grants when a migration adds a table.

## Developing

| Path | Contents |
| --- | --- |
| `src/core` | The runner, the event sink, and the adapter and store interfaces. It depends on neither Postgres nor any protocol, and the build enforces that |
| `src/protocols/<protocol>` | One protocol's adapter and its tables |
| `src/store` | All of the SQL |
| `src/datum`, `src/crypto` | The SolarNetwork reader, and sealed secrets |
| `db/migrations` | The schema, as dbmate migrations |
| `tests` | Unit tests with an in-memory store, and the Postgres integration tests |
| `test-servers` | A test server for each protocol (`openadr2b`, `openadr3`, `csipaus`), the end-to-end suites, the playground, and the CACTUS harness |
| `vendor` | EPRI's liboadr, the IEEE 2030.5 and CSIP-AUS bindings, and the CodeSynthesis XSD runtime. We maintain all of it ourselves |

CI runs the unit, integration and end-to-end tests on every push and pull
request, and the integration tests run every migration up and down. The
CACTUS harness takes much longer, so you run it by hand.

Some checks validate documents against IEEE's `sep.xsd`. IEEE doesn't allow
it to be redistributed, so it isn't in this repository, and those checks
are skipped when it's missing.

To add a migration, create a new timestamped file in `db/migrations` with
`-- migrate:up` and `-- migrate:down` sections. Never edit one that has
already run somewhere shared.

## License

grid-services is released under the [MIT License](LICENSE). The vendored
code keeps its own licenses: liboadr is BSD 3-Clause
([EPRI_LICENSE.txt](EPRI_LICENSE.txt)), and the CodeSynthesis XSD runtime
is GPLv2 with the FLOSS exception in `vendor/xsd-4.0.0/`.
