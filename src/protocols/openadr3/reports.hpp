#pragma once

#include <chrono>
#include <memory>
#include <string>
#include <vector>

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

// The reports an event's report descriptors ask for, as rows to store.
std::vector<PlannedReport>
planReports(EventRowId eventId, const Event &event,
            const std::vector<ResolvedInterval> &intervals,
            const std::vector<ReportPoint> &points, const Identity &identity,
            std::chrono::seconds settle, Timestamp now,
            std::chrono::seconds giveUp);

} // namespace grid_services::openadr3
