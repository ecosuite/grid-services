#pragma once

#include <chrono>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/types.hpp"

namespace grid_services::openadr3 {

// An object from the VTN that does not follow the OpenADR 3 schema, or uses
// it in a way this worker does not support. The message says where and why.
class InvalidObject : public std::invalid_argument {
public:
  using std::invalid_argument::invalid_argument;
};

using Millis = std::chrono::sys_time<std::chrono::milliseconds>;

// The longest duration, and event, the worker accepts. It keeps every count
// of seconds within an int.
inline constexpr std::chrono::seconds maxDuration{3650LL * 86400};

// An RFC 3339 date and time: a date, 'T' (or 't'), a time with an optional
// fraction of any length, truncated to milliseconds, then 'Z' (or 'z') or an
// offset "+hh:mm" / "-hh:mm". Throws InvalidObject for anything else,
// including a time without a zone.
Millis parseDateTime(const std::string &text);

// An ISO 8601 duration, as the OpenADR 3 schema's pattern allows. Throws
// InvalidObject for a duration that does not match it, and for the ones the
// worker does not support: negative ones, those with years or months (whose
// length depends on the calendar), those with a fraction of a second, and
// those longer than maxDuration. A week is 7 days and a day 86400 s.
std::chrono::seconds parseDuration(const std::string &text);

// The duration in ISO 8601: "PT0S", "PT1H30M", "P1DT2H".
std::string formatDuration(std::chrono::seconds duration);

// True for an id the VTN may assign: 1 to 128 letters, digits, '_' or '-'.
bool isObjectId(const std::string &text);

// A type and its values, as in targets and payloads.
struct ValuesMap {
  std::string type;
  // An array of numbers, strings, booleans or points.
  nlohmann::json values = nlohmann::json::array();
};

struct IntervalPeriod {
  Millis start;
  std::optional<std::chrono::seconds> duration;
  std::optional<std::chrono::seconds> randomizeStart;
};

struct Interval {
  int id = 0;
  std::optional<IntervalPeriod> period;
  std::vector<ValuesMap> payloads;
};

struct PayloadDescriptor {
  std::string payloadType;
  std::optional<std::string> units;
  std::optional<std::string> currency;
  // Its objectType is REPORT_PAYLOAD_DESCRIPTOR: it describes a report, not
  // an event's values.
  bool reportOnly = false;
};

// What an event asks to be reported, with the schema's defaults.
struct ReportDescriptor {
  std::string payloadType;
  std::optional<std::string> readingType;
  std::optional<std::string> units;
  std::vector<ValuesMap> targets;
  bool aggregate = false;
  int startInterval = -1;
  int numIntervals = -1;
  bool historical = true;
  int frequency = -1;
  int repeat = 1;
};

struct Event {
  std::string id;
  std::string programId;
  std::optional<std::string> eventName;
  std::optional<int> priority;
  std::vector<ValuesMap> targets;
  std::vector<ReportDescriptor> reportDescriptors;
  std::vector<PayloadDescriptor> payloadDescriptors;
  std::optional<IntervalPeriod> period;
  std::vector<Interval> intervals;
  // The VTN's modificationDateTime; null when it gives none, or none that is
  // RFC 3339. Informational only.
  std::optional<Timestamp> modifiedAt;
  // The event as the VTN sent it.
  nlohmann::json raw;
};

// A program. Its intervalPeriod is not read: it is never a default for its
// events' intervals.
struct Program {
  std::string id;
  std::string programName;
  std::vector<PayloadDescriptor> payloadDescriptors;
  nlohmann::json raw;
};

struct Ven {
  std::string id;
  std::string venName;
  std::vector<ValuesMap> targets;
};

// Read objects the VTN sent. A member that is null is treated as absent, and
// members the worker does not read are ignored. Throws InvalidObject, saying
// where, for a member of the wrong type, a missing required member, an
// objectType other than the expected one, an id that is not an objectID, or
// a time or duration that is invalid or not supported, such as
// "interval 2: payloads is not an array".
Event parseEvent(const nlohmann::json &json);
Program parseProgram(const nlohmann::json &json);
Ven parseVen(const nlohmann::json &json);

} // namespace grid_services::openadr3
