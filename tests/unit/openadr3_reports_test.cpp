#include <gtest/gtest.h>

#include "protocols/openadr3/normalize.hpp"
#include "protocols/openadr3/reports.hpp"
#include "support/openadr3_fixtures.hpp"

using namespace std::chrono_literals;
using namespace grid_services;
using namespace grid_services::openadr3;
namespace fixtures = grid_services::testing::openadr3_fixtures;
using nlohmann::json;

namespace {

// 2026-12-08T10:00:00Z.
const Timestamp start{std::chrono::sys_days{std::chrono::year{2026} /
                                            std::chrono::December / 8} +
                      10h};

TelemetryPoint telemetry(const std::string &pointId, const std::string &kind,
                         const std::string &units,
                         const std::string &scale = "none") {
  TelemetryPoint point;
  point.pointId = pointId;
  point.item.kind = kind;
  point.item.units = units;
  point.item.scale = scale;
  point.source.nodeId = 7;
  point.source.sourceId = "/site/meter";
  point.source.property = kind == "energy_real" ? "wattHours" : "watts";
  return point;
}

const std::vector<TelemetryPoint> sitePoints = {
    telemetry("site-energy", "energy_real", "Wh"),
    telemetry("site-power", "power_real", "W"),
};

std::vector<ReportPoint> boundPoints() {
  return bindReportPoints({{"USAGE", "DIRECT_READ", "meter-1", "site-energy"},
                           {"DEMAND", "DIRECT_READ", "meter-1", "site-power"}},
                          sitePoints);
}

// Three contiguous 30-minute intervals from 10:00, ids 10, 11 and 12.
std::vector<ResolvedInterval> threeIntervals() {
  return {{0, 10, start, 1800},
          {1, 11, start + 30min, 1800},
          {2, 12, start + 1h, 1800}};
}

// An event with the given report descriptors and threeIntervals()'
// layout.
Event eventAsking(const std::vector<json> &descriptors) {
  auto event = fixtures::simpleEvent("event-1", "2026-12-08T10:00:00.000Z",
                                     "PT30M", {1, 1, 1});
  for (int i = 0; i < 3; ++i) {
    event["intervals"][i]["id"] = 10 + i;
  }
  event["reportDescriptors"] = descriptors;
  return parseEvent(event);
}

// A targets list of one entry.
json targets(const json &target) { return json::array({target}); }

json usage(const json &extra = json::object()) {
  json descriptor = {{"payloadType", "USAGE"}};
  descriptor.update(extra);
  return descriptor;
}

class Openadr3PlanReportsTest : public ::testing::Test {
protected:
  std::vector<PlannedReport>
  plan(const std::vector<json> &descriptors,
       const std::vector<ResolvedInterval> &intervals = threeIntervals(),
       Timestamp now = start) const {
    return planReports(42, eventAsking(descriptors), intervals, points,
                       identity, 20s, now, 24h);
  }

  // The one row a descriptor gives, skipped, and why.
  std::string skipped(const json &descriptor) const {
    const auto rows = plan({descriptor});
    EXPECT_EQ(rows.size(), 1u);
    if (rows.empty()) {
      return "";
    }
    EXPECT_EQ(rows[0].status, ReportStatus::Skipped);
    EXPECT_EQ(rows[0].reportName, "event-1-d0-r0");
    EXPECT_FALSE(rows[0].dueAt);
    return rows[0].message.value_or("");
  }

  std::vector<ReportPoint> points = boundPoints();
  Identity identity{{{"VEN_NAME", {"site-ven"}},
                     {"RESOURCE_NAME", {"meter-1", "battery-1"}}}};
};

} // namespace

// ---------------------------------------------------------------------------
// Binding

TEST(Openadr3ReportsTest, BindsUsageToEnergyAndDemandToPower) {
  const auto points = boundPoints();

  ASSERT_EQ(points.size(), 2u);
  EXPECT_EQ(points[0].payloadType, "USAGE");
  EXPECT_EQ(points[0].readingType, "DIRECT_READ");
  EXPECT_EQ(points[0].resourceName, "meter-1");
  EXPECT_EQ(points[0].point.pointId, "site-energy");
  EXPECT_EQ(points[0].units, "KWH");
  EXPECT_EQ(points[1].payloadType, "DEMAND");
  EXPECT_EQ(points[1].point.pointId, "site-power");
  EXPECT_EQ(points[1].units, "KW");

  EXPECT_EQ(findPoint(points, "DEMAND", "DIRECT_READ"), &points[1]);
  EXPECT_EQ(findPoint(points, "DEMAND", "SUMMED"), nullptr);
  EXPECT_EQ(findPoint(points, "READING", "DIRECT_READ"), nullptr);
}

TEST(Openadr3ReportsTest, RejectsUnknownPointOrWrongKind) {
  try {
    bindReportPoints({{"USAGE", "DIRECT_READ", "meter-1", "missing"}},
                     sitePoints);
    ADD_FAILURE() << "expected std::invalid_argument";
  } catch (const std::invalid_argument &error) {
    EXPECT_STREQ(error.what(), "report point USAGE/DIRECT_READ names "
                               "telemetry point missing, which the "
                               "connection does not have");
  }

  try {
    bindReportPoints({{"USAGE", "DIRECT_READ", "meter-1", "site-power"}},
                     sitePoints);
    ADD_FAILURE() << "expected std::invalid_argument";
  } catch (const std::invalid_argument &error) {
    EXPECT_STREQ(error.what(), "report point USAGE/DIRECT_READ needs a "
                               "energy_real point in Wh; site-power is "
                               "power_real in W");
  }

  // Energy in other units is not read as Wh.
  EXPECT_THROW(
      bindReportPoints({{"USAGE", "DIRECT_READ", "meter-1", "odd"}},
                       {telemetry("odd", "energy_real", "VAh")}),
      std::invalid_argument);
  EXPECT_THROW(
      bindReportPoints({{"DEMAND", "DIRECT_READ", "meter-1", "site-energy"}},
                       sitePoints),
      std::invalid_argument);
  EXPECT_THROW(
      bindReportPoints({{"READING", "DIRECT_READ", "meter-1", "site-energy"}},
                       sitePoints),
      std::invalid_argument);
}

TEST(Openadr3ReportsTest, ConvertsScaleToKwAndKwh) {
  const auto points = bindReportPoints(
      {{"USAGE", "DIRECT_READ", "meter-1", "wh"},
       {"USAGE", "SUMMED", "meter-1", "kwh"},
       {"DEMAND", "DIRECT_READ", "meter-1", "mw"}},
      {telemetry("wh", "energy_real", "Wh"),
       telemetry("kwh", "energy_real", "Wh", "k"),
       telemetry("mw", "power_real", "W", "M")});

  ASSERT_EQ(points.size(), 3u);
  EXPECT_DOUBLE_EQ(points[0].factor, 0.001);
  EXPECT_DOUBLE_EQ(points[1].factor, 1);
  EXPECT_DOUBLE_EQ(points[2].factor, 1000);
  EXPECT_DOUBLE_EQ(1234 * points[0].factor, 1.234);

  EXPECT_THROW(bindReportPoints({{"DEMAND", "DIRECT_READ", "meter-1", "g"}},
                                {telemetry("g", "power_real", "W", "G")}),
               std::invalid_argument);
}

// ---------------------------------------------------------------------------
// Planning

TEST_F(Openadr3PlanReportsTest, DefaultDescriptorIsOneReportAfterTheEvent) {
  const auto rows = plan({usage()});

  ASSERT_EQ(rows.size(), 1u);
  const auto &row = rows[0];
  EXPECT_EQ(row.eventId, 42);
  EXPECT_EQ(row.programId, "program-1");
  EXPECT_EQ(row.programEventId, "event-1");
  EXPECT_EQ(row.descriptorIndex, 0);
  EXPECT_EQ(row.sequence, 0);
  EXPECT_EQ(row.reportName, "event-1-d0-r0");
  EXPECT_EQ(row.payloadType, "USAGE");
  EXPECT_EQ(row.readingType, "DIRECT_READ");
  EXPECT_EQ(row.units, "KWH");
  EXPECT_EQ(row.resourceName, "meter-1");
  EXPECT_FALSE(row.aggregate);
  EXPECT_EQ(row.intervals,
            (std::vector<ReportInterval>{{0, 10, start, 1800},
                                         {1, 11, start + 30min, 1800},
                                         {2, 12, start + 1h, 1800}}));
  EXPECT_EQ(row.readyAt, start + 90min + 20s);
  EXPECT_EQ(row.dueAt, row.readyAt);
  EXPECT_EQ(row.status, ReportStatus::Pending);
  EXPECT_FALSE(row.message);
}

TEST_F(Openadr3PlanReportsTest, PerIntervalDescriptorReportsEachInterval) {
  for (const int frequency : {1, -1}) {
    const auto rows = plan({usage(), usage({{"payloadType", "DEMAND"},
                                            {"startInterval", 0},
                                            {"numIntervals", 1},
                                            {"frequency", frequency},
                                            {"repeat", -1}})});

    ASSERT_EQ(rows.size(), 4u) << "frequency " << frequency;
    EXPECT_EQ(rows[0].reportName, "event-1-d0-r0");
    for (int j = 0; j < 3; ++j) {
      const auto &row = rows[static_cast<std::size_t>(j) + 1];
      EXPECT_EQ(row.descriptorIndex, 1);
      EXPECT_EQ(row.sequence, j);
      EXPECT_EQ(row.reportName, "event-1-d1-r" + std::to_string(j));
      EXPECT_EQ(row.payloadType, "DEMAND");
      EXPECT_EQ(row.units, "KW");
      ASSERT_EQ(row.intervals.size(), 1u);
      EXPECT_EQ(row.intervals[0].id, 10 + j);
      EXPECT_EQ(row.intervals[0].index, j);
      EXPECT_EQ(row.readyAt, start + 30min * (j + 1) + 20s);
      EXPECT_EQ(row.dueAt, row.readyAt);
      EXPECT_EQ(row.status, ReportStatus::Pending);
    }
  }
}

TEST_F(Openadr3PlanReportsTest, OtherDescriptorShapesAreSkipped) {
  const std::string why = "this combination of startInterval/numIntervals/"
                          "frequency/repeat is not supported";
  EXPECT_EQ(skipped(usage({{"startInterval", 1}})), why);
  EXPECT_EQ(skipped(usage({{"numIntervals", 2}})), why);
  EXPECT_EQ(skipped(usage({{"frequency", 2}})), why);
  EXPECT_EQ(skipped(usage({{"repeat", 3}})), why);
  EXPECT_EQ(skipped(usage({{"startInterval", 0},
                           {"numIntervals", 1},
                           {"frequency", 2},
                           {"repeat", -1}})),
            why);
  EXPECT_EQ(skipped(usage({{"startInterval", 0},
                           {"numIntervals", 1},
                           {"repeat", 1}})),
            why);

  // Per-interval reports of a very long event are not planned.
  std::vector<ResolvedInterval> many;
  for (int i = 0; i < 1001; ++i) {
    many.push_back({i, i, start + 1min * i, 60});
  }
  const auto rows = planReports(42, eventAsking({usage({{"startInterval", 0},
                                                        {"numIntervals", 1},
                                                        {"repeat", -1}})}),
                                many, points, identity, 20s, start, 24h);
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_EQ(rows[0].status, ReportStatus::Skipped);
  EXPECT_EQ(rows[0].message, "more than 1000 intervals");
}

TEST_F(Openadr3PlanReportsTest, ForecastIsSkipped) {
  EXPECT_EQ(skipped(usage({{"historical", false}})),
            "forecast reports are not supported");
}

TEST_F(Openadr3PlanReportsTest, UnsupportedPayloadIsSkipped) {
  EXPECT_EQ(skipped({{"payloadType", "READING"}}),
            "READING reports are not supported");
  EXPECT_EQ(skipped({{"payloadType", "STORAGE_CHARGE_LEVEL"}}),
            "STORAGE_CHARGE_LEVEL reports are not supported");
}

TEST_F(Openadr3PlanReportsTest, MissingPointIsSkipped) {
  EXPECT_EQ(skipped(usage({{"readingType", "SUMMED"}})),
            "this connection has no report point for USAGE/SUMMED");
  points.clear();
  EXPECT_EQ(skipped(usage()),
            "this connection has no report point for USAGE/DIRECT_READ");
}

TEST_F(Openadr3PlanReportsTest, UnitsMismatchIsSkipped) {
  EXPECT_EQ(skipped(usage({{"units", "WH"}})),
            "asks for WH; USAGE is reported in KWH");
  EXPECT_EQ(skipped({{"payloadType", "DEMAND"}, {"units", "W"}}),
            "asks for W; DEMAND is reported in KW");
  // The units it is reported in are fine.
  EXPECT_EQ(plan({usage({{"units", "KWH"}})})[0].status,
            ReportStatus::Pending);
}

TEST_F(Openadr3PlanReportsTest, ForeignDescriptorTargetsAreSkipped) {
  EXPECT_EQ(skipped(usage(
                {{"targets", targets(fixtures::target("VEN_NAME",
                                                      {"other-ven"}))}})),
            "for other resources");
  EXPECT_EQ(skipped(usage(
                {{"targets", targets(fixtures::target("GROUP", {"g1"}))}})),
            "for other resources");
  EXPECT_EQ(plan({usage({{"targets", targets(fixtures::target(
                                          "VEN_NAME", {"site-ven"}))}})})[0]
                .status,
            ReportStatus::Pending);
}

TEST_F(Openadr3PlanReportsTest, ResourceTargetMatchesThePointsResource) {
  // The VEN has battery-1 too, but USAGE is read from meter-1.
  EXPECT_EQ(skipped(usage({{"targets", targets(fixtures::target(
                                               "RESOURCE_NAME",
                                               {"battery-1"}))}})),
            "for other resources");
  const auto rows = plan({usage(
      {{"targets", targets(fixtures::target("RESOURCE_NAME",
                                            {"battery-1", "meter-1"}))}})});
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_EQ(rows[0].status, ReportStatus::Pending);
  EXPECT_EQ(rows[0].resourceName, "meter-1");
}

TEST_F(Openadr3PlanReportsTest, OpenEndedCoveredIntervalIsSkipped) {
  auto intervals = threeIntervals();
  intervals[2].durationSeconds = 0;

  auto rows = plan({usage()}, intervals);
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_EQ(rows[0].status, ReportStatus::Skipped);
  EXPECT_EQ(rows[0].message, "the event is open-ended");
  EXPECT_FALSE(rows[0].dueAt);

  rows = plan({usage({{"startInterval", 0},
                      {"numIntervals", 1},
                      {"frequency", 1},
                      {"repeat", -1}})},
              intervals);
  ASSERT_EQ(rows.size(), 3u);
  EXPECT_EQ(rows[0].status, ReportStatus::Pending);
  EXPECT_EQ(rows[1].status, ReportStatus::Pending);
  EXPECT_EQ(rows[2].status, ReportStatus::Skipped);
  EXPECT_EQ(rows[2].reportName, "event-1-d0-r2");
  EXPECT_EQ(rows[2].message, "the covered interval is open-ended");
}

TEST_F(Openadr3PlanReportsTest, TooOldReportsArePlannedSkipped) {
  const auto perInterval = usage({{"startInterval", 0},
                                  {"numIntervals", 1},
                                  {"frequency", 1},
                                  {"repeat", -1}});
  // A day after the second interval's report was ready.
  const auto now = start + 1h + 20s + 24h + 1s;

  const auto rows = plan({perInterval}, threeIntervals(), now);

  ASSERT_EQ(rows.size(), 3u);
  EXPECT_EQ(rows[0].status, ReportStatus::Skipped);
  EXPECT_EQ(rows[0].message, "too old to report");
  EXPECT_EQ(rows[1].status, ReportStatus::Skipped);
  EXPECT_EQ(rows[1].message, "too old to report");
  EXPECT_FALSE(rows[1].dueAt);
  EXPECT_EQ(rows[2].status, ReportStatus::Pending);
  EXPECT_EQ(rows[2].dueAt, start + 90min + 20s);
}

TEST_F(Openadr3PlanReportsTest, AggregateUsesAggregatedReport) {
  const auto rows = plan({usage({{"aggregate", true}})});
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_TRUE(rows[0].aggregate);
  EXPECT_EQ(rows[0].status, ReportStatus::Pending);

  ReportRow row;
  static_cast<PlannedReport &>(row) = rows[0];
  std::vector<std::pair<ReportInterval, datum::Sample>> values;
  for (const auto &interval : row.intervals) {
    values.emplace_back(interval,
                        datum::Sample{1.5, datum::Quality::Good});
  }
  const auto body = reportBody(row, "site-ven", values, points[0]);
  ASSERT_EQ(body["resources"].size(), 1u);
  EXPECT_EQ(body["resources"][0]["resourceName"], "AGGREGATED_REPORT");

  row.aggregate = false;
  EXPECT_EQ(reportBody(row, "site-ven", values,
                       points[0])["resources"][0]["resourceName"],
            "meter-1");
}

// ---------------------------------------------------------------------------
// Body

TEST(Openadr3ReportsTest, ReportBodyHasDataQualityAndOmitsMissingValues) {
  const auto points = boundPoints();
  ReportRow row;
  row.programId = "program-1";
  row.programEventId = "event-1";
  row.reportName = "event-1-d0-r0";
  row.payloadType = "USAGE";
  row.readingType = "DIRECT_READ";
  row.units = "KWH";
  row.resourceName = "meter-1";
  row.intervals = {{0, 10, start, 300},
                   {1, 11, start + 5min, 300},
                   {2, 12, start + 10min, 300},
                   {3, 13, start + 15min, 300}};

  const auto body = reportBody(
      row, "site-ven",
      {{row.intervals[0], {1.234, datum::Quality::Good}},
       {row.intervals[1], {std::nullopt, datum::Quality::NoValue}},
       {row.intervals[2], {std::nullopt, datum::Quality::Unreadable}},
       {row.intervals[3], {9.5, datum::Quality::Stale}}},
      points[0]);

  const auto interval = [](int id, const std::string &start,
                           const std::vector<json> &payloads) {
    return json{{"id", id},
                {"intervalPeriod", {{"start", start}, {"duration", "PT5M"}}},
                {"payloads", payloads}};
  };
  const auto quality = [](const std::string &value) {
    return fixtures::payload("DATA_QUALITY", json::array({value}));
  };
  const json expected = {
      {"programID", "program-1"},
      {"eventID", "event-1"},
      {"clientName", "site-ven"},
      {"reportName", "event-1-d0-r0"},
      {"payloadDescriptors",
       json::array({{{"objectType", "REPORT_PAYLOAD_DESCRIPTOR"},
                     {"payloadType", "USAGE"},
                     {"readingType", "DIRECT_READ"},
                     {"units", "KWH"}}})},
      {"resources",
       json::array(
           {{{"resourceName", "meter-1"},
             {"intervals",
              json::array(
                  {interval(10, "2026-12-08T10:00:00.000Z",
                            {fixtures::payload("USAGE", json::array({1.234})),
                             quality("OK")}),
                   interval(11, "2026-12-08T10:05:00.000Z",
                            {quality("MISSING")}),
                   interval(12, "2026-12-08T10:10:00.000Z",
                            {quality("MISSING")}),
                   interval(13, "2026-12-08T10:15:00.000Z",
                            {quality("MISSING")})})}}})}};
  EXPECT_EQ(body, expected) << body.dump(2);
  EXPECT_FALSE(body.contains("objectType"));

  EXPECT_EQ(dataQuality(datum::Quality::Good), "OK");
  EXPECT_EQ(dataQuality(datum::Quality::NoValue), "MISSING");
  EXPECT_EQ(dataQuality(datum::Quality::Stale), "MISSING");
  EXPECT_EQ(dataQuality(datum::Quality::Unreadable), "MISSING");
}
