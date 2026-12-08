#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/store.hpp"

namespace grid_services::openadr3 {

// One entry of a targets list: a value of `type` the VEN has, from any of
// `values`.
struct Target {
  std::string type;
  std::vector<std::string> values;

  bool operator==(const Target &) const = default;
};

// A connection's OpenADR 3 settings. The client certificate, if any, is the
// connection's client credential, used for mutual TLS with the VTN and the
// token host.
struct Openadr3Settings {
  // The VTN's versioned base URL.
  std::string vtnUrl;
  // Null uses the VTN's: vtnUrl without trailing slashes, + "/auth/token".
  std::optional<std::string> tokenUrl;
  // The OAuth client, which is not connection_state.client_id: that is the
  // VEN name.
  std::string oauthClientId;
  std::string clientSecretSealed;
  std::optional<std::string> scope;
  std::string venName;
  // The one program the connection follows.
  std::string programName;
  // The VEN's identity for event targets, beyond what it has anyway.
  std::vector<Target> targets;
  // Payload types the site acts on. Events with any other the worker
  // supports are refused.
  std::vector<std::string> acceptedPayloads{"SIMPLE"};
  std::optional<std::string> caCertPem;
  bool verifyServerCertificate = true;
};

// Reads a targets setting: an array of {"type": non-empty string, "values":
// [strings]}. Throws std::invalid_argument for anything else.
std::vector<Target> parseTargets(const nlohmann::json &targets);

// A row of openadr3_report_points: the telemetry point a report payload is
// read from.
struct ReportPointRow {
  std::string payloadType;
  std::string readingType = "DIRECT_READ";
  std::string resourceName;
  std::string pointId;

  bool operator==(const ReportPointRow &) const = default;
};

// What OpenADR 3 says about a program event beyond the shared columns: a row
// of openadr3_events.
struct Openadr3EventDetail {
  std::string programId;
  std::optional<std::string> eventName;
  std::optional<int> priority;
  // SHA-256 of the event and its context, 64 lowercase hex digits.
  std::string contentHash;
  // Null when open-ended. Includes the randomisation window.
  std::optional<Timestamp> endsAt;
  std::optional<Timestamp> vtnModifiedAt;
  nlohmann::json payloads = nlohmann::json::array();
  nlohmann::json reportDescriptors = nlohmann::json::array();
  // The event as the VTN sent it.
  nlohmann::json event = nlohmann::json::object();

  bool operator==(const Openadr3EventDetail &) const = default;
};

// One stored program event of the connection, as change detection needs it.
struct EventIndexEntry {
  EventRowId eventId = 0;
  ProgramStatus status = ProgramStatus::Pending;
  // Null when the event has no openadr3_events row.
  std::optional<std::string> hash;
  std::optional<Timestamp> endsAt;
  // Whether the VTN's latest version was refused.
  bool refused = false;

  bool operator==(const EventIndexEntry &) const = default;
};

enum class ReportStatus { Pending, Sent, Failed, Skipped, Cancelled };

std::string toString(ReportStatus status);
// Throws std::invalid_argument for anything else.
ReportStatus parseReportStatus(const std::string &value);

// One event interval a report covers.
struct ReportInterval {
  // The interval's position in the event, and the VTN's id for it.
  int index = 0;
  int id = 0;
  Timestamp start{};
  // Zero when open-ended.
  int durationSeconds = 0;

  bool operator==(const ReportInterval &) const = default;
};

using ReportRowId = std::int64_t;

// A report an event's report descriptor asks for, as planned.
struct PlannedReport {
  EventRowId eventId = 0;
  std::string programId;
  std::string programEventId;
  int descriptorIndex = 0;
  int sequence = 0;
  // programEventId + "-d" + descriptorIndex + "-r" + sequence.
  std::string reportName;
  std::string payloadType;
  std::string readingType;
  std::optional<std::string> units;
  std::optional<std::string> resourceName;
  bool aggregate = false;
  std::vector<ReportInterval> intervals;
  // The end of the last covered interval and the settling time.
  std::optional<Timestamp> readyAt;
  // readyAt when planned pending.
  std::optional<Timestamp> dueAt;
  // Pending, or Skipped with why.
  ReportStatus status = ReportStatus::Pending;
  std::optional<std::string> message;

  bool operator==(const PlannedReport &) const = default;
};

// A row of openadr3_reports.
struct ReportRow : PlannedReport {
  ReportRowId id = 0;
  int attempts = 0;
  bool outcomeUnknown = false;
  std::optional<std::string> vtnReportId;

  bool operator==(const ReportRow &) const = default;
};

// What becomes of a report row after an attempt, or a decision not to make
// one.
struct ReportUpdate {
  ReportStatus status = ReportStatus::Pending;
  int attempts = 0;
  bool outcomeUnknown = false;
  std::optional<Timestamp> dueAt;
  std::optional<std::string> vtnReportId;
  std::optional<std::string> message;
};

// Database access for the OpenADR 3 tables, on the runner's own session. A
// runner store that serves OpenADR 3 connections implements it beside
// RunnerStore.
class Openadr3Store {
public:
  virtual ~Openadr3Store() = default;

  // Throws std::runtime_error when the connection has no settings, and
  // std::invalid_argument when its targets cannot be read.
  virtual Openadr3Settings loadOpenadr3Settings() = 0;
  virtual std::vector<ReportPointRow> loadReportPoints() = 0;
  // Every program event of the connection, keyed by program event id.
  virtual std::map<std::string, EventIndexEntry> loadEventIndex() = 0;
  // Inserts or replaces the detail of one of the connection's events, and
  // clears its refusal.
  virtual void recordEventDetail(EventRowId eventId,
                                 const Openadr3EventDetail &detail) = 0;
  // Records that the VTN's version with `hash` was refused. Does nothing for
  // an event without detail.
  virtual void recordEventRefusal(EventRowId eventId, const std::string &hash,
                                  const std::string &reason) = 0;
  // Replaces the event's pending, skipped and cancelled reports with `plan`,
  // keeping those sent or failed. A report kept by its descriptor and
  // sequence keeps its attempts, outcome_unknown and vtn_report_id.
  virtual void planReports(EventRowId eventId,
                           const std::vector<PlannedReport> &plan) = 0;
  // Pending reports due by `now`, the earliest due first, at most `limit`.
  virtual std::vector<ReportRow> dueReports(Timestamp now, int limit) = 0;
  // When the earliest pending report is due. Null when none is pending.
  virtual std::optional<Timestamp> nextReportDue() = 0;
  virtual void updateReport(ReportRowId id, const ReportUpdate &update) = 0;
  // Cancels the event's pending reports. Returns how many there were.
  virtual int cancelPendingReports(EventRowId eventId,
                                   const std::string &message) = 0;
};

// The OpenADR 3 side of a runner store. Throws AdapterError::permanent when
// the store has none.
Openadr3Store &openadr3Store(RunnerStore &store);

} // namespace grid_services::openadr3
