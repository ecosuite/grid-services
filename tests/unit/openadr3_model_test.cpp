#include <gtest/gtest.h>

#include "protocols/openadr3/model.hpp"

using namespace std::chrono_literals;
using namespace grid_services;
using namespace grid_services::openadr3;
using nlohmann::json;

namespace {

// 2026-12-08T10:00:00Z.
const Millis tenAm{std::chrono::sys_days{std::chrono::year{2026} /
                                         std::chrono::December / 8} +
                   10h};

std::string invalidReason(const json &event) {
  try {
    parseEvent(event);
  } catch (const InvalidObject &error) {
    return error.what();
  }
  ADD_FAILURE() << "expected InvalidObject for " << event.dump();
  return "";
}

json event() {
  return json::parse(R"({
    "id": "event-1", "programID": "program-1", "objectType": "EVENT",
    "intervalPeriod": {"start": "2026-12-08T10:00:00Z", "duration": "PT1H"},
    "intervals": [{"id": 0, "payloads": [{"type": "SIMPLE", "values": [1]}]}]
  })");
}

} // namespace

TEST(Openadr3Model, ParsesRfc3339WithZoneAndFraction) {
  EXPECT_EQ(parseDateTime("2026-12-08T10:00:00Z"), tenAm);
  EXPECT_EQ(parseDateTime("2026-12-08t10:00:00z"), tenAm);
  EXPECT_EQ(parseDateTime("2026-12-08T10:00:00.123Z"), tenAm + 123ms);
  // Truncated, not rounded, to milliseconds.
  EXPECT_EQ(parseDateTime("2026-12-08T10:00:00.1239999Z"), tenAm + 123ms);
  EXPECT_EQ(parseDateTime("2026-12-08T10:00:00.5Z"), tenAm + 500ms);
  EXPECT_EQ(parseDateTime("2026-12-08T20:30:00+10:30"), tenAm);
  EXPECT_EQ(parseDateTime("2026-12-08T05:00:00.250-05:00"), tenAm + 250ms);
  EXPECT_EQ(parseDateTime("2026-12-08T10:00:00+00:00"), tenAm);
  EXPECT_EQ(parseDateTime("2024-02-29T00:00:00Z"),
            Millis{std::chrono::sys_days{std::chrono::year{2024} /
                                         std::chrono::February / 29}});
}

TEST(Openadr3Model, RejectsTimesWithoutZone) {
  for (const char *bad :
       {"10:00:00", "2026-12-08T10:00:00", "2026-12-08T10:00:00.123",
        "2026-12-08", "2026-12-08 10:00:00Z", "2026-12-08T10:00Z",
        "2026-12-08T10:00:00+1000", "2026-12-08T10:00:00+10",
        "2026-12-08T10:00:00.Z", "2026-13-08T10:00:00Z",
        "2026-02-29T10:00:00Z", "2026-12-08T24:00:00Z",
        "2026-12-08T10:00:60Z", "2026-12-08T10:00:00ZZ", "1765188000", ""}) {
    EXPECT_THROW(parseDateTime(bad), InvalidObject) << bad;
  }
}

TEST(Openadr3Model, ParsesDurations) {
  EXPECT_EQ(parseDuration("PT0S"), 0s);
  EXPECT_EQ(parseDuration("PT1H30M"), 90min);
  EXPECT_EQ(parseDuration("P1D"), 24h);
  EXPECT_EQ(parseDuration("P2W"), 14 * 24h);
  EXPECT_EQ(parseDuration("PT1.0S"), 1s);
  EXPECT_EQ(parseDuration("P1DT2H3M4S"), 24h + 2h + 3min + 4s);
  EXPECT_EQ(parseDuration("PT90M"), 90min);
  EXPECT_EQ(parseDuration("P0Y0M1D"), 24h);
  EXPECT_EQ(parseDuration("PT0005M"), 5min);
  for (const char *bad : {"", "P", "PT", "1H", "PT1H ", "P1H", "PT1D",
                          "P1W1D", "PT1.S", "pt1h"}) {
    EXPECT_THROW(parseDuration(bad), InvalidObject) << bad;
  }
}

TEST(Openadr3Model, RejectsCalendarNegativeAndFractionalDurations) {
  for (const char *bad :
       {"P1Y", "P1M", "P1Y2M", "-PT1H", "-P1D", "PT1.5S", "PT0.001S"}) {
    EXPECT_THROW(parseDuration(bad), InvalidObject) << bad;
  }
  try {
    parseDuration("P1M");
    FAIL();
  } catch (const InvalidObject &error) {
    EXPECT_STREQ(error.what(), "\"P1M\" has years or months, whose length "
                               "depends on the calendar");
  }
}

TEST(Openadr3Model, RejectsDurationsOverTenYears) {
  EXPECT_EQ(parseDuration("P3650D"), maxDuration);
  EXPECT_EQ(parseDuration("PT87600H"), maxDuration);
  for (const char *bad :
       {"P3650DT1S", "P3651D", "P522W", "PT87600H1S", "PT315360001S",
        // Overflows int64 in any unit.
        "P99999999999999999999D", "PT99999999999999999999999S",
        "P99999999999999999999Y"}) {
    EXPECT_THROW(parseDuration(bad), InvalidObject) << bad;
  }
}

TEST(Openadr3Model, ChecksObjectIds) {
  EXPECT_TRUE(isObjectId("event-1"));
  EXPECT_TRUE(isObjectId("A_b-9"));
  EXPECT_TRUE(isObjectId(std::string(128, 'x')));
  EXPECT_FALSE(isObjectId(""));
  EXPECT_FALSE(isObjectId(std::string(129, 'x')));
  EXPECT_FALSE(isObjectId("event 1"));
  EXPECT_FALSE(isObjectId("event/1"));
  EXPECT_FALSE(isObjectId("event.1"));
  EXPECT_FALSE(isObjectId("\xC3\xA9vent"));
}

TEST(Openadr3Model, ParsesEventIgnoringUnknownFieldsAndNulls) {
  const auto raw = json::parse(R"({
    "id": "event-1", "programID": "program-1", "objectType": "EVENT",
    "createdDateTime": "2026-12-01T00:00:00Z",
    "modificationDateTime": "2026-12-02T03:04:05.678Z",
    "eventName": "evening peak", "priority": 2, "futureField": {"x": 1},
    "targets": [{"type": "GROUP", "values": ["g1"]}],
    "reportDescriptors": [
      {"payloadType": "USAGE", "units": "KWH", "aggregate": true},
      {"payloadType": "DEMAND", "readingType": null, "startInterval": 0,
       "numIntervals": 1, "frequency": 1, "repeat": -1, "historical": false,
       "targets": null}],
    "payloadDescriptors": [
      {"objectType": "EVENT_PAYLOAD_DESCRIPTOR", "payloadType": "PRICE",
       "units": "KWH", "currency": "AUD"},
      {"payloadType": "SIMPLE", "units": null}],
    "intervalPeriod": {"start": "2026-12-08T10:00:00Z", "duration": "PT1H",
                       "randomizeStart": "PT5M"},
    "intervals": [
      {"id": 0, "intervalPeriod": null, "extra": true,
       "payloads": [{"type": "SIMPLE", "values": [1]},
                    {"type": "PRICE", "values": [0.25]}]},
      {"id": 7, "intervalPeriod": {"start": "2026-12-08T11:00:00Z"},
       "payloads": []}]
  })");

  const auto parsed = parseEvent(raw);

  EXPECT_EQ(parsed.id, "event-1");
  EXPECT_EQ(parsed.programId, "program-1");
  EXPECT_EQ(parsed.eventName, "evening peak");
  EXPECT_EQ(parsed.priority, 2);
  ASSERT_EQ(parsed.targets.size(), 1u);
  EXPECT_EQ(parsed.targets[0].type, "GROUP");
  EXPECT_EQ(parsed.targets[0].values, json::array({"g1"}));
  ASSERT_EQ(parsed.reportDescriptors.size(), 2u);
  const auto &whole = parsed.reportDescriptors[0];
  EXPECT_EQ(whole.payloadType, "USAGE");
  EXPECT_EQ(whole.units, "KWH");
  EXPECT_EQ(whole.readingType, std::nullopt);
  EXPECT_TRUE(whole.aggregate);
  EXPECT_EQ(whole.startInterval, -1);
  EXPECT_EQ(whole.numIntervals, -1);
  EXPECT_TRUE(whole.historical);
  EXPECT_EQ(whole.frequency, -1);
  EXPECT_EQ(whole.repeat, 1);
  const auto &each = parsed.reportDescriptors[1];
  EXPECT_EQ(each.readingType, std::nullopt);
  EXPECT_EQ(each.startInterval, 0);
  EXPECT_EQ(each.numIntervals, 1);
  EXPECT_EQ(each.frequency, 1);
  EXPECT_EQ(each.repeat, -1);
  EXPECT_FALSE(each.historical);
  EXPECT_TRUE(each.targets.empty());
  ASSERT_EQ(parsed.payloadDescriptors.size(), 2u);
  EXPECT_EQ(parsed.payloadDescriptors[0].payloadType, "PRICE");
  EXPECT_EQ(parsed.payloadDescriptors[0].currency, "AUD");
  EXPECT_FALSE(parsed.payloadDescriptors[0].reportOnly);
  EXPECT_EQ(parsed.payloadDescriptors[1].units, std::nullopt);
  ASSERT_TRUE(parsed.period);
  EXPECT_EQ(parsed.period->start, tenAm);
  EXPECT_EQ(parsed.period->duration, 1h);
  EXPECT_EQ(parsed.period->randomizeStart, 5min);
  ASSERT_EQ(parsed.intervals.size(), 2u);
  EXPECT_EQ(parsed.intervals[0].id, 0);
  EXPECT_FALSE(parsed.intervals[0].period);
  ASSERT_EQ(parsed.intervals[0].payloads.size(), 2u);
  EXPECT_EQ(parsed.intervals[0].payloads[1].type, "PRICE");
  EXPECT_EQ(parsed.intervals[0].payloads[1].values, json::array({0.25}));
  EXPECT_EQ(parsed.intervals[1].id, 7);
  ASSERT_TRUE(parsed.intervals[1].period);
  EXPECT_EQ(parsed.intervals[1].period->start, tenAm + 1h);
  EXPECT_EQ(parsed.intervals[1].period->duration, std::nullopt);
  EXPECT_TRUE(parsed.intervals[1].payloads.empty());
  EXPECT_EQ(parsed.modifiedAt,
            Timestamp{std::chrono::sys_days{std::chrono::year{2026} /
                                            std::chrono::December / 2} +
                      3h + 4min + 5s});
  EXPECT_EQ(parsed.raw, raw);

  // The optional members may all be null or absent, and an empty list of
  // intervals is for normalisation to refuse.
  const auto bare = parseEvent(json::parse(R"({
    "id": "e", "programID": "p", "objectType": null, "eventName": null,
    "priority": null, "targets": null, "reportDescriptors": null,
    "payloadDescriptors": null, "intervalPeriod": null,
    "modificationDateTime": "yesterday", "intervals": []})"));
  EXPECT_EQ(bare.eventName, std::nullopt);
  EXPECT_EQ(bare.priority, std::nullopt);
  EXPECT_TRUE(bare.targets.empty());
  EXPECT_TRUE(bare.reportDescriptors.empty());
  EXPECT_FALSE(bare.period);
  EXPECT_TRUE(bare.intervals.empty());
  // modificationDateTime is only informational.
  EXPECT_EQ(bare.modifiedAt, std::nullopt);
}

TEST(Openadr3Model, RejectsEventWithWrongTypes) {
  const auto with = [](const std::string &pointer, json value) {
    auto changed = event();
    changed[json::json_pointer(pointer)] = std::move(value);
    return changed;
  };
  const auto without = [](const std::string &name) {
    auto changed = event();
    changed.erase(name);
    return changed;
  };

  EXPECT_EQ(invalidReason(with("/intervals/0/payloads", "SIMPLE")),
            "interval 0: payloads is not an array");
  EXPECT_EQ(invalidReason(with("/intervals/0/id", true)),
            "interval 0: id is not an integer");
  EXPECT_EQ(invalidReason(with("/intervals/0/id", 1.5)),
            "interval 0: id is not an integer");
  EXPECT_EQ(invalidReason(with("/intervals/0/id", 4294967296LL)),
            "interval 0: id is out of range");
  EXPECT_EQ(invalidReason(with("/intervals/0/id", nullptr)),
            "interval 0: id is missing");
  EXPECT_EQ(invalidReason(with("/priority", 1.5)),
            "priority is not an integer");
  EXPECT_EQ(invalidReason(with("/priority", true)),
            "priority is not an integer");
  EXPECT_EQ(invalidReason(with("/priority", -1)), "priority is negative");
  EXPECT_EQ(invalidReason(with("/eventName", 7)), "eventName is not a string");
  EXPECT_EQ(invalidReason(with("/targets", json::object())),
            "targets is not an array");
  EXPECT_EQ(invalidReason(with("/targets",
                               json::parse(R"([{"type": "GROUP"}])"))),
            "targets 0: values is missing");
  EXPECT_EQ(invalidReason(with("/intervalPeriod/start", "10:00:00")),
            "intervalPeriod: start: \"10:00:00\" is not an RFC 3339 date and "
            "time with a zone");
  EXPECT_EQ(invalidReason(with("/intervalPeriod/duration", "P1M")),
            "intervalPeriod: duration: \"P1M\" has years or months, whose "
            "length depends on the calendar");
  EXPECT_EQ(invalidReason(with("/intervalPeriod/duration", "P3651D")),
            "intervalPeriod: duration: \"P3651D\" is longer than 10 years");
  EXPECT_EQ(invalidReason(with("/intervals/0/payloads/0/values", 1)),
            "interval 0: payload 0: values is not an array");
  EXPECT_EQ(invalidReason(with("/reportDescriptors", json::parse(R"(
                [{"payloadType": "USAGE", "aggregate": 1}])"))),
            "reportDescriptors 0: aggregate is not a boolean");
  EXPECT_EQ(invalidReason(with("/id", "event/1")),
            "id \"event/1\" is not an objectID");
  EXPECT_EQ(invalidReason(with("/programID", 1)), "programID is not a string");
  EXPECT_EQ(invalidReason(without("id")), "id is missing");
  EXPECT_EQ(invalidReason(without("programID")), "programID is missing");
  EXPECT_EQ(invalidReason(without("intervals")), "intervals is missing");
  EXPECT_EQ(invalidReason(json::array()), "the event is not an object");
}

TEST(Openadr3Model, RejectsWrongObjectType) {
  auto wrong = event();
  wrong["objectType"] = "PROGRAM";
  EXPECT_EQ(invalidReason(wrong), "objectType is \"PROGRAM\", not EVENT");

  EXPECT_THROW(parseProgram(json::parse(R"(
                   {"id": "p", "programName": "n", "objectType": "EVENT"})")),
               InvalidObject);
  EXPECT_THROW(parseVen(json::parse(
                   R"({"id": "v", "venName": "n", "objectType": "PROGRAM"})")),
               InvalidObject);
  EXPECT_THROW(parseProgram(json::parse(R"({
    "id": "p", "programName": "n",
    "payloadDescriptors": [{"objectType": "VEN", "payloadType": "PRICE"}]})")),
               InvalidObject);

  const auto ven = parseVen(json::parse(R"({
    "id": "ven-1", "venName": "site-1", "objectType": "VEN",
    "targets": [{"type": "GROUP", "values": ["g1"]}], "attributes": null})"));
  EXPECT_EQ(ven.id, "ven-1");
  EXPECT_EQ(ven.venName, "site-1");
  ASSERT_EQ(ven.targets.size(), 1u);
  EXPECT_EQ(ven.targets[0].type, "GROUP");
  EXPECT_THROW(parseVen(json::parse(R"({"id": "ven-1"})")), InvalidObject);
}

TEST(Openadr3Model, ParsesProgramDescriptorsWithAndWithoutObjectType) {
  const auto raw = json::parse(R"({
    "id": "program-1", "programName": "ResTOU", "objectType": "PROGRAM",
    "intervalPeriod": {"start": "not read", "duration": "P1M"},
    "payloadDescriptors": [
      {"objectType": "EVENT_PAYLOAD_DESCRIPTOR", "payloadType": "PRICE",
       "units": "KWH", "currency": "USD"},
      {"objectType": "REPORT_PAYLOAD_DESCRIPTOR", "payloadType": "USAGE",
       "readingType": "DIRECT_READ", "units": "KWH"},
      {"payloadType": "IMPORT_CAPACITY_LIMIT", "units": "KW"}]})");

  const auto program = parseProgram(raw);

  EXPECT_EQ(program.id, "program-1");
  EXPECT_EQ(program.programName, "ResTOU");
  ASSERT_EQ(program.payloadDescriptors.size(), 3u);
  EXPECT_EQ(program.payloadDescriptors[0].payloadType, "PRICE");
  EXPECT_EQ(program.payloadDescriptors[0].units, "KWH");
  EXPECT_EQ(program.payloadDescriptors[0].currency, "USD");
  EXPECT_FALSE(program.payloadDescriptors[0].reportOnly);
  EXPECT_EQ(program.payloadDescriptors[1].payloadType, "USAGE");
  EXPECT_TRUE(program.payloadDescriptors[1].reportOnly);
  EXPECT_EQ(program.payloadDescriptors[2].payloadType,
            "IMPORT_CAPACITY_LIMIT");
  EXPECT_FALSE(program.payloadDescriptors[2].reportOnly);
  EXPECT_EQ(program.raw, raw);

  const auto bare = parseProgram(
      json::parse(R"({"id": "p", "programName": "n",
                      "payloadDescriptors": null})"));
  EXPECT_TRUE(bare.payloadDescriptors.empty());
  EXPECT_THROW(parseProgram(json::parse(R"({"id": "p"})")), InvalidObject);
  EXPECT_THROW(parseProgram(json::parse(R"({
    "id": "p", "programName": "n", "payloadDescriptors": [{"units": "KW"}]})")),
               InvalidObject);
}

TEST(Openadr3Model, FormatsDurations) {
  EXPECT_EQ(formatDuration(0s), "PT0S");
  EXPECT_EQ(formatDuration(90min), "PT1H30M");
  EXPECT_EQ(formatDuration(26h), "P1DT2H");
  EXPECT_EQ(formatDuration(24h), "P1D");
  EXPECT_EQ(formatDuration(5min), "PT5M");
  EXPECT_EQ(formatDuration(3661s), "PT1H1M1S");
  EXPECT_EQ(formatDuration(maxDuration), "P3650D");
  for (const auto duration : {0s, 59s, 3600s, 90061s, 1209600s}) {
    EXPECT_EQ(parseDuration(formatDuration(duration)), duration);
  }
}
