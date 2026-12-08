#include <gtest/gtest.h>

#include "protocols/openadr3/normalize.hpp"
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

Timestamp at(std::chrono::seconds offset) { return start + offset; }

std::vector<json> simple(int level) {
  return {fixtures::payload("SIMPLE", json::array({level}))};
}

class NormalizeTest : public ::testing::Test {
protected:
  void SetUp() override {
    settings.venName = "site-ven";
    settings.programName = "site-program";
    settings.acceptedPayloads = {"SIMPLE"};
  }

  Identity identity(const std::vector<ValuesMap> &venTargets = {},
                    const std::vector<ReportPoint> &points = {}) const {
    return makeIdentity(settings, venTargets, points);
  }

  Normalization normalize(const json &event, bool known = false,
                          Timestamp when = start) const {
    return normalizeEvent(parseEvent(event), parseProgram(program), identity(),
                          settings, when, known);
  }

  Normalized normalized(const json &event, bool known = false,
                        Timestamp when = start) const {
    auto result = normalize(event, known, when);
    if (const auto *refusal = std::get_if<Refusal>(&result)) {
      ADD_FAILURE() << "refused: " << refusal->reason;
    }
    EXPECT_TRUE(std::holds_alternative<Normalized>(result));
    return std::holds_alternative<Normalized>(result)
               ? std::get<Normalized>(result)
               : Normalized{};
  }

  std::string refusal(const json &event, bool known = false) const {
    const auto result = normalize(event, known);
    if (const auto *refused = std::get_if<Refusal>(&result)) {
      return refused->reason;
    }
    ADD_FAILURE() << "expected a refusal";
    return "";
  }

  Openadr3Settings settings;
  json program = fixtures::program();
};

std::vector<std::pair<int, int>> offsetsAndDurations(const Signal &signal) {
  std::vector<std::pair<int, int>> found;
  for (const auto &interval : signal.intervals) {
    found.emplace_back(interval.offsetSeconds, interval.durationSeconds);
  }
  return found;
}

ReportPoint reportPoint(const std::string &resource,
                        const std::string &pointId = "site-energy") {
  ReportPoint point;
  point.payloadType = "USAGE";
  point.readingType = "DIRECT_READ";
  point.resourceName = resource;
  point.point.pointId = pointId;
  point.factor = 0.001;
  point.units = "KWH";
  return point;
}

} // namespace

// ---------------------------------------------------------------------------
// Timing

TEST_F(NormalizeTest, DefaultLayoutIsContiguousFromEventStart) {
  const auto result = normalized(fixtures::simpleEvent(
      "event-1", "2026-12-08T11:00:00.000Z", "PT30M", {1, 2, 3}));

  EXPECT_EQ(result.event.startAt, at(1h));
  EXPECT_EQ(result.event.durationSeconds, 5400);
  ASSERT_EQ(result.event.signals.size(), 1u);
  EXPECT_EQ(offsetsAndDurations(result.event.signals[0]),
            (std::vector<std::pair<int, int>>{
                {0, 1800}, {1800, 1800}, {3600, 1800}}));
  ASSERT_EQ(result.intervals.size(), 3u);
  EXPECT_EQ(result.intervals[2], (ResolvedInterval{2, 2, at(2h), 1800}));
}

TEST_F(NormalizeTest, OverrideLayoutUsesEachIntervalsPeriod) {
  auto event = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(7, "2026-12-08T11:00:00Z", "PT15M", simple(1)),
       fixtures::interval(8, "2026-12-08T11:15:00Z", "PT45M", simple(2)),
       // Its duration falls back to the event's.
       fixtures::interval(9, "2026-12-08T13:00:00+01:00", "PT1H", simple(3))});
  event["intervals"][2]["intervalPeriod"].erase("duration");

  const auto result = normalized(event);

  EXPECT_EQ(result.event.startAt, at(1h));
  EXPECT_EQ(result.event.durationSeconds, 2 * 3600);
  EXPECT_EQ(offsetsAndDurations(result.event.signals[0]),
            (std::vector<std::pair<int, int>>{
                {0, 900}, {900, 2700}, {3600, 3600}}));
  EXPECT_EQ(result.intervals[1], (ResolvedInterval{1, 8, at(75min), 2700}));
}

TEST_F(NormalizeTest, MixedLayoutsAreRefused) {
  const auto event = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, "2026-12-08T11:00:00Z", "PT1H", simple(1)),
       fixtures::interval(1, simple(2))});
  EXPECT_EQ(refusal(event),
            "some intervals have their own intervalPeriod and others do not");
}

TEST_F(NormalizeTest, GapsAndOverlapsAreRefused) {
  const auto gap = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, "2026-12-08T11:00:00Z", "PT1H", simple(1)),
       fixtures::interval(1, "2026-12-08T12:05:00Z", "PT1H", simple(2))});
  EXPECT_EQ(refusal(gap), "intervals 0 and 1 overlap or leave a gap");

  const auto overlap = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, "2026-12-08T11:00:00Z", "PT1H", simple(1)),
       fixtures::interval(1, "2026-12-08T11:30:00Z", "PT1H", simple(2))});
  EXPECT_EQ(refusal(overlap), "intervals 0 and 1 overlap or leave a gap");

  const auto outOfOrder = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, "2026-12-08T12:00:00Z", "PT1H", simple(1)),
       fixtures::interval(1, "2026-12-08T11:00:00Z", "PT1H", simple(2))});
  EXPECT_EQ(refusal(outOfOrder), "intervals 0 and 1 overlap or leave a gap");
}

TEST_F(NormalizeTest, LastIntervalPt0sIsOpenEnded) {
  const auto single = normalized(
      fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z", "PT0S", {1}));
  EXPECT_EQ(single.event.durationSeconds, 0);
  EXPECT_FALSE(single.detail.endsAt);
  EXPECT_EQ(single.event.signals[0].intervals[0].durationSeconds, 0);

  const auto event = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, "2026-12-08T11:00:00Z", "PT1H", simple(1)),
       fixtures::interval(1, "2026-12-08T12:00:00Z", "PT0S", simple(2))});
  const auto result = normalized(event);
  EXPECT_EQ(result.event.durationSeconds, 0) << "open-ended";
  EXPECT_FALSE(result.detail.endsAt);
  EXPECT_EQ(offsetsAndDurations(result.event.signals[0]),
            (std::vector<std::pair<int, int>>{{0, 3600}, {3600, 0}}));
}

TEST_F(NormalizeTest, EarlierPt0sIsRefused) {
  const auto event = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, "2026-12-08T11:00:00Z", "PT0S", simple(1)),
       fixtures::interval(1, "2026-12-08T11:00:00Z", "PT1H", simple(2))});
  EXPECT_EQ(refusal(event), "interval 0 is open-ended but is not the last");

  EXPECT_EQ(refusal(fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z",
                                          "PT0S", {1, 2})),
            "the event's intervals have no duration");
}

TEST_F(NormalizeTest, RandomizeStartBecomesStartAfter) {
  auto event =
      fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z", "PT1H", {1});
  event["intervalPeriod"]["randomizeStart"] = "PT15M";
  const auto result = normalized(event);
  EXPECT_EQ(result.event.startAfterSeconds, 900);
  EXPECT_EQ(result.event.durationSeconds, 3600);
  EXPECT_EQ(result.detail.endsAt, at(2h + 15min))
      << "the event may run to the end of its randomisation window";

  event["intervalPeriod"]["randomizeStart"] = "PT0S";
  EXPECT_FALSE(normalized(event).event.startAfterSeconds);
  event["intervalPeriod"].erase("randomizeStart");
  EXPECT_FALSE(normalized(event).event.startAfterSeconds);
}

TEST_F(NormalizeTest, IntervalRandomizeStartIsRefused) {
  auto event = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, "2026-12-08T11:00:00Z", "PT1H", simple(1)),
       fixtures::interval(1, "2026-12-08T12:00:00Z", "PT1H", simple(2))});
  event["intervals"][1]["intervalPeriod"]["randomizeStart"] = "PT0S";
  EXPECT_TRUE(std::holds_alternative<Normalized>(normalize(event)));

  event["intervals"][1]["intervalPeriod"]["randomizeStart"] = "PT5M";
  EXPECT_EQ(refusal(event), "interval 1 asks for its own randomizeStart, "
                            "which is not supported");
}

TEST_F(NormalizeTest, NoIntervalsIsRefused) {
  EXPECT_EQ(refusal(fixtures::event("event-1", "2026-12-08T11:00:00Z", "PT1H",
                                    {})),
            "the event has no intervals");
}

TEST_F(NormalizeTest, ProgramIntervalPeriodIsNotADefault) {
  program["intervalPeriod"] = {{"start", "2026-12-08T11:00:00Z"},
                               {"duration", "PT1H"}};
  auto event =
      fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z", "PT1H", {1});
  event.erase("intervalPeriod");
  EXPECT_EQ(refusal(event),
            "interval 0 has no intervalPeriod and the event has none");
}

TEST_F(NormalizeTest, EventLongerThanTenYearsIsRefused) {
  EXPECT_EQ(refusal(fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z",
                                          "P3000D", {1, 2})),
            "the event is longer than 10 years");

  auto event =
      fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z", "P3650D", {1});
  EXPECT_TRUE(std::holds_alternative<Normalized>(normalize(event)))
      << "exactly 10 years";
  event["intervalPeriod"]["randomizeStart"] = "PT1S";
  EXPECT_EQ(refusal(event), "the event is longer than 10 years")
      << "with its randomisation window";

  // Too many intervals to place in time without overflowing.
  auto many = fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z",
                                    "P3650D", std::vector<int>(4000, 1));
  EXPECT_EQ(refusal(many), "the event is longer than 10 years");
}

TEST_F(NormalizeTest, NewEventAlreadyEndedIsExpired) {
  auto event =
      fixtures::simpleEvent("event-1", "2026-12-08T08:00:00Z", "PT1H", {1});
  EXPECT_TRUE(std::holds_alternative<Expired>(normalize(event)));

  event["intervalPeriod"]["randomizeStart"] = "PT2H";
  EXPECT_TRUE(std::holds_alternative<Normalized>(normalize(event)))
      << "its randomisation window is still open";

  event["intervals"][0]["payloads"] =
      json::array({fixtures::payload("PRICE", json::array({1}))});
  event["intervalPeriod"].erase("randomizeStart");
  EXPECT_TRUE(std::holds_alternative<Expired>(normalize(event)))
      << "history is not refused for its payloads";

  const auto open =
      fixtures::simpleEvent("event-1", "2020-01-01T00:00:00Z", "PT0S", {1});
  EXPECT_EQ(normalized(open).event.status, ProgramStatus::Active)
      << "an open-ended event never ends";
}

TEST_F(NormalizeTest, KnownEventAlreadyEndedIsCompleted) {
  const auto event =
      fixtures::simpleEvent("event-1", "2026-12-08T08:00:00Z", "PT1H", {1});
  EXPECT_EQ(normalized(event, true).event.status, ProgramStatus::Completed);

  const auto later =
      fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z", "PT1H", {1});
  EXPECT_EQ(normalized(later, true).event.status, ProgramStatus::Pending);
  const auto started =
      fixtures::simpleEvent("event-1", "2026-12-08T09:30:00Z", "PT1H", {1});
  EXPECT_EQ(normalized(started, true).event.status, ProgramStatus::Active);
  EXPECT_EQ(normalized(started, false).event.status, ProgramStatus::Active);
}

TEST_F(NormalizeTest, SubSecondTimingIsRefused) {
  EXPECT_EQ(refusal(fixtures::simpleEvent(
                "event-1", "2026-12-08T11:00:00.500Z", "PT1H", {1})),
            "sub-second timing is not supported");
  EXPECT_TRUE(std::holds_alternative<Normalized>(normalize(
      fixtures::simpleEvent("event-1", "2026-12-08T11:00:00.000Z", "PT1H",
                            {1}))));
}

// ---------------------------------------------------------------------------
// Payloads

TEST_F(NormalizeTest, SimpleLevelsBecomeLevelSignals) {
  const auto result = normalized(fixtures::simpleEvent(
      "event-1", "2026-12-08T11:00:00Z", "PT1H", {1, 2}));

  EXPECT_EQ(signalsToJson(result.event.signals), json::parse(R"([
    {"name": "SIMPLE", "type": "level", "id": "SIMPLE",
     "intervals": [{"offset_seconds": 0, "duration_seconds": 3600, "value": 1},
                   {"offset_seconds": 3600, "duration_seconds": 3600,
                    "value": 2}]}])"));
  EXPECT_EQ(result.detail.payloads,
            json::parse(R"([{"type": "SIMPLE", "signal": "SIMPLE"}])"));
}

TEST_F(NormalizeTest, SimpleOutOfRangeOrNonIntegralIsRefused) {
  EXPECT_EQ(refusal(fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z",
                                          "PT1H", {1, 4})),
            "SIMPLE in interval 1: level 4 is not 0, 1, 2 or 3");
  EXPECT_EQ(refusal(fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z",
                                          "PT1H", {-1})),
            "SIMPLE in interval 0: level -1 is not 0, 1, 2 or 3");

  auto event =
      fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z", "PT1H", {1});
  event["intervals"][0]["payloads"][0]["values"] = {1.5};
  EXPECT_EQ(refusal(event), "SIMPLE in interval 0: level 1.5 is not 0, 1, 2 "
                            "or 3");
  event["intervals"][0]["payloads"][0]["values"] = {1, 2};
  EXPECT_EQ(refusal(event), "SIMPLE in interval 0: it has 2 values, not one");
  event["intervals"][0]["payloads"][0]["values"] = json::array();
  EXPECT_EQ(refusal(event), "SIMPLE in interval 0: it has 0 values, not one");
}

TEST_F(NormalizeTest, PriceNeedsKwhAndCurrencyFromEventOrProgram) {
  settings.acceptedPayloads = {"PRICE"};
  auto event = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, {fixtures::payload("PRICE", {0.25})})});
  EXPECT_EQ(refusal(event), "PRICE gives no units; it is read only in KWH");

  program = fixtures::program("program-1", "site-program",
                              {fixtures::payloadDescriptor("PRICE", "KWH",
                                                           "AUD")});
  auto result = normalized(event);
  EXPECT_EQ(signalsToJson(result.event.signals), json::parse(R"([
    {"name": "PRICE", "type": "price", "id": "PRICE",
     "intervals": [{"offset_seconds": 0, "duration_seconds": 3600,
                    "value": 0.25}]}])"));
  EXPECT_EQ(result.detail.payloads, json::parse(R"([
    {"type": "PRICE", "signal": "PRICE", "units": "KWH",
     "currency": "AUD"}])"));

  // The event's descriptor comes before the program's.
  event["payloadDescriptors"] =
      json::array({fixtures::payloadDescriptor("PRICE", "MWH", "AUD")});
  EXPECT_EQ(refusal(event), "PRICE is in MWH; it is read only in KWH");
  event["payloadDescriptors"] =
      json::array({fixtures::payloadDescriptor("PRICE", "KWH")});
  EXPECT_EQ(refusal(event), "PRICE gives no currency");
  event["payloadDescriptors"] =
      json::array({fixtures::payloadDescriptor("PRICE", "KWH", "USD")});
  EXPECT_EQ(normalized(event).detail.payloads[0]["currency"], "USD");

  // A report's descriptor says nothing of the event's values.
  program = fixtures::program();
  event["payloadDescriptors"][0]["objectType"] = "REPORT_PAYLOAD_DESCRIPTOR";
  EXPECT_EQ(refusal(event), "PRICE gives no units; it is read only in KWH");

  settings.acceptedPayloads = {"EXPORT_PRICE"};
  auto exportPrice = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, {fixtures::payload("EXPORT_PRICE", {-0.05})})});
  exportPrice["payloadDescriptors"] =
      json::array({fixtures::payloadDescriptor("EXPORT_PRICE", "KWH", "AUD")});
  result = normalized(exportPrice);
  EXPECT_EQ(result.event.signals[0].name, "EXPORT_PRICE");
  EXPECT_EQ(result.event.signals[0].type, "price");
  EXPECT_EQ(result.event.signals[0].intervals[0].value, -0.05);
}

TEST_F(NormalizeTest, CapacityLimitsBecomeLimitSignalsInWatts) {
  settings.acceptedPayloads = {"IMPORT_CAPACITY_LIMIT",
                               "EXPORT_CAPACITY_LIMIT", "DISPATCH_SETPOINT"};
  program = fixtures::program(
      "program-1", "site-program",
      {fixtures::payloadDescriptor("IMPORT_CAPACITY_LIMIT", "KW"),
       fixtures::payloadDescriptor("EXPORT_CAPACITY_LIMIT", "KW"),
       fixtures::payloadDescriptor("DISPATCH_SETPOINT", "KW")});
  const auto event = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(
          0, {fixtures::payload("EXPORT_CAPACITY_LIMIT", {1.5}),
              fixtures::payload("IMPORT_CAPACITY_LIMIT", {0}),
              fixtures::payload("DISPATCH_SETPOINT", {-2.5})})});

  const auto result = normalized(event);

  EXPECT_EQ(signalsToJson(result.event.signals), json::parse(R"([
    {"name": "export", "type": "limit", "id": "EXPORT_CAPACITY_LIMIT",
     "intervals": [{"offset_seconds": 0, "duration_seconds": 3600,
                    "value": 1500.0}]},
    {"name": "import", "type": "limit", "id": "IMPORT_CAPACITY_LIMIT",
     "intervals": [{"offset_seconds": 0, "duration_seconds": 3600,
                    "value": 0.0}]},
    {"name": "DISPATCH_SETPOINT", "type": "setpoint", "id": "DISPATCH_SETPOINT",
     "intervals": [{"offset_seconds": 0, "duration_seconds": 3600,
                    "value": -2500.0}]}])"));

  auto negative = event;
  negative["intervals"][0]["payloads"][0]["values"] = {-1};
  EXPECT_EQ(refusal(negative),
            "EXPORT_CAPACITY_LIMIT in interval 0: limit -1 is negative");
}

TEST_F(NormalizeTest, LimitInOtherUnitsIsRefused) {
  settings.acceptedPayloads = {"EXPORT_CAPACITY_LIMIT"};
  auto event = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0,
                          {fixtures::payload("EXPORT_CAPACITY_LIMIT", {5})})});
  event["payloadDescriptors"] =
      json::array({fixtures::payloadDescriptor("EXPORT_CAPACITY_LIMIT", "W")});
  EXPECT_EQ(refusal(event),
            "EXPORT_CAPACITY_LIMIT is in W; it is read only in KW");
  event["payloadDescriptors"] = json::array(
      {fixtures::payloadDescriptor("EXPORT_CAPACITY_LIMIT", "kw")});
  EXPECT_EQ(refusal(event),
            "EXPORT_CAPACITY_LIMIT is in kw; it is read only in KW")
      << "units are compared exactly";
  event.erase("payloadDescriptors");
  EXPECT_EQ(refusal(event),
            "EXPORT_CAPACITY_LIMIT gives no units; it is read only in KW")
      << "no units are implied";
}

TEST_F(NormalizeTest, UnacceptedSupportedPayloadIsRefused) {
  const auto event = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, {fixtures::payload("SIMPLE", {1}),
                              fixtures::payload("IMPORT_CAPACITY_LIMIT",
                                                {5})})});
  EXPECT_EQ(refusal(event),
            "IMPORT_CAPACITY_LIMIT is not accepted by this connection");
}

TEST_F(NormalizeTest, UnsupportedPayloadIsIgnoredAndListed) {
  const auto event = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, {fixtures::payload("SIMPLE", {1}),
                              fixtures::payload("GHG", {420.5})}),
       fixtures::interval(1, {fixtures::payload("SIMPLE", {2})})});

  const auto result = normalized(event);

  ASSERT_EQ(result.event.signals.size(), 1u);
  EXPECT_EQ(result.event.signals[0].name, "SIMPLE");
  EXPECT_EQ(result.detail.payloads, json::parse(R"([
    {"type": "SIMPLE", "signal": "SIMPLE"},
    {"type": "GHG", "ignored": "not supported by this worker"}])"));
  EXPECT_EQ(result.detail.event, event) << "the raw event keeps it";
}

TEST_F(NormalizeTest, PayloadMissingFromAnIntervalIsRefused) {
  const auto event = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, {fixtures::payload("SIMPLE", {1})}),
       fixtures::interval(1, {fixtures::payload("GHG", {1})})});
  EXPECT_EQ(refusal(event), "SIMPLE is not given for every interval");
}

TEST_F(NormalizeTest, EventWithNoActionablePayloadIsRefused) {
  const auto event = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, {fixtures::payload("GHG", {1}),
                              fixtures::payload("ALERT_GRID_EMERGENCY",
                                                {"now"})})});
  EXPECT_EQ(refusal(event), "no payload this connection acts on");
  EXPECT_EQ(refusal(fixtures::event("event-1", "2026-12-08T11:00:00Z", "PT1H",
                                    {fixtures::interval(0, {})})),
            "no payload this connection acts on");
}

TEST_F(NormalizeTest, DuplicatePayloadInIntervalIsRefused) {
  const auto event = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, {fixtures::payload("SIMPLE", {1})}),
       fixtures::interval(1, {fixtures::payload("SIMPLE", {1}),
                              fixtures::payload("SIMPLE", {2})})});
  EXPECT_EQ(refusal(event), "SIMPLE appears twice in interval 1");
}

TEST_F(NormalizeTest, StringsAndBooleansAreNotNumbers) {
  auto event =
      fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z", "PT1H", {1});
  event["intervals"][0]["payloads"][0]["values"] = {"1"};
  EXPECT_EQ(refusal(event), "SIMPLE in interval 0: \"1\" is not a number");
  event["intervals"][0]["payloads"][0]["values"] = {true};
  EXPECT_EQ(refusal(event), "SIMPLE in interval 0: true is not a number");

  settings.acceptedPayloads = {"PRICE"};
  auto price = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, {fixtures::payload("PRICE", {false})})});
  price["payloadDescriptors"] =
      json::array({fixtures::payloadDescriptor("PRICE", "KWH", "AUD")});
  EXPECT_EQ(refusal(price), "PRICE in interval 0: false is not a number");
}

// ---------------------------------------------------------------------------
// Targets

TEST_F(NormalizeTest, UntargetedEventIsForUs) {
  auto event =
      fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z", "PT1H", {1});
  EXPECT_TRUE(std::holds_alternative<Normalized>(normalize(event)));
  event["targets"] = json::array();
  EXPECT_TRUE(std::holds_alternative<Normalized>(normalize(event)));
  event["targets"] = nullptr;
  EXPECT_TRUE(std::holds_alternative<Normalized>(normalize(event)));
}

TEST_F(NormalizeTest, VenNameTargetMatches) {
  EXPECT_TRUE(targetsMatch({{"VEN_NAME", {"other-ven", "site-ven"}}},
                           identity()));
  EXPECT_FALSE(targetsMatch({{"VEN_NAME", {"other-ven"}}}, identity()));
  EXPECT_TRUE(targetsMatch({{"PROGRAM_NAME", {"site-program"}}}, identity()));
  EXPECT_FALSE(targetsMatch({{"VEN_NAME", json::array()}}, identity()))
      << "an entry with no values names no VEN";

  auto event =
      fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z", "PT1H", {1});
  event["targets"] =
      json::array({fixtures::target("VEN_NAME", {"other-ven"})});
  EXPECT_TRUE(std::holds_alternative<NotForUs>(normalize(event)));
  event["targets"] =
      json::array({fixtures::target("VEN_NAME", {"site-ven"})});
  EXPECT_TRUE(std::holds_alternative<Normalized>(normalize(event)));
}

TEST_F(NormalizeTest, GroupFromSettingsOrVenObjectMatches) {
  const std::vector<ValuesMap> group = {{"GROUP", {"north"}}};
  EXPECT_FALSE(targetsMatch(group, identity()));

  settings.targets = {{"GROUP", {"south", "north"}}};
  EXPECT_TRUE(targetsMatch(group, identity()));

  settings.targets.clear();
  EXPECT_TRUE(targetsMatch(group, identity({{"GROUP", {"north", 7}}})));
  EXPECT_FALSE(targetsMatch({{"GROUP", {7}}}, identity({{"GROUP", {7}}})))
      << "only string values are part of the identity";
}

TEST_F(NormalizeTest, ResourceNameOfAReportPointMatches) {
  const std::vector<ValuesMap> resource = {{"RESOURCE_NAME", {"meter-1"}}};
  EXPECT_FALSE(targetsMatch(resource, identity()));
  EXPECT_TRUE(targetsMatch(resource, identity({}, {reportPoint("meter-1")})));
  EXPECT_FALSE(targetsMatch(resource, identity({}, {reportPoint("meter-2")})));
}

TEST_F(NormalizeTest, EveryTargetEntryMustMatch) {
  settings.targets = {{"GROUP", {"north"}}};
  EXPECT_TRUE(targetsMatch(
      {{"VEN_NAME", {"site-ven"}}, {"GROUP", {"north"}}}, identity()));
  EXPECT_FALSE(targetsMatch(
      {{"VEN_NAME", {"site-ven"}}, {"GROUP", {"south"}}}, identity()));
}

TEST_F(NormalizeTest, UnknownTargetTypeDoesNotMatch) {
  EXPECT_FALSE(targetsMatch({{"POSTAL_CODE", {"2000"}}}, identity()));
  EXPECT_FALSE(targetsMatch({{"x-private", {"site-ven"}}}, identity()));
}

// ---------------------------------------------------------------------------
// Hash

TEST_F(NormalizeTest, HashIgnoresTimestampsNullsAndKeyOrder) {
  const HashContext context{json::array(), {"SIMPLE"}, identity(), {}};
  const auto event =
      fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z", "PT1H", {1});
  const auto hash = contentHash(event, context);
  EXPECT_EQ(hash.size(), 64u);
  EXPECT_EQ(hash.find_first_not_of("0123456789abcdef"), std::string::npos);

  auto changed = event;
  changed["modificationDateTime"] = "2026-12-08T09:59:00.000Z";
  changed["createdDateTime"] = nullptr;
  changed["eventName"] = "Event event-1";
  changed["priority"] = nullptr;
  changed["intervals"][0]["intervalPeriod"] = nullptr;
  EXPECT_EQ(contentHash(changed, context), hash);

  const auto reordered = json::parse(R"({
    "intervals": [{"payloads": [{"values": [1], "type": "SIMPLE"}], "id": 0}],
    "intervalPeriod": {"duration": "PT1H", "start": "2026-12-08T11:00:00Z"},
    "eventName": "Event event-1", "programID": "program-1",
    "objectType": "EVENT", "id": "event-1"})");
  EXPECT_EQ(contentHash(reordered, context), hash);
}

TEST_F(NormalizeTest, HashChangesWithIntervalsDescriptorsOrAcceptedPayloads) {
  HashContext context{json::array(), {"SIMPLE"}, identity(), {}};
  const auto event =
      fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z", "PT1H", {1});
  const auto hash = contentHash(event, context);

  auto changed = event;
  changed["intervals"][0]["payloads"][0]["values"] = {2};
  EXPECT_NE(contentHash(changed, context), hash);
  changed = event;
  changed["payloadDescriptors"] =
      json::array({fixtures::payloadDescriptor("SIMPLE")});
  EXPECT_NE(contentHash(changed, context), hash);
  changed = event;
  changed["createdDateTime"] = "2026-12-08T09:59:00.000Z";
  changed["intervals"][0]["createdDateTime"] = "2026-12-08T09:59:00.000Z";
  EXPECT_NE(contentHash(changed, context), hash)
      << "only the top-level timestamps are dropped";

  auto program = context;
  program.programDescriptors =
      json::array({fixtures::payloadDescriptor("PRICE", "KWH", "AUD")});
  EXPECT_NE(contentHash(event, program), hash);

  auto accepting = context;
  accepting.acceptedPayloads = {"SIMPLE", "PRICE"};
  EXPECT_NE(contentHash(event, accepting), hash);
  auto reordered = context;
  reordered.acceptedPayloads = {"PRICE", "SIMPLE"};
  EXPECT_EQ(contentHash(event, reordered), contentHash(event, accepting))
      << "accepted payloads are a set";
}

TEST_F(NormalizeTest, HashChangesWithIdentityOnlyForTargetedEvents) {
  const HashContext before{json::array(), {"SIMPLE"}, identity(), {}};
  const HashContext after{json::array(),
                          {"SIMPLE"},
                          identity({{"GROUP", {"north"}}}),
                          {}};
  auto event =
      fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z", "PT1H", {1});
  EXPECT_EQ(contentHash(event, before), contentHash(event, after));

  event["targets"] = json::array({fixtures::target("GROUP", {"north"})});
  EXPECT_NE(contentHash(event, before), contentHash(event, after));

  event.erase("targets");
  event["reportDescriptors"] = json::array(
      {json{{"payloadType", "USAGE"},
            {"targets", json::array({fixtures::target("GROUP", {"north"})})}}});
  EXPECT_NE(contentHash(event, before), contentHash(event, after))
      << "a report descriptor's targets count too";
}

TEST_F(NormalizeTest,
       HashChangesWithReportPointsOnlyForEventsAskingForReports) {
  const HashContext without{json::array(), {"SIMPLE"}, identity(), {}};
  const HashContext with{
      json::array(), {"SIMPLE"}, identity(), {reportPoint("meter-1")}};
  auto event =
      fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z", "PT1H", {1});
  EXPECT_EQ(contentHash(event, without), contentHash(event, with));

  event["reportDescriptors"] =
      json::array({json{{"payloadType", "USAGE"}}});
  EXPECT_NE(contentHash(event, without), contentHash(event, with));
  const HashContext moved{json::array(),
                          {"SIMPLE"},
                          identity(),
                          {reportPoint("meter-1", "site-energy-2")}};
  EXPECT_NE(contentHash(event, with), contentHash(event, moved));
}

TEST_F(NormalizeTest, IsUnchangedOnlyForOpenCompletedOrRefusedEvents) {
  const std::string hash(64, 'a');
  EventIndexEntry entry{1, ProgramStatus::Pending, hash, at(1h), false};
  EXPECT_TRUE(isUnchanged(entry, hash, start));
  EXPECT_FALSE(isUnchanged(entry, std::string(64, 'b'), start));
  entry.hash.reset();
  EXPECT_FALSE(isUnchanged(entry, hash, start)) << "no detail stored";
  entry.hash = hash;

  entry.status = ProgramStatus::Active;
  EXPECT_TRUE(isUnchanged(entry, hash, start));
  entry.refused = true;
  EXPECT_FALSE(isUnchanged(entry, hash, start))
      << "refused, but not ended yet";
  entry.status = ProgramStatus::Pending;
  EXPECT_FALSE(isUnchanged(entry, hash, start));
  entry.refused = false;

  entry.status = ProgramStatus::Completed;
  EXPECT_FALSE(isUnchanged(entry, hash, start)) << "completed before its end";
  EXPECT_TRUE(isUnchanged(entry, hash, at(1h)));
  entry.endsAt.reset();
  EXPECT_FALSE(isUnchanged(entry, hash, at(1h)));

  entry.status = ProgramStatus::Cancelled;
  EXPECT_FALSE(isUnchanged(entry, hash, start)) << "withdrawn, may be revived";
  entry.refused = true;
  EXPECT_TRUE(isUnchanged(entry, hash, start));

  entry.status = ProgramStatus::Superseded;
  EXPECT_FALSE(isUnchanged(entry, hash, start));
}

// ---------------------------------------------------------------------------
// Fields

TEST_F(NormalizeTest, NormalizedFieldsForOpenadr3) {
  auto event =
      fixtures::simpleEvent("event-1", "2026-12-08T11:00:00Z", "PT1H", {1});
  event["priority"] = 3;
  event["intervalPeriod"]["randomizeStart"] = "PT10M";
  event["reportDescriptors"] =
      json::array({json{{"payloadType", "USAGE"}}});

  const auto result = normalized(event);

  const auto &out = result.event;
  EXPECT_EQ(out.programEventId, "event-1");
  EXPECT_EQ(out.modificationNumber, 0);
  EXPECT_EQ(out.status, ProgramStatus::Pending);
  EXPECT_EQ(out.startAt, at(1h));
  EXPECT_EQ(out.durationSeconds, 3600);
  EXPECT_EQ(out.startAfterSeconds, 600);
  EXPECT_EQ(out.marketContext, "site-program");
  EXPECT_FALSE(out.testEvent);
  EXPECT_FALSE(out.responseRequired);
  EXPECT_EQ(out.comment, "Event event-1");
  EXPECT_FALSE(out.programRequestId);
  EXPECT_TRUE(out.declinable);

  const auto &detail = result.detail;
  EXPECT_EQ(detail.programId, "program-1");
  EXPECT_EQ(detail.eventName, "Event event-1");
  EXPECT_EQ(detail.priority, 3);
  EXPECT_EQ(detail.contentHash, "") << "the caller computes it";
  EXPECT_EQ(detail.endsAt, at(2h + 10min));
  EXPECT_EQ(detail.vtnModifiedAt,
            Timestamp(std::chrono::sys_days{std::chrono::year{2026} /
                                            std::chrono::December / 1} +
                      9h + 30min));
  EXPECT_EQ(detail.reportDescriptors, event["reportDescriptors"]);
  EXPECT_EQ(detail.event, event);
  EXPECT_EQ(result.parsed.id, "event-1");

  event.erase("reportDescriptors");
  EXPECT_EQ(normalized(event).detail.reportDescriptors, json::array());
}
