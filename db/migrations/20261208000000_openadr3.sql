-- migrate:up
-- OpenADR 3.0.1: a polling VEN, JSON over HTTPS with OAuth2 client
-- credentials.
--
-- The worker is a VEN for each openadr3 connection. It fetches a token with
-- the connection's OAuth client, follows one program by name, finds or
-- creates its VEN object on the VTN, and polls the program's events. It
-- sends the reports the events ask for from the connection's telemetry
-- points.
--
--   API     writes openadr3_connections and openadr3_report_points
--   worker  writes openadr3_events and openadr3_reports, and a
--           report_deliveries row for every report it sends
--
-- connection_state.client_id is the VEN name and registration_id the VTN's
-- id for the VEN object. See src/protocols/openadr3/README.md.

ALTER TABLE connections
    DROP CONSTRAINT connections_protocol_check,
    ADD CONSTRAINT connections_protocol_check
        CHECK (protocol IN ('openadr2b', 'csipaus', 'openadr3'));

-- ---------------------------------------------------------------------------
-- Settings (written by the API)

CREATE TABLE openadr3_connections (
    connection_id             bigint      PRIMARY KEY REFERENCES connections (id) ON DELETE CASCADE,
    vtn_url                   text        NOT NULL CHECK (vtn_url ~ '^https?://[^/]+'),
    token_url                 text        CHECK (token_url ~ '^https?://[^/]+'),
    oauth_client_id           text        NOT NULL CHECK (length(oauth_client_id) BETWEEN 1 AND 4096),
    client_secret_sealed      text        NOT NULL CHECK (client_secret_sealed <> ''),
    -- The space-separated scopes each token is asked for with. Null asks
    -- for none, which leaves them to the VTN.
    scope                     text        CHECK (length(scope) BETWEEN 1 AND 4096),
    ven_name                  text        NOT NULL CHECK (length(ven_name) BETWEEN 1 AND 128),
    program_name              text        NOT NULL CHECK (length(program_name) BETWEEN 1 AND 128),
    targets                   jsonb       NOT NULL DEFAULT '[]' CHECK (jsonb_typeof(targets) = 'array'),
    accepted_payloads         text[]      NOT NULL DEFAULT ARRAY['SIMPLE']
        CONSTRAINT openadr3_connections_accepted_payloads_check CHECK (accepted_payloads <@ ARRAY[
            'SIMPLE', 'PRICE', 'EXPORT_PRICE', 'IMPORT_CAPACITY_LIMIT',
            'EXPORT_CAPACITY_LIMIT', 'DISPATCH_SETPOINT']),
    ca_cert_pem               text,
    verify_server_certificate boolean     NOT NULL DEFAULT true
);

COMMENT ON TABLE openadr3_connections IS
    'OpenADR 3 settings, one row per openadr3 connection, inserted with it. Written by the API.';
COMMENT ON COLUMN openadr3_connections.vtn_url IS
    'The VTN''s versioned base URL, such as https://vtn.example/openadr3/3.0.1. Request paths are appended to it.';
COMMENT ON COLUMN openadr3_connections.token_url IS
    'The OAuth token endpoint. Null uses <vtn_url>/auth/token. The TLS settings and the client certificate apply to it too.';
COMMENT ON COLUMN openadr3_connections.oauth_client_id IS
    'The OAuth client id the VTN issued. Not to be confused with connection_state.client_id, which for openadr3 is the VEN name.';
COMMENT ON COLUMN openadr3_connections.client_secret_sealed IS
    'The OAuth client secret, sealed with the worker''s public key (libsodium crypto_box_seal), base64 encoded. Only the worker can open it.';
COMMENT ON COLUMN openadr3_connections.ven_name IS
    'The VEN''s venName on the VTN. The worker finds its VEN object by this name, creating it if missing.';
COMMENT ON COLUMN openadr3_connections.program_name IS
    'The programName of the one program the connection follows.';
COMMENT ON COLUMN openadr3_connections.targets IS
    '[{"type": "GROUP", "values": ["..."]}]: the VEN''s identity for matching event targets, beyond its VEN_NAME, PROGRAM_NAME, report-point RESOURCE_NAMEs and the VEN object''s own targets.';
COMMENT ON COLUMN openadr3_connections.accepted_payloads IS
    'The payload types the site acts on. An event carrying any other of the six the worker supports is refused and not stored.';
COMMENT ON COLUMN openadr3_connections.ca_cert_pem IS
    'Trusted for the VTN''s and the token host''s certificates in place of the system CAs. Null uses the system CAs.';

CREATE TRIGGER openadr3_connections_touch_connection
    AFTER INSERT OR UPDATE OR DELETE ON openadr3_connections
    FOR EACH ROW EXECUTE FUNCTION protocol_settings_touch_connection();

-- A registration is a VEN object of one program on the VTN at vtn_url, so a
-- registered connection has to be unregistered before it moves to another.
CREATE FUNCTION openadr3_connections_keep_program() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF (rtrim(NEW.vtn_url, '/') IS DISTINCT FROM rtrim(OLD.vtn_url, '/')
        OR NEW.ven_name IS DISTINCT FROM OLD.ven_name
        OR NEW.program_name IS DISTINCT FROM OLD.program_name)
       AND EXISTS (SELECT 1 FROM connection_state s
                   WHERE s.connection_id = OLD.connection_id
                     AND s.registration = 'registered') THEN
        RAISE EXCEPTION 'connection % is registered with the VTN at %; unregister it before changing vtn_url, ven_name or program_name',
            OLD.connection_id, OLD.vtn_url
            USING ERRCODE = 'object_not_in_prerequisite_state';
    END IF;
    RETURN NEW;
END;
$$;

CREATE TRIGGER openadr3_connections_keep_program
    BEFORE UPDATE OF vtn_url, ven_name, program_name ON openadr3_connections
    FOR EACH ROW EXECUTE FUNCTION openadr3_connections_keep_program();

-- ---------------------------------------------------------------------------
-- Report points (written by the API)
--
-- Which telemetry point each kind of report the VTN asks for is read from:
--
--   payload_type  point kind   sent as
--   USAGE         energy_real  KWH, from a point in Wh
--   DEMAND        power_real   KW, from a point in W
--
-- The point's reduce decides whether DEMAND is a mean, a peak and so on.

CREATE TABLE openadr3_report_points (
    connection_id bigint NOT NULL REFERENCES openadr3_connections (connection_id) ON DELETE CASCADE,
    payload_type  text   NOT NULL CHECK (payload_type IN ('USAGE', 'DEMAND')),
    reading_type  text   NOT NULL DEFAULT 'DIRECT_READ' CHECK (length(reading_type) BETWEEN 1 AND 128),
    resource_name text   NOT NULL CHECK (length(resource_name) BETWEEN 1 AND 128
                                         AND resource_name <> 'AGGREGATED_REPORT'),
    point_id      text   NOT NULL,
    PRIMARY KEY (connection_id, payload_type, reading_type),
    FOREIGN KEY (connection_id, point_id)
        REFERENCES telemetry_points (connection_id, point_id) ON UPDATE CASCADE ON DELETE CASCADE
);

COMMENT ON TABLE openadr3_report_points IS
    'The telemetry point each OpenADR 3 report payload is read from. USAGE needs an energy_real point (Wh) and is sent in KWH; DEMAND needs a power_real point (W) and is sent in KW; the point''s reduce decides MEAN, PEAK and so on. Written by the API.';
COMMENT ON COLUMN openadr3_report_points.reading_type IS
    'The readingType of the report descriptors the point answers. Descriptors without one are DIRECT_READ.';
COMMENT ON COLUMN openadr3_report_points.resource_name IS
    'Sent as the report''s resourceName, unless the VTN asks for an aggregated report. Also a RESOURCE_NAME in the VEN''s identity for matching targets.';

CREATE INDEX openadr3_report_points_point ON openadr3_report_points (connection_id, point_id);

CREATE TRIGGER openadr3_report_points_touch_connection
    AFTER INSERT OR UPDATE OR DELETE ON openadr3_report_points
    FOR EACH ROW EXECUTE FUNCTION protocol_settings_touch_connection();

-- ---------------------------------------------------------------------------
-- Events (written by the worker)
--
-- One row per openadr3 program event: what OpenADR 3 says about the event
-- that the shared columns of events do not, and what the worker needs to
-- tell whether the VTN has changed it.

CREATE TABLE openadr3_events (
    event_id           bigint      PRIMARY KEY REFERENCES events (id) ON DELETE CASCADE,
    -- The VTN's id for the event's program. The event's own id is
    -- events.program_event_id.
    program_id         text        NOT NULL,
    event_name         text,
    -- The VTN's relative priority: a lower number is a higher priority.
    -- Recorded, not resolved; null when the VTN gave none.
    priority           integer     CHECK (priority >= 0),
    content_hash       text        NOT NULL CHECK (content_hash ~ '^[0-9a-f]{64}$'),
    ends_at            timestamptz,
    refused            text,
    vtn_modified_at    timestamptz,
    payloads           jsonb       NOT NULL DEFAULT '[]' CHECK (jsonb_typeof(payloads) = 'array'),
    report_descriptors jsonb       NOT NULL DEFAULT '[]' CHECK (jsonb_typeof(report_descriptors) = 'array'),
    event              jsonb       NOT NULL CHECK (jsonb_typeof(event) = 'object'),
    updated_at         timestamptz NOT NULL DEFAULT now()
);

COMMENT ON TABLE openadr3_events IS
    'What OpenADR 3 says about each openadr3 program event beyond the shared columns of events. Written by the worker.';
COMMENT ON COLUMN openadr3_events.content_hash IS
    'SHA-256 of the VTN''s latest version of the event and of what its normalisation depends on (see the README). Equal hashes mean there is nothing to re-evaluate.';
COMMENT ON COLUMN openadr3_events.ends_at IS
    'When the event ends, including its randomisation window. Null when it is open-ended.';
COMMENT ON COLUMN openadr3_events.refused IS
    'Why the VTN''s latest version, the one content_hash describes, was refused. Null when the stored version is that version.';
COMMENT ON COLUMN openadr3_events.vtn_modified_at IS
    'The event''s modificationDateTime, when it is valid RFC 3339. Informational only: changes are found by content_hash.';
COMMENT ON COLUMN openadr3_events.payloads IS
    '[{"type", "units"?, "currency"?, "signal"?: name, "ignored"?: reason}], one entry per payload type in the event. Types the worker does not act on are listed with why.';
COMMENT ON COLUMN openadr3_events.report_descriptors IS
    'The event''s reportDescriptors as the VTN sent them.';
COMMENT ON COLUMN openadr3_events.event IS
    'The event as the VTN last sent it that was stored, so payload types the worker does not act on can still be read.';

CREATE TRIGGER openadr3_events_updated_at
    BEFORE UPDATE ON openadr3_events
    FOR EACH ROW EXECUTE FUNCTION touch_updated_at();

-- ---------------------------------------------------------------------------
-- Reports (written by the worker)
--
-- One row per report the worker plans to send for an event's report
-- descriptor: one after the event, or one after each interval. Each attempt
-- to send it is a report_deliveries row whose report is the row's
-- report_name.

CREATE TABLE openadr3_reports (
    id               bigserial   PRIMARY KEY,
    connection_id    bigint      NOT NULL REFERENCES connections (id) ON DELETE CASCADE,
    event_id         bigint      NOT NULL REFERENCES events (id) ON DELETE CASCADE,
    -- The VTN's ids for the program and the event, sent with the report.
    program_id       text        NOT NULL,
    program_event_id text        NOT NULL,
    -- Which of the event's report descriptors asks for it, and which of
    -- that descriptor's reports it is.
    descriptor_index integer     NOT NULL CHECK (descriptor_index >= 0),
    sequence         integer     NOT NULL CHECK (sequence >= 0),
    report_name      text        NOT NULL CHECK (report_name <> ''),
    payload_type     text        NOT NULL,
    reading_type     text        NOT NULL,
    units            text,
    resource_name    text,
    -- Sent as one AGGREGATED_REPORT resource rather than as resource_name.
    aggregate        boolean     NOT NULL DEFAULT false,
    intervals        jsonb       NOT NULL DEFAULT '[]' CHECK (jsonb_typeof(intervals) = 'array'),
    -- When the data it carries should be in: the end of its last interval
    -- and a settling time.
    ready_at         timestamptz,
    -- When the worker next tries to send it.
    due_at           timestamptz,
    status           text        NOT NULL CHECK (status IN ('pending', 'sent', 'failed', 'skipped', 'cancelled')),
    attempts         integer     NOT NULL DEFAULT 0,
    outcome_unknown  boolean     NOT NULL DEFAULT false,
    -- The VTN's id for the report, once sent.
    vtn_report_id    text,
    -- Why it is in its status.
    message          text,
    created_at       timestamptz NOT NULL DEFAULT now(),
    updated_at       timestamptz NOT NULL DEFAULT now(),
    UNIQUE (connection_id, program_event_id, descriptor_index, sequence),
    UNIQUE (connection_id, report_name),
    CONSTRAINT openadr3_reports_pending_due_check CHECK (status <> 'pending' OR due_at IS NOT NULL)
);

COMMENT ON TABLE openadr3_reports IS
    'The reports OpenADR 3 events ask for, planned, sent or not. Written by the worker.';
COMMENT ON COLUMN openadr3_reports.intervals IS
    '[{"index", "id", "start", "duration_seconds"}]: the event intervals the report covers, by position, VTN id, start and length.';
COMMENT ON COLUMN openadr3_reports.report_name IS
    'Sent as the report''s reportName, and the report_deliveries.report of each attempt.';
COMMENT ON COLUMN openadr3_reports.outcome_unknown IS
    'True while a POST of this report may have reached the VTN without the worker learning the result; the VTN is checked before it is posted again.';
COMMENT ON COLUMN openadr3_reports.status IS
    'pending until sent; skipped when the worker cannot send it, with why. cancelled rows are replaced if their event comes back; sent and failed rows are final.';

CREATE INDEX openadr3_reports_due ON openadr3_reports (connection_id, due_at) WHERE status = 'pending';
CREATE INDEX openadr3_reports_event ON openadr3_reports (event_id);

CREATE TRIGGER openadr3_reports_updated_at
    BEFORE UPDATE ON openadr3_reports
    FOR EACH ROW EXECUTE FUNCTION touch_updated_at();

CREATE TRIGGER openadr3_reports_notify
    AFTER INSERT OR UPDATE OF status ON openadr3_reports
    FOR EACH ROW EXECUTE FUNCTION reports_notify();

-- ---------------------------------------------------------------------------
-- Deliveries say which report they were

COMMENT ON COLUMN report_deliveries.report IS
    'What was reported, for a protocol whose program does not ask for reports. CSIP-AUS: site_readings, der_readings, der_capability, der_settings or der_status. OpenADR 3: the openadr3_reports.report_name. Null for OpenADR 2.0b, whose request says.';

-- migrate:down

COMMENT ON COLUMN report_deliveries.report IS
    'What was reported, for a protocol whose program does not ask for reports. CSIP-AUS: site_readings, der_readings, der_capability, der_settings or der_status. Null for OpenADR 2.0b, whose request says.';

DROP TABLE openadr3_reports;
DROP TABLE openadr3_events;
DROP TABLE openadr3_report_points;
DROP TABLE openadr3_connections;
DROP FUNCTION openadr3_connections_keep_program();

-- Fails while openadr3 connections remain.
ALTER TABLE connections
    DROP CONSTRAINT connections_protocol_check,
    ADD CONSTRAINT connections_protocol_check
        CHECK (protocol IN ('openadr2b', 'csipaus'));
