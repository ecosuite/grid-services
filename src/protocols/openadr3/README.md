# OpenADR 3.0.1

For each `openadr3` connection the worker acts as a VEN that polls: JSON
over HTTPS, with an OAuth 2.0 client-credentials token on every request. It
follows one program, stores the program's events, and sends the reports
those events ask for. It takes no subscriptions or webhooks, since the
worker has no inbound port.

## Settings

Each connection has one `openadr3_connections` row, inserted in the same
transaction as the connection.

| Column | Meaning |
| --- | --- |
| `vtn_url` | The VTN's versioned base URL, such as `https://vtn.example/openadr3/3.0.1`. Request paths are added to it, so the version is never assumed |
| `token_url` | The OAuth token endpoint. Leave it null to use `<vtn_url>/auth/token` |
| `oauth_client_id` | The OAuth client id the VTN operator gave you. Not to be confused with `connection_state.client_id`, which is the VEN name |
| `client_secret_sealed` | The OAuth client secret, sealed for the worker |
| `scope` | The scopes each token is asked for, space-separated. Leave it null to leave them to the VTN |
| `ven_name` | The VEN's name on the VTN |
| `program_name` | The one program the connection follows |
| `targets` | More of the VEN's identity for matching event targets, such as `[{"type": "GROUP", "values": ["north"]}]` |
| `accepted_payloads` | Payload types the site can act on: `SIMPLE` (the default), `PRICE`, `EXPORT_PRICE`, `IMPORT_CAPACITY_LIMIT`, `EXPORT_CAPACITY_LIMIT` and `DISPATCH_SETPOINT` |
| `ca_cert_pem`, `verify_server_certificate` | How the VTN's certificate is checked |

You can't change `vtn_url`, `ven_name` or `program_name` while the
connection is registered. Adding or removing a trailing slash is fine, and
so is a new secret.

Seal the client secret with the worker's public key, with
`grid-services seal PUBLIC_KEY` or the API, as for client keys. A
connection whose secret the worker can't open has an invalid
configuration.

A client certificate is optional. Give the connection one through
`client_credentials` if the VTN wants mutual TLS. The worker uses one HTTP
client for the token endpoint and the VTN, so the certificate and the TLS
settings apply to the token host too.

## Registration and polling

Registering fetches a token, then finds the program by its exact
`programName`, then looks for the VEN object by `venName` and creates it
with `POST /vens` if the VTN has none. A program the VTN doesn't have, or
has twice, is a registration error; for a missing one it lists the
programs the VTN has. So is a VTN that won't let the client create its
VEN: ask the utility to provision it, with this name, for this OAuth
client.

`connection_state.client_id` is the VEN name, and `registration_id` is the
VTN's id for the VEN object. Show the client as `VEN <name>`. The `test`
command checks the token, the program and the VEN object without creating
anything.

OpenADR 3 gives no poll interval, so the worker polls at the connection's
`poll_interval_seconds`, or every 30 seconds, with `poll_jitter`. Each poll
checks that the VEN object and the program are still there, then lists the
program's events. If the VTN loses the VEN object, the registration is
cancelled and an operator needs to register again. If it loses the program
id, the worker registers again by itself, which finds the program by name
if the VTN has recreated it.

OpenADR 3 has no deregistration. Unregistering asks nothing of the VTN and
leaves the VEN object there, since the utility may have provisioned it.

A token is kept until shortly before it expires. When the VTN answers 401
or 403, the worker fetches a fresh token and tries once more. Neither the
secret nor a token is ever written to the activity log's exchange record.

## Events

Each VTN event becomes one `events` row, keyed by the VTN's event id, with
the rest in `openadr3_events`. The raw event is kept there too, so payloads
the worker doesn't act on can still be read.

### Changes

OpenADR 3 events have no modification number the worker can trust, so it
hashes each event with everything its handling depends on:

- the event, without null members and without its `createdDateTime` and
  `modificationDateTime`;
- the program's payload descriptors and the connection's
  `accepted_payloads`;
- the VEN's identity (below), only when the event or one of its report
  descriptors has targets;
- the report points, only when the event has report descriptors.

An event whose hash is unchanged is left alone. A changed one is handled
again and stored with the next modification number, starting from 0. So
changing `accepted_payloads`, the connection's `targets`, the VEN object's
targets on the VTN or the report points re-evaluates the events they can
affect, and bumps the modification number of those stored again. A change
replaces the whole event.

### Status

An event is stored as pending or active by the clock when the worker
stores it, and completed once its end, including the randomization window,
passes while the VTN still lists it. The worker doesn't move pending to
active as time passes; `program_status` is what the program last said.

An open event the VTN no longer lists is confirmed with
`GET /events/{id}` before it ends. A 404 ends it: completed if its end has
passed, cancelled otherwise. So does a 403 even with a fresh token, as the
VTN no longer lets the VEN see the event. A 200 means it is still there,
and it is handled as if listed, which closes the race in which a deletion
between pages shifts an event past the worker, and it is completed once its
end passes. At most 20 events are confirmed per poll and the rest wait for
the next one; those not confirmed lately go first.

An ended event that the VTN lists again is handled again and, if the worker
can act on it, stored with the next modification number, which reopens it.

A new event that has already ended is skipped silently, so registering
again doesn't fill the activity log with the program's history. Every poll
does page through the program's whole history, because `GET /events` has
no time filter.

### Payloads

Events are refused, not guessed at. The worker acts on six payload types,
gated by `accepted_payloads`:

| Payload type | Value | Units | Signal (name / type / value) |
| --- | --- | --- | --- |
| `SIMPLE` | One whole number, 0 to 3 | Not read | `SIMPLE` / `level` / the level |
| `PRICE` | One number | `KWH` and a currency | `PRICE` / `price` / currency per kWh |
| `EXPORT_PRICE` | One number | `KWH` and a currency | `EXPORT_PRICE` / `price` / currency per kWh |
| `IMPORT_CAPACITY_LIMIT` | One number, 0 or more | `KW` | `import` / `limit` / W |
| `EXPORT_CAPACITY_LIMIT` | One number, 0 or more | `KW` | `export` / `limit` / W |
| `DISPATCH_SETPOINT` | One number | `KW` | `DISPATCH_SETPOINT` / `setpoint` / W |

The limit signals have the same shape as CSIP-AUS caps, so Ecosuite can
treat both protocols' limits alike. Units and currency come from the
event's payload descriptors, then the program's. Each signal has one
interval per event interval.

The worker refuses an event, and doesn't store it, when:

- it carries one of the six types that isn't in `accepted_payloads`,
  because acting on part of it could hide a limit;
- an accepted type is missing from an interval, given twice in one, or has
  a bad value or units it can't use;
- it carries no accepted type at all;
- any string in it has a NUL character (`\u0000`), which PostgreSQL can't
  store.

Other types, such as `GHG`, `ALERT_*` or `CURVE`, are listed in the
activity log as not acted on, and the event is still stored.

A refused new event is logged once per version while the worker runs. A
stored event that the
program changes into one the worker can't act on ends, and the activity
log says why.

### Targets

An event applies when it has no targets, or when **every** targets entry
names a value the VEN has of that type. That is AND across entries and OR
within one. The VEN's identity is:

- `VEN_NAME`: `ven_name`;
- `PROGRAM_NAME`: `program_name`;
- `RESOURCE_NAME`: the `resource_name` of each report point;
- the string values in the connection's `targets`;
- the string values in the VEN object's `targets` on the VTN.

A target type the VEN has no value of never matches. A stored event that
stops targeting the VEN ends. The worker never asks the VTN to filter by
target. The test VTN applies the same AND rule.

### Opting and timing

OpenADR 3 has no opt answers. Events are stored with `responseRequired`
false, so opt commands, and opting out while paused, only change what the
worker records; the program isn't told.

The event-level `randomizeStart` is stored as `start_after_seconds`. The
worker doesn't pick the delay itself and leaves the choice to Ecosuite.

## Reports

`openadr3_report_points` says which telemetry point answers each report
payload. `USAGE` needs an `energy_real` point in Wh and is sent in `KWH`.
`DEMAND` needs a `power_real` point in W and is sent in `KW`. The point's
reduce decides what each interval's value is: `difference` for a meter
reading, `average` or `max` for power, and so on. Each row also names the
`resource_name` to report as. Report points need the connection's
SolarNetwork credential; without one the configuration is invalid.

When the worker stores an event, it plans the reports the event's report
descriptors ask for as `openadr3_reports` rows. It supports two shapes:

- **Whole event**, with every field at its default (startInterval -1,
  numIntervals -1, frequency -1, repeat 1): one report covering every
  interval, after the last one ends.
- **Per interval** (startInterval 0, numIntervals 1, frequency 1 or -1,
  repeat -1): one report after each interval, covering it.

A descriptor it can't answer is planned as one `skipped` row saying why,
and the activity log lists it. That covers forecasts, payload types other
than `USAGE` and `DEMAND`, a payload without a report point, targets for
other resources, other units, other shapes and more than 1000 intervals.
Reports of an open-ended interval, and reports whose data was ready more
than 24 hours ago, are skipped too.

Each report is due `GRID_SERVICES_OPENADR3_REPORT_SETTLE_SECONDS` after the
intervals it covers end: 20 seconds by default, and 0 to 3600. The worker
then waits up to 15 minutes for SolarNetwork to have the data, and sends
what it has after that. A read from SolarNetwork that fails is retried, as
a failed post is, rather than sent without the data. A value SolarNetwork
doesn't have is sent as
`DATA_QUALITY` `MISSING` with no measurement, never as a made-up 0. Good
values carry `DATA_QUALITY` `OK`. A report for an aggregate descriptor is
sent as resource `AGGREGATED_REPORT`.

Each report is one `POST /reports`, and its `reportName` is the row's
`report_name`, `<event id>-d<descriptor>-r<sequence>`. Every report posted,
or tried, is a `report_deliveries` row with `report` set to that name.

A report's `status` is:

| Status | Meaning |
| --- | --- |
| `pending` | Waiting until `due_at` |
| `sent` | The VTN took it, or already had it (a 409, and the VTN lists this VEN's report of that name) |
| `failed` | The VTN refused it (400, 403 or 404, or a 409 for a report of that name it doesn't list as this VEN's), or it wasn't sent within 24 hours of its data being ready |
| `skipped` | The connection can't send it. Planned again when the event or the report points change |
| `cancelled` | Its event was withdrawn, moved to another program, stopped targeting the VEN, is no longer shown to the VEN or was changed into one the worker can't act on, or the connection now follows another program. Planned again if the event comes back |

Other failures are retried after a minute, doubling up to 15 minutes.
When the VTN fails transiently (no answer, 408, 425, 429 or 5xx), the
other reports due are not tried that round; they wait a minute.
Before each post the row is marked `outcome_unknown`. While that is set,
the worker looks for the report on the VTN with `GET /reports` before
posting it again, so a lost answer or a crash never sends it twice. It
looks after a 409 too, as every VEN of an event uses the same report
names. Only a listed report with the same `reportName`, this VEN's
`clientName` and the same `eventID` counts.

Reports are sent whatever the connection's participation and the event's
opt, because the VTN asked for the data. They also survive unregistering:
pending reports are sent once the connection registers again with the same
program.

## Assumptions

The OpenADR 3 User Guide isn't available, so where the specification
leaves room the worker takes the most conservative reading. The OpenAPI
contract for 3.0.1 wins over the 3.0.0 Definition where they disagree.

1. **A1 Token endpoint.** The VEN POSTs a form body with the client id and
   secret in it, as the OpenAPI contract has it, not the Definition's GET
   with headers.
2. **A2 Token errors.** 400, 401 and 403 from the token endpoint all mean
   the VTN refused the client's credentials. That is a registration error
   that isn't retried.
3. **A3 Expired and refused tokens.** A token without `expires_in` lives
   300 seconds. No API operation lists 401, but the Definition says an
   invalid or expired token is refused and some VTNs answer 403. So both
   401 and 403 get one retry with a fresh token, and then are errors.
4. **A4 The VEN object.** Registration needs one. It is found by exact
   `venName` and created if missing, and never deleted.
5. **A5 Targets.** An event without targets applies to every VEN that can
   see it. Otherwise every targets entry must match the VEN's identity, as
   under [Targets](#targets). The reference implementation matches any one
   entry; requiring all of them is the safer choice for a VEN that acts on
   events.
6. **A6 Interval timing.**
   - Intervals are identified by position.
   - Either every interval has its own `intervalPeriod` or none does.
     Mixing the two is refused.
   - Without their own, interval i starts at the event's start plus i times
     the event's duration, and lasts that duration.
   - With their own, an interval without a duration takes the event's,
     then PT0S.
   - Intervals must follow each other with no gap or overlap.
   - PT0S means open-ended, and only the last interval may be.
   - The program's `intervalPeriod` is never a default.
   - No duration, and no event, may be longer than 10 years.
7. **A7 randomizeStart.** The event's `randomizeStart` is the window its
   start may be delayed within, like 2.0b's `startafter`. PT0S or none
   means no randomization. An interval's own `randomizeStart`, other than
   PT0S, is refused.
8. **A8 Units.** Units and currency come from the event's payload
   descriptors, then the program's, skipping report payload descriptors.
   None are implied, and they are compared exactly: `KW`, `KWH`.
9. **A9 Payloads.** Refused, not guessed at, as in OpenADR 2.0b. See
   [Payloads](#payloads).
10. **A10 Changes.** The hash decides what changed, as under
    [Changes](#changes). `modificationDateTime` is recorded in
    `openadr3_events.vtn_modified_at` but never trusted.
11. **A11 Removal.** Only a 404, or a 403 with a fresh token, from
    `GET /events/{id}` ends an open event the VTN stopped listing.
12. **A12 Status.** OpenADR 3 events have none. The worker gives one as
    under [Status](#status).
13. **A13 History.** A new event that has already ended is not for acting
    on, and is skipped silently.
14. **A14 Reports.** Only the two descriptor shapes above are planned,
    since the specification describes each field in a line. Report
    intervals mirror the event's, with the same `id` and
    `intervalPeriod`. `readingType` defaults to `DIRECT_READ`.
    `clientName` is the VEN name.
15. **A15 Posting reports.** The VEN never uses PUT. Each report is a new
    POST. A 409 means the VTN already has it if the VTN lists it as this
    VEN's, and a report whose earlier outcome is unknown is looked for on
    the VTN before it is posted again.
16. **A16 Losing the registration.** A 404 for the VEN object cancels the
    registration, like a 2.0b `oadrCancelPartyRegistration`. A 404 for the
    program registers again, in case it was redeployed under the same name.
17. **A17 Absent and null** are treated alike everywhere, and unknown
    fields are ignored. An `objectType` other than the expected one makes
    the object invalid.

## Not supported

- Subscriptions and webhooks.
- OpenADR 3.1, including MQTT notifiers.
- Writing programs or events, which is the business logic's role.
- VEN resources (`/vens/{id}/resources`), beyond the `resource_name` each
  report point reports as.
- Payload types beyond the six above. `CURVE`, `OLS`, `CTA2045_*`,
  `ALERT_*`, `GHG`, capacity reservations and subscriptions, and
  `CHARGE_STATE_SETPOINT` are listed as not acted on.
- Report payload types beyond `USAGE` and `DEMAND`, such as `READING`,
  `BASELINE`, `OPERATING_STATE` and `STORAGE_*`; forecast reports; and
  descriptor shapes other than the two above.
- Resolving overlapping events. Each event's `priority` is stored in
  `openadr3_events`, and Ecosuite decides.
- Asking the VTN to filter events by target.
- Program fields: `bindingEvents` isn't enforced, and `timeZoneOffset`,
  `localPrice`, the program's `targets` and its `intervalPeriod` are
  ignored.
- HTTP Basic authentication at the token endpoint, refresh tokens, checking
  tokens as JWTs, and fixed tokens.
- Durations with years or months, timing finer than a second, an
  interval's own `randomizeStart`, and anything longer than 10 years.
- Setting the VEN object's targets or attributes, or deleting it.

## Limitations

- **A VTN that hides `/vens` from VEN clients**, answering 403, can't be
  registered with. There is no setting to do without the VEN object.
- **One HTTP client serves both hosts**, so `ca_cert_pem`,
  `verify_server_certificate` and the client certificate apply to a
  separate token host as well as to the VTN.
- **Every poll pages through the program's whole event history.** Beyond
  5000 events the listing is incomplete. Open events missing from it are
  still confirmed one by one, at most 20 per poll.
- **A VTN that ignores `skip`** repeats its first page. The worker notes
  this once per process, and the `test` command says so. Open events
  beyond the first page are confirmed one by one. A restarted worker that
  can't find the program in such a list retries rather than dropping the
  registration.
- **The test VTN applies the same AND rule for targets as the worker**, so
  the end-to-end suite never meets a VTN that filters by OR. Tests that
  need the worker's own filter turn the test VTN's off for their client.

## Testing

[`test-servers/openadr3`](../../../test-servers/openadr3/README.md) has a
VTN to try the worker against, and the end-to-end suite.
