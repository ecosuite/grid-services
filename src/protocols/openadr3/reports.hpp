#pragma once

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/telemetry.hpp"
#include "datum/datum.hpp"
#include "protocols/openadr3/model.hpp"
#include "protocols/openadr3/store.hpp"

namespace grid_services::openadr3 {

struct Identity;
struct ResolvedInterval;

// A report payload the connection can send, bound to the telemetry point
// its values are read from.
struct ReportPoint {
  std::string payloadType;
  std::string readingType;
  // Also a RESOURCE_NAME in the VEN's identity.
  std::string resourceName;
  TelemetryPoint point;
  // What the point's reduced value is multiplied by to give `units`.
  double factor = 1;
  // "KWH" or "KW".
  std::string units;
};

// The reports a connection can send and where their values come from.
struct ReportSetup {
  std::vector<ReportPoint> points;
  std::shared_ptr<datum::DatumReader> reader;
};

// Binds report point rows to the connection's telemetry points. USAGE needs
// an energy_real point in Wh and is reported in KWH; DEMAND needs a
// power_real point in W and is reported in KW. Throws std::invalid_argument,
// naming the row, for a point the connection does not have or one of
// another kind.
std::vector<ReportPoint>
bindReportPoints(const std::vector<ReportPointRow> &rows,
                 const std::vector<TelemetryPoint> &points);

// The point for a payload and reading type, or null.
const ReportPoint *findPoint(const std::vector<ReportPoint> &points,
                             const std::string &payloadType,
                             const std::string &readingType);

// Report descriptors larger than this many per-interval reports are not
// planned.
inline constexpr std::size_t maxReportsPerDescriptor = 1000;

// The reports an event's report descriptors ask for, as rows to store, in
// descriptor order (assumption A14 in the README). Two shapes are planned:
//
//   - whole event (startInterval -1, numIntervals -1, frequency -1,
//     repeat 1, the defaults): one report after the last interval, covering
//     them all;
//   - per interval (startInterval 0, numIntervals 1, frequency 1 or -1,
//     repeat -1): one report after each interval, covering it.
//
// Each is due `settle` after the end of the last interval it covers. A
// descriptor the connection cannot answer, such as a forecast, a payload
// type other than USAGE and DEMAND, one without a report point, one whose
// targets are other resources or another shape, is one skipped row saying
// why. So is a report of an open-ended interval, and one whose data was
// ready more than `giveUp` before `now`.
std::vector<PlannedReport>
planReports(EventRowId eventId, const Event &event,
            const std::vector<ResolvedInterval> &intervals,
            const std::vector<ReportPoint> &points, const Identity &identity,
            std::chrono::seconds settle, Timestamp now,
            std::chrono::seconds giveUp);

// "OK" for a good value; "MISSING" for anything else, which is sent
// without a value.
std::string dataQuality(datum::Quality quality);

// The body of POST /reports for `report`, from the value read for each
// interval it covers, in the point's units. A value that is not good is
// sent as DATA_QUALITY MISSING alone: the VEN never makes one up.
nlohmann::json
reportBody(const ReportRow &report, const std::string &venName,
           const std::vector<std::pair<ReportInterval, datum::Sample>> &values,
           const ReportPoint &point);

} // namespace grid_services::openadr3
