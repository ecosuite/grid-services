#pragma once

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "core/adapter.hpp"
#include "protocols/openadr3/model.hpp"
#include "protocols/openadr3/reports.hpp"
#include "protocols/openadr3/store.hpp"
#include "protocols/openadr3/vtn_client.hpp"

namespace grid_services::openadr3 {

struct Openadr3Options;

// Sends the connection's reports as they fall due: each pending
// openadr3_reports row once SolarNetwork has its datums, as one
// POST /reports, recorded as a report delivery.
//
// A row is marked pending, with one more attempt, outcome_unknown and a
// later due time, before it is posted. So a post whose answer is lost, to a
// failure or a crash, is retried only after the VTN's reports show it does
// not have it, and every row taken leaves sendDue no longer due, whatever
// happens to it. A SolarNetwork read that fails is retried like a post that
// fails. Once the VTN or SolarNetwork fails transiently, the rest of the
// batch is put off untried, so that a VTN that does not answer holds the
// connection up for one report, not a batch. A report is sent whatever the
// participation and the event's opt: the VTN asked for the data.
class Reporter {
public:
  // How many rows one call sends at most.
  static constexpr int batch = 20;

  // The references are the adapter's, and outlive the reporter.
  Reporter(VtnClient &client, Openadr3Store &store, const ReportSetup &setup,
           const std::function<Timestamp()> &wallClock,
           const Openadr3Options &options);

  // Sends the reports due now for `program`, as VEN `venName`. A report
  // that is to be tried again adds why to `failures`. Throws only when
  // stopped or when the store fails.
  void sendDue(const Program &program, const std::string &venName,
               ProgramEventSink &sink, std::vector<std::string> &failures);

  // The wait before the next try after `attempts` attempts: reportRetry,
  // doubling with each attempt, at most reportRetryMax.
  std::chrono::seconds retryDelay(int attempts) const;

private:
  // Sends one due row, or decides not to. Sets `posting` once the row is
  // marked as possibly on the VTN. Throws for a failure that is retried.
  void send(const ReportRow &row, const Program &program,
            const std::string &venName, Timestamp now, bool &posting,
            ProgramEventSink &sink);
  // This VEN's report of the row's name and event, if the VTN lists one.
  std::optional<nlohmann::json> findOnVtn(const ReportRow &row,
                                          const std::string &venName);
  void update(const ReportRow &row, ReportStatus status, int attempts,
              bool outcomeUnknown, std::optional<Timestamp> dueAt,
              std::optional<std::string> vtnReportId,
              std::optional<std::string> message);

  VtnClient &client_;
  Openadr3Store &store_;
  const ReportSetup &setup_;
  const std::function<Timestamp()> &wallClock_;
  const Openadr3Options &options_;
};

} // namespace grid_services::openadr3
