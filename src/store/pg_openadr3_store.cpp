// PgRunnerStore's OpenADR 3 tables: openadr3_connections,
// openadr3_report_points, openadr3_events and openadr3_reports.

#include "store/pg_store.hpp"

#include <ctime>
#include <iomanip>
#include <sstream>
#include <stdexcept>

#include <nlohmann/json.hpp>
#include <pqxx/pqxx>

#include "core/telemetry.hpp"
#include "store/pg_helpers.hpp"

namespace grid_services {

using namespace openadr3;
using pg::fromEpoch;
using pg::nullable;
using pg::toEpoch;

namespace {

// An interval's start as isoTime writes it: "2026-12-08T10:00:00.000Z".
Timestamp parseIsoTime(const std::string &text) {
  std::tm parts{};
  std::istringstream in(text);
  in >> std::get_time(&parts, "%Y-%m-%dT%H:%M:%S");
  if (in.fail()) {
    throw std::runtime_error("unreadable report interval start " + text);
  }
  return Timestamp(std::chrono::seconds(timegm(&parts)));
}

template <typename T> nlohmann::json orNull(const std::optional<T> &value) {
  return value ? nlohmann::json(*value) : nlohmann::json(nullptr);
}

nlohmann::json intervalsToJson(const std::vector<ReportInterval> &intervals) {
  auto json = nlohmann::json::array();
  for (const auto &interval : intervals) {
    json.push_back({{"index", interval.index},
                    {"id", interval.id},
                    {"start", isoTime(interval.start)},
                    {"duration_seconds", interval.durationSeconds}});
  }
  return json;
}

std::vector<ReportInterval> intervalsFromJson(const nlohmann::json &json) {
  std::vector<ReportInterval> intervals;
  for (const auto &interval : json) {
    intervals.push_back({interval.at("index").get<int>(),
                         interval.at("id").get<int>(),
                         parseIsoTime(interval.at("start").get<std::string>()),
                         interval.at("duration_seconds").get<int>()});
  }
  return intervals;
}

const char *reportColumns = R"(
    r.id, r.event_id, r.program_id, r.program_event_id, r.descriptor_index,
    r.sequence, r.report_name, r.payload_type, r.reading_type, r.units,
    r.resource_name, r.aggregate, r.intervals::text AS intervals,
    extract(epoch FROM r.ready_at)::bigint AS ready_epoch,
    extract(epoch FROM r.due_at)::bigint AS due_epoch, r.status, r.message,
    r.attempts, r.outcome_unknown, r.vtn_report_id
)";

ReportRow readReport(const pqxx::row &row) {
  ReportRow report;
  report.id = row["id"].as<ReportRowId>();
  report.eventId = row["event_id"].as<EventRowId>();
  report.programId = row["program_id"].as<std::string>();
  report.programEventId = row["program_event_id"].as<std::string>();
  report.descriptorIndex = row["descriptor_index"].as<int>();
  report.sequence = row["sequence"].as<int>();
  report.reportName = row["report_name"].as<std::string>();
  report.payloadType = row["payload_type"].as<std::string>();
  report.readingType = row["reading_type"].as<std::string>();
  report.units = nullable<std::string>(row["units"]);
  report.resourceName = nullable<std::string>(row["resource_name"]);
  report.aggregate = row["aggregate"].as<bool>();
  report.intervals = intervalsFromJson(
      nlohmann::json::parse(row["intervals"].as<std::string>()));
  if (const auto ready = nullable<long long>(row["ready_epoch"])) {
    report.readyAt = fromEpoch(*ready);
  }
  if (const auto due = nullable<long long>(row["due_epoch"])) {
    report.dueAt = fromEpoch(*due);
  }
  report.status = parseReportStatus(row["status"].as<std::string>());
  report.message = nullable<std::string>(row["message"]);
  report.attempts = row["attempts"].as<int>();
  report.outcomeUnknown = row["outcome_unknown"].as<bool>();
  report.vtnReportId = nullable<std::string>(row["vtn_report_id"]);
  return report;
}

} // namespace

Openadr3Settings PgRunnerStore::loadOpenadr3Settings() {
  pqxx::work tx(*connection_);
  const auto result = tx.exec_params(
      "SELECT vtn_url, token_url, oauth_client_id, client_secret_sealed, "
      "scope, ven_name, program_name, targets::text AS targets, "
      "to_json(accepted_payloads)::text AS accepted_payloads, ca_cert_pem, "
      "verify_server_certificate "
      "FROM openadr3_connections WHERE connection_id = $1",
      id_);
  tx.commit();
  if (result.empty()) {
    throw std::runtime_error("no OpenADR 3 settings for connection " +
                             std::to_string(id_));
  }
  const auto &row = result[0];
  Openadr3Settings settings;
  settings.vtnUrl = row["vtn_url"].as<std::string>();
  settings.tokenUrl = nullable<std::string>(row["token_url"]);
  settings.oauthClientId = row["oauth_client_id"].as<std::string>();
  settings.clientSecretSealed = row["client_secret_sealed"].as<std::string>();
  settings.scope = nullable<std::string>(row["scope"]);
  settings.venName = row["ven_name"].as<std::string>();
  settings.programName = row["program_name"].as<std::string>();
  settings.targets =
      parseTargets(nlohmann::json::parse(row["targets"].as<std::string>()));
  settings.acceptedPayloads =
      nlohmann::json::parse(row["accepted_payloads"].as<std::string>())
          .get<std::vector<std::string>>();
  settings.caCertPem = nullable<std::string>(row["ca_cert_pem"]);
  settings.verifyServerCertificate =
      row["verify_server_certificate"].as<bool>();
  return settings;
}

std::vector<ReportPointRow> PgRunnerStore::loadReportPoints() {
  pqxx::work tx(*connection_);
  const auto result = tx.exec_params(
      "SELECT payload_type, reading_type, resource_name, point_id "
      "FROM openadr3_report_points "
      "WHERE connection_id = $1 ORDER BY payload_type, reading_type",
      id_);
  tx.commit();
  std::vector<ReportPointRow> rows;
  for (const auto &row : result) {
    rows.push_back({row["payload_type"].as<std::string>(),
                    row["reading_type"].as<std::string>(),
                    row["resource_name"].as<std::string>(),
                    row["point_id"].as<std::string>()});
  }
  return rows;
}

std::map<std::string, EventIndexEntry> PgRunnerStore::loadEventIndex() {
  pqxx::work tx(*connection_);
  const auto result = tx.exec_params(
      R"(SELECT e.program_event_id, e.id, e.program_status, d.content_hash,
                extract(epoch FROM d.ends_at)::bigint AS ends_epoch,
                d.refused IS NOT NULL AS refused
         FROM events e LEFT JOIN openadr3_events d ON d.event_id = e.id
         WHERE e.connection_id = $1 AND e.source = 'program')",
      id_);
  tx.commit();
  std::map<std::string, EventIndexEntry> index;
  for (const auto &row : result) {
    EventIndexEntry entry;
    entry.eventId = row["id"].as<EventRowId>();
    entry.status = parseProgramStatus(row["program_status"].as<std::string>());
    entry.hash = nullable<std::string>(row["content_hash"]);
    if (const auto ends = nullable<long long>(row["ends_epoch"])) {
      entry.endsAt = fromEpoch(*ends);
    }
    entry.refused = row["refused"].as<bool>();
    index.emplace(row["program_event_id"].as<std::string>(), entry);
  }
  return index;
}

void PgRunnerStore::recordEventDetail(EventRowId eventId,
                                      const Openadr3EventDetail &detail) {
  pqxx::work tx(*connection_);
  // Only the connection's own events.
  tx.exec_params(
      R"(INSERT INTO openadr3_events (
           event_id, program_id, event_name, priority, content_hash, ends_at,
           refused, vtn_modified_at, payloads, report_descriptors, event)
         SELECT e.id, $3, $4, $5, $6, to_timestamp($7), NULL,
                to_timestamp($8), $9::jsonb, $10::jsonb, $11::jsonb
         FROM events e WHERE e.id = $1 AND e.connection_id = $2
         ON CONFLICT (event_id) DO UPDATE SET
           program_id = EXCLUDED.program_id,
           event_name = EXCLUDED.event_name,
           priority = EXCLUDED.priority,
           content_hash = EXCLUDED.content_hash,
           ends_at = EXCLUDED.ends_at,
           refused = NULL,
           vtn_modified_at = EXCLUDED.vtn_modified_at,
           payloads = EXCLUDED.payloads,
           report_descriptors = EXCLUDED.report_descriptors,
           event = EXCLUDED.event)",
      eventId, id_, detail.programId, detail.eventName, detail.priority,
      detail.contentHash, toEpoch(detail.endsAt), toEpoch(detail.vtnModifiedAt),
      detail.payloads.dump(), detail.reportDescriptors.dump(),
      detail.event.dump());
  tx.commit();
}

void PgRunnerStore::recordEventRefusal(EventRowId eventId,
                                       const std::string &hash,
                                       const std::string &reason) {
  pqxx::work tx(*connection_);
  tx.exec_params("UPDATE openadr3_events d SET content_hash = $3, "
                 "refused = $4 FROM events e "
                 "WHERE d.event_id = $1 AND e.id = d.event_id "
                 "AND e.connection_id = $2",
                 eventId, id_, hash, reason);
  tx.commit();
}

void PgRunnerStore::planReports(EventRowId eventId,
                                const std::vector<PlannedReport> &plan) {
  auto rows = nlohmann::json::array();
  for (const auto &report : plan) {
    rows.push_back({{"program_id", report.programId},
                    {"program_event_id", report.programEventId},
                    {"descriptor_index", report.descriptorIndex},
                    {"sequence", report.sequence},
                    {"report_name", report.reportName},
                    {"payload_type", report.payloadType},
                    {"reading_type", report.readingType},
                    {"units", orNull(report.units)},
                    {"resource_name", orNull(report.resourceName)},
                    {"aggregate", report.aggregate},
                    {"intervals", intervalsToJson(report.intervals)},
                    {"ready_at", orNull(toEpoch(report.readyAt))},
                    {"due_at", orNull(toEpoch(report.dueAt))},
                    {"status", toString(report.status)},
                    {"message", orNull(report.message)}});
  }
  pqxx::work tx(*connection_);
  // Rows of the old plan that the new one does not have, unless they are
  // final.
  tx.exec_params(
      R"(DELETE FROM openadr3_reports
         WHERE connection_id = $1 AND event_id = $2
           AND status IN ('pending', 'skipped', 'cancelled')
           AND (descriptor_index, sequence) NOT IN (
               SELECT p.descriptor_index, p.sequence
               FROM jsonb_to_recordset($3::jsonb)
                    AS p(descriptor_index integer, sequence integer)))",
      id_, eventId, rows.dump());
  // Only the connection's own events. A row kept by its key keeps its
  // attempts, outcome_unknown and vtn_report_id; a final one is left alone.
  tx.exec_params(
      R"(INSERT INTO openadr3_reports (
           connection_id, event_id, program_id, program_event_id,
           descriptor_index, sequence, report_name, payload_type,
           reading_type, units, resource_name, aggregate, intervals,
           ready_at, due_at, status, message)
         SELECT $1, $2, p.program_id, p.program_event_id, p.descriptor_index,
                p.sequence, p.report_name, p.payload_type, p.reading_type,
                p.units, p.resource_name, p.aggregate, p.intervals,
                to_timestamp(p.ready_at), to_timestamp(p.due_at), p.status,
                p.message
         FROM jsonb_to_recordset($3::jsonb) AS p(
                program_id text, program_event_id text,
                descriptor_index integer, sequence integer, report_name text,
                payload_type text, reading_type text, units text,
                resource_name text, aggregate boolean, intervals jsonb,
                ready_at bigint, due_at bigint, status text, message text)
         WHERE EXISTS (SELECT 1 FROM events e
                       WHERE e.id = $2 AND e.connection_id = $1)
         ON CONFLICT (connection_id, program_event_id, descriptor_index,
                      sequence) DO UPDATE SET
           event_id = EXCLUDED.event_id,
           program_id = EXCLUDED.program_id,
           report_name = EXCLUDED.report_name,
           payload_type = EXCLUDED.payload_type,
           reading_type = EXCLUDED.reading_type,
           units = EXCLUDED.units,
           resource_name = EXCLUDED.resource_name,
           aggregate = EXCLUDED.aggregate,
           intervals = EXCLUDED.intervals,
           ready_at = EXCLUDED.ready_at,
           due_at = EXCLUDED.due_at,
           status = EXCLUDED.status,
           message = EXCLUDED.message
         WHERE openadr3_reports.status IN ('pending', 'skipped', 'cancelled'))",
      id_, eventId, rows.dump());
  tx.commit();
}

std::vector<ReportRow> PgRunnerStore::dueReports(Timestamp now, int limit) {
  pqxx::work tx(*connection_);
  const auto result = tx.exec_params(
      std::string("SELECT ") + reportColumns +
          " FROM openadr3_reports r WHERE r.connection_id = $1 "
          "AND r.status = 'pending' AND r.due_at <= to_timestamp($2) "
          "ORDER BY r.due_at, r.id LIMIT $3",
      id_, toEpoch(now), limit);
  tx.commit();
  std::vector<ReportRow> due;
  for (const auto &row : result) {
    due.push_back(readReport(row));
  }
  return due;
}

std::optional<Timestamp> PgRunnerStore::nextReportDue() {
  pqxx::work tx(*connection_);
  const auto result = tx.exec_params(
      "SELECT extract(epoch FROM min(due_at))::bigint FROM openadr3_reports "
      "WHERE connection_id = $1 AND status = 'pending'",
      id_);
  tx.commit();
  if (const auto due = nullable<long long>(result[0][0])) {
    return fromEpoch(*due);
  }
  return std::nullopt;
}

void PgRunnerStore::updateReport(ReportRowId id, const ReportUpdate &update) {
  pqxx::work tx(*connection_);
  tx.exec_params(
      "UPDATE openadr3_reports SET status = $3, attempts = $4, "
      "outcome_unknown = $5, due_at = to_timestamp($6), vtn_report_id = $7, "
      "message = $8 WHERE id = $1 AND connection_id = $2",
      id, id_, toString(update.status), update.attempts, update.outcomeUnknown,
      toEpoch(update.dueAt), update.vtnReportId, update.message);
  tx.commit();
}

int PgRunnerStore::cancelPendingReports(EventRowId eventId,
                                        const std::string &message) {
  pqxx::work tx(*connection_);
  const auto result = tx.exec_params(
      "UPDATE openadr3_reports SET status = 'cancelled', message = $3 "
      "WHERE connection_id = $1 AND event_id = $2 AND status = 'pending'",
      id_, eventId, message);
  tx.commit();
  return static_cast<int>(result.affected_rows());
}

} // namespace grid_services
