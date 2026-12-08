#include "protocols/openadr3/reports.hpp"

#include <stdexcept>

#include "protocols/openadr3/normalize.hpp"

namespace grid_services::openadr3 {

namespace {

// The SI prefix's multiplier.
double scaleFactor(const std::string &scale, const std::string &where) {
  if (scale == "none") {
    return 1;
  }
  if (scale == "k") {
    return 1e3;
  }
  if (scale == "M") {
    return 1e6;
  }
  throw std::invalid_argument(where + " has scale " + scale +
                              ", which is not none, k or M");
}

} // namespace

std::vector<ReportPoint>
bindReportPoints(const std::vector<ReportPointRow> &rows,
                 const std::vector<TelemetryPoint> &points) {
  std::vector<ReportPoint> bound;
  for (const auto &row : rows) {
    const std::string where =
        "report point " + row.payloadType + "/" + row.readingType;
    const TelemetryPoint *point = nullptr;
    for (const auto &candidate : points) {
      if (candidate.pointId == row.pointId) {
        point = &candidate;
      }
    }
    if (point == nullptr) {
      throw std::invalid_argument(where + " names telemetry point " +
                                  row.pointId +
                                  ", which the connection does not have");
    }

    std::string kind;
    std::string units;
    std::string reported;
    if (row.payloadType == "USAGE") {
      kind = "energy_real";
      units = "Wh";
      reported = "KWH";
    } else if (row.payloadType == "DEMAND") {
      kind = "power_real";
      units = "W";
      reported = "KW";
    } else {
      throw std::invalid_argument(where +
                                  ": only USAGE and DEMAND are reported");
    }
    if (point->item.kind != kind || point->item.units != units) {
      throw std::invalid_argument(
          where + " needs a " + kind + " point in " + units + "; " +
          row.pointId + " is " + point->item.kind + " in " +
          point->item.units);
    }

    bound.push_back({row.payloadType, row.readingType, row.resourceName,
                     *point,
                     scaleFactor(point->item.scale, "telemetry point " +
                                                        row.pointId) /
                         1000,
                     reported});
  }
  return bound;
}

const ReportPoint *findPoint(const std::vector<ReportPoint> &points,
                             const std::string &payloadType,
                             const std::string &readingType) {
  for (const auto &point : points) {
    if (point.payloadType == payloadType && point.readingType == readingType) {
      return &point;
    }
  }
  return nullptr;
}

std::vector<PlannedReport>
planReports(EventRowId, const Event &, const std::vector<ResolvedInterval> &,
            const std::vector<ReportPoint> &, const Identity &,
            std::chrono::seconds, Timestamp, std::chrono::seconds) {
  // Report descriptors are not planned yet, so no event asks for a report.
  return {};
}

} // namespace grid_services::openadr3
