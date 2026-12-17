# playground

A web page for trying out the worker over OpenADR 2.0b, OpenADR 3 and
CSIP-AUS. You act as the utility:

1. Connect a VEN
2. Send it an event
3. See what was sent, what the worker understood and what came back.

## Running

From the [repository root](../../):

```sh
docker compose --profile playground up --build
```

Then open [http://127.0.0.1:8083](http://127.0.0.1:8083). It starts with one
VEN connected for each protocol. From there you can:

- Connect more VENs, or remove them.
- Send events, from a preset or your own values, and cancel them.
- Click an event to see the request that made it.
- Mark a CSIP-AUS event as started or finished on site, which Ecosuite would
  normally do.
- Reset a VEN that has stopped working, such as after its test server
  restarts. This deletes its events.

For faults, reports and exchange logs, use the test servers' own pages,
linked at the top.

> [!WARNING]
> Never give it real credentials. It has no login, and it encrypts secrets for
> the compose stack's key pair, which is public.

## How it works

```mermaid
flowchart LR
    browser[Browser] --> playground[Playground]
    playground -->|control APIs| servers[Test servers]
    playground <-->|"as Ecosuite's API"| db[(Postgres)]
    worker[Worker] <--> db
    worker -->|polls| servers
```

The playground stands in for the utility, through the test servers, and for
Ecosuite's API, through the worker's database. It never talks to the worker
directly, and it leaves connections it didn't make alone.

| File                           | Contents                               |
| ------------------------------ | -------------------------------------- |
| `playground/servers.py`        | A client for each test server          |
| `playground/worker.py`         | Reads and writes the worker's database |
| `playground/control.py`        | The page's API                         |
| `playground/static/`           | The page. Plain files, no build step   |

## Configuration

Compose sets everything you need.

| Variable                       | Default                     | Purpose                               |
| ------------------------------ | --------------------------- | ------------------------------------- |
| `PLAYGROUND_DATABASE_URL`      | Required                    | The worker's database                 |
| `PLAYGROUND_WORKER_PUBLIC_KEY` | Required                    | The worker's public key               |
| `PLAYGROUND_PORT`, `PORT`      | `8080`                      | HTTP port                             |
| `PLAYGROUND_OPENADR2B_URL`     | `http://test-vtn:8080`      | OpenADR 2.0b test VTN                 |
| `PLAYGROUND_OPENADR3_URL`      | `http://test-openadr3:8080` | OpenADR 3 test VTN                    |
| `PLAYGROUND_CSIPAUS_URL`       | `http://test-csipaus:8080`  | CSIP-AUS test server                  |
| `PLAYGROUND_LOG_LEVEL`         | `info`                      | `debug`, `info`, `warning` or `error` |

## Tests

From the repository root:

```sh
docker compose --profile playground build playground
docker run --rm grid-services-playground:latest pytest   # unit tests
docker compose --profile e2e run --rm e2e-playground     # end-to-end, with the real worker
```
