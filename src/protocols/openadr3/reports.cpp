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
planReports(EventRowId eventId, const Event &event,
            const std::vector<ResolvedInterval> &intervals,
            const std::vector<ReportPoint> &points, const Identity &identity,
            std::chrono::seconds settle, Timestamp now,
            std::chrono::seconds giveUp) {
  std::vector<PlannedReport> plan;
  for (std::size_t i = 0; i < event.reportDescriptors.size(); ++i) {
    const auto &descriptor = event.reportDescriptors[i];
    PlannedReport report;
    report.eventId = eventId;
    report.programId = event.programId;
    report.programEventId = event.id;
    report.descriptorIndex = static_cast<int>(i);
    report.payloadType = descriptor.payloadType;
    report.readingType = descriptor.readingType.value_or("DIRECT_READ");
    report.units = descriptor.units;
    report.aggregate = descriptor.aggregate;
    const auto named = [&](int sequence) {
      report.sequence = sequence;
      report.reportName = event.id + "-d" + std::to_string(i) + "-r" +
                          std::to_string(sequence);
    };
    const auto skipped = [&](std::string why) {
      named(0);
      report.status = ReportStatus::Skipped;
      report.message = std::move(why);
      plan.push_back(report);
    };

    if (!descriptor.historical) {
      skipped("forecast reports are not supported");
      continue;
    }
    if (report.payloadType != "USAGE" && report.payloadType != "DEMAND") {
      skipped(report.payloadType + " reports are not supported");
      continue;
    }
    const auto *point =
        findPoint(points, report.payloadType, report.readingType);
    if (point == nullptr) {
      skipped("this connection has no report point for " +
              report.payloadType + "/" + report.readingType);
      continue;
    }
    report.units = point->units;
    report.resourceName = point->resourceName;
    // A descriptor speaks of the resource whose values it would carry.
    auto narrowed = identity;
    narrowed.values["RESOURCE_NAME"] = {point->resourceName};
    if (!targetsMatch(descriptor.targets, narrowed)) {
      skipped("for other resources");
      continue;
    }
    if (descriptor.units && *descriptor.units != point->units) {
      skipped("asks for " + *descriptor.units + "; " + report.payloadType +
              " is reported in " + point->units);
      continue;
    }
    const bool wholeEvent =
        descriptor.startInterval == -1 && descriptor.numIntervals == -1 &&
        descriptor.frequency == -1 && descriptor.repeat == 1;
    const bool perInterval =
        descriptor.startInterval == 0 && descriptor.numIntervals == 1 &&
        (descriptor.frequency == 1 || descriptor.frequency == -1) &&
        descriptor.repeat == -1;
    if (!wholeEvent && !perInterval) {
      skipped("this combination of startInterval/numIntervals/frequency/"
              "repeat is not supported");
      continue;
    }
    if (perInterval && intervals.size() > maxReportsPerDescriptor) {
      skipped("more than " + std::to_string(maxReportsPerDescriptor) +
              " intervals");
      continue;
    }

    // Each report covers a run of intervals [first, last].
    const auto covering = [&](int sequence, std::size_t first,
                              std::size_t last, const char *openEnded) {
      named(sequence);
      report.intervals.clear();
      for (auto j = first; j <= last; ++j) {
        const auto &interval = intervals[j];
        report.intervals.push_back({interval.index, interval.id,
                                    interval.start,
                                    interval.durationSeconds});
      }
      report.readyAt.reset();
      report.dueAt.reset();
      report.message.reset();
      const auto &end = intervals[last];
      if (end.durationSeconds == 0) {
        report.status = ReportStatus::Skipped;
        report.message = openEnded;
      } else {
        report.readyAt =
            end.start + std::chrono::seconds(end.durationSeconds) + settle;
        if (*report.readyAt < now - giveUp) {
          report.status = ReportStatus::Skipped;
          report.message = "too old to report";
        } else {
          report.status = ReportStatus::Pending;
          report.dueAt = report.readyAt;
        }
      }
      plan.push_back(report);
    };
    if (intervals.empty()) {
      skipped("the event has no intervals");
    } else if (wholeEvent) {
      covering(0, 0, intervals.size() - 1, "the event is open-ended");
    } else {
      for (std::size_t j = 0; j < intervals.size(); ++j) {
        covering(static_cast<int>(j), j, j,
                 "the covered interval is open-ended");
      }
    }
  }
  return plan;
}

std::string dataQuality(datum::Quality quality) {
  return quality == datum::Quality::Good ? "OK" : "MISSING";
}

nlohmann::json
reportBody(const ReportRow &report, const std::string &venName,
           const std::vector<std::pair<ReportInterval, datum::Sample>> &values,
           const ReportPoint &point) {
  using json = nlohmann::json;
  auto intervals = json::array();
  for (const auto &[interval, sample] : values) {
    // A good quality always has a value; a value of any other quality is
    // not sent.
    const auto quality = sample.value ? dataQuality(sample.quality)
                                      : dataQuality(datum::Quality::NoValue);
    auto payloads = json::array();
    if (quality == "OK") {
      payloads.push_back({{"type", report.payloadType},
                          {"values", json::array({*sample.value})}});
    }
    payloads.push_back(
        {{"type", "DATA_QUALITY"}, {"values", json::array({quality})}});
    intervals.push_back(
        {{"id", interval.id},
         {"intervalPeriod",
          {{"start", isoTime(interval.start)},
           {"duration", formatDuration(std::chrono::seconds(
                            interval.durationSeconds))}}},
         {"payloads", std::move(payloads)}});
  }
  return {{"programID", report.programId},
          {"eventID", report.programEventId},
          {"clientName", venName},
          {"reportName", report.reportName},
          {"payloadDescriptors",
           json::array({{{"objectType", "REPORT_PAYLOAD_DESCRIPTOR"},
                         {"payloadType", report.payloadType},
                         {"readingType", report.readingType},
                         {"units", point.units}}})},
          {"resources",
           json::array(
               {{{"resourceName", report.aggregate ? "AGGREGATED_REPORT"
                                                   : point.resourceName},
                 {"intervals", std::move(intervals)}}})}};
}

} // namespace grid_services::openadr3
