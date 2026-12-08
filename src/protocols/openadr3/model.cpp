#include "protocols/openadr3/model.hpp"

#include <cctype>
#include <cstdint>
#include <limits>
#include <regex>

namespace grid_services::openadr3 {

namespace {

using json = nlohmann::json;

// Text from the VTN, quoted for a message and cut short if long.
std::string inQuotes(const std::string &text) {
  constexpr std::size_t longest = 64;
  if (text.size() <= longest) {
    return "\"" + text + "\"";
  }
  return "\"" + text.substr(0, longest) + "...\"";
}

// The number in `text`'s `count` digits from `at`, or -1 when they are not
// all digits.
int digits(const std::string &text, std::size_t at, std::size_t count) {
  if (at + count > text.size()) {
    return -1;
  }
  int value = 0;
  for (std::size_t i = at; i < at + count; ++i) {
    if (!std::isdigit(static_cast<unsigned char>(text[i]))) {
      return -1;
    }
    value = value * 10 + (text[i] - '0');
  }
  return value;
}

bool charAt(const std::string &text, std::size_t at, char expected) {
  return at < text.size() && text[at] == expected;
}

// The value of a duration's digits, refusing any that would make it longer
// than maxDuration whatever its unit.
std::int64_t durationPart(const std::string &text, const std::string &part) {
  const auto first = part.find_first_not_of('0');
  if (first == std::string::npos) {
    return 0;
  }
  if (part.size() - first > 12) {
    throw InvalidObject(inQuotes(text) + " is longer than 10 years");
  }
  return std::stoll(part.substr(first));
}

// The member, or null when it is absent or null.
const json *member(const json &object, const char *name) {
  const auto found = object.find(name);
  if (found == object.end() || found->is_null()) {
    return nullptr;
  }
  return &*found;
}

std::optional<std::string> optionalString(const json &object, const char *name,
                                          const std::string &where) {
  const auto *value = member(object, name);
  if (value == nullptr) {
    return std::nullopt;
  }
  if (!value->is_string()) {
    throw InvalidObject(where + name + " is not a string");
  }
  return value->get<std::string>();
}

std::string requiredString(const json &object, const char *name,
                           const std::string &where) {
  auto value = optionalString(object, name, where);
  if (!value || value->empty()) {
    throw InvalidObject(where + name + " is missing");
  }
  return *value;
}

std::string requiredId(const json &object, const char *name,
                       const std::string &where) {
  auto value = requiredString(object, name, where);
  if (!isObjectId(value)) {
    throw InvalidObject(where + name + " " + inQuotes(value) +
                        " is not an objectID");
  }
  return value;
}

// An int32, which a boolean or a number with a fraction is not.
std::optional<int> optionalInt(const json &object, const char *name,
                               const std::string &where) {
  const auto *value = member(object, name);
  if (value == nullptr) {
    return std::nullopt;
  }
  if (!value->is_number_integer()) {
    throw InvalidObject(where + name + " is not an integer");
  }
  if (value->is_number_unsigned()) {
    if (value->get<std::uint64_t>() >
        static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
      throw InvalidObject(where + name + " is out of range");
    }
  } else {
    const auto number = value->get<std::int64_t>();
    if (number < std::numeric_limits<int>::min() ||
        number > std::numeric_limits<int>::max()) {
      throw InvalidObject(where + name + " is out of range");
    }
  }
  return value->get<int>();
}

std::optional<bool> optionalBool(const json &object, const char *name,
                                 const std::string &where) {
  const auto *value = member(object, name);
  if (value == nullptr) {
    return std::nullopt;
  }
  if (!value->is_boolean()) {
    throw InvalidObject(where + name + " is not a boolean");
  }
  return value->get<bool>();
}

// The member's array, or null when it is absent or null.
const json *optionalArray(const json &object, const char *name,
                          const std::string &where) {
  const auto *value = member(object, name);
  if (value != nullptr && !value->is_array()) {
    throw InvalidObject(where + name + " is not an array");
  }
  return value;
}

void requireObject(const json &value, const std::string &what) {
  if (!value.is_object()) {
    throw InvalidObject(what + " is not an object");
  }
}

void checkObjectType(const json &object, const std::string &expected,
                     const std::string &where) {
  const auto objectType = optionalString(object, "objectType", where);
  if (objectType && *objectType != expected) {
    throw InvalidObject(where + "objectType is " + inQuotes(*objectType) +
                        ", not " + expected);
  }
}

std::optional<Millis> optionalDateTime(const json &object, const char *name,
                                       const std::string &where) {
  const auto text = optionalString(object, name, where);
  if (!text) {
    return std::nullopt;
  }
  try {
    return parseDateTime(*text);
  } catch (const InvalidObject &error) {
    throw InvalidObject(where + name + ": " + error.what());
  }
}

std::optional<std::chrono::seconds>
optionalDuration(const json &object, const char *name,
                 const std::string &where) {
  const auto text = optionalString(object, name, where);
  if (!text) {
    return std::nullopt;
  }
  try {
    return parseDuration(*text);
  } catch (const InvalidObject &error) {
    throw InvalidObject(where + name + ": " + error.what());
  }
}

ValuesMap parseValuesMap(const json &value, const std::string &what) {
  requireObject(value, what);
  const auto where = what + ": ";
  ValuesMap map;
  map.type = requiredString(value, "type", where);
  const auto *values = optionalArray(value, "values", where);
  if (values == nullptr) {
    throw InvalidObject(where + "values is missing");
  }
  map.values = *values;
  return map;
}

std::vector<ValuesMap> parseValuesMaps(const json &object, const char *name,
                                       const std::string &where) {
  std::vector<ValuesMap> maps;
  if (const auto *array = optionalArray(object, name, where)) {
    for (std::size_t i = 0; i < array->size(); ++i) {
      maps.push_back(parseValuesMap(
          (*array)[i], where + name + " " + std::to_string(i)));
    }
  }
  return maps;
}

std::optional<IntervalPeriod> parseIntervalPeriod(const json &object,
                                                  const std::string &where) {
  const auto *value = member(object, "intervalPeriod");
  if (value == nullptr) {
    return std::nullopt;
  }
  const auto inner = where + "intervalPeriod: ";
  if (!value->is_object()) {
    throw InvalidObject(where + "intervalPeriod is not an object");
  }
  const auto start = optionalDateTime(*value, "start", inner);
  if (!start) {
    throw InvalidObject(inner + "start is missing");
  }
  return IntervalPeriod{*start, optionalDuration(*value, "duration", inner),
                        optionalDuration(*value, "randomizeStart", inner)};
}

std::vector<PayloadDescriptor>
parsePayloadDescriptors(const json &object, const std::string &where) {
  std::vector<PayloadDescriptor> descriptors;
  const auto *array = optionalArray(object, "payloadDescriptors", where);
  if (array == nullptr) {
    return descriptors;
  }
  for (std::size_t i = 0; i < array->size(); ++i) {
    const auto what = where + "payloadDescriptors " + std::to_string(i);
    const auto &value = (*array)[i];
    requireObject(value, what);
    const auto inner = what + ": ";
    PayloadDescriptor descriptor;
    const auto objectType = optionalString(value, "objectType", inner);
    if (objectType == "REPORT_PAYLOAD_DESCRIPTOR") {
      descriptor.reportOnly = true;
    } else if (objectType && *objectType != "EVENT_PAYLOAD_DESCRIPTOR") {
      throw InvalidObject(inner + "objectType is " + inQuotes(*objectType) +
                          ", not a payload descriptor");
    }
    descriptor.payloadType = requiredString(value, "payloadType", inner);
    descriptor.units = optionalString(value, "units", inner);
    descriptor.currency = optionalString(value, "currency", inner);
    descriptors.push_back(std::move(descriptor));
  }
  return descriptors;
}

ReportDescriptor parseReportDescriptor(const json &value,
                                       const std::string &what) {
  requireObject(value, what);
  const auto where = what + ": ";
  ReportDescriptor descriptor;
  descriptor.payloadType = requiredString(value, "payloadType", where);
  descriptor.readingType = optionalString(value, "readingType", where);
  descriptor.units = optionalString(value, "units", where);
  descriptor.targets = parseValuesMaps(value, "targets", where);
  descriptor.aggregate =
      optionalBool(value, "aggregate", where).value_or(false);
  descriptor.startInterval =
      optionalInt(value, "startInterval", where).value_or(-1);
  descriptor.numIntervals =
      optionalInt(value, "numIntervals", where).value_or(-1);
  descriptor.historical =
      optionalBool(value, "historical", where).value_or(true);
  descriptor.frequency = optionalInt(value, "frequency", where).value_or(-1);
  descriptor.repeat = optionalInt(value, "repeat", where).value_or(1);
  return descriptor;
}

Interval parseInterval(const json &value, const std::string &what) {
  requireObject(value, what);
  const auto where = what + ": ";
  Interval interval;
  const auto id = optionalInt(value, "id", where);
  if (!id) {
    throw InvalidObject(where + "id is missing");
  }
  interval.id = *id;
  interval.period = parseIntervalPeriod(value, where);
  const auto *payloads = optionalArray(value, "payloads", where);
  if (payloads == nullptr) {
    throw InvalidObject(where + "payloads is missing");
  }
  for (std::size_t i = 0; i < payloads->size(); ++i) {
    interval.payloads.push_back(
        parseValuesMap((*payloads)[i], where + "payload " + std::to_string(i)));
  }
  return interval;
}

} // namespace

Millis parseDateTime(const std::string &text) {
  const auto invalid = [&] {
    return InvalidObject(inQuotes(text) +
                         " is not an RFC 3339 date and time with a zone");
  };
  // 2026-12-08T10:00:00
  const int year = digits(text, 0, 4);
  const int month = digits(text, 5, 2);
  const int day = digits(text, 8, 2);
  const int hour = digits(text, 11, 2);
  const int minute = digits(text, 14, 2);
  const int second = digits(text, 17, 2);
  if (year < 0 || month < 0 || day < 0 || hour < 0 || minute < 0 ||
      second < 0 || !charAt(text, 4, '-') || !charAt(text, 7, '-') ||
      !(charAt(text, 10, 'T') || charAt(text, 10, 't')) ||
      !charAt(text, 13, ':') || !charAt(text, 16, ':')) {
    throw invalid();
  }
  const std::chrono::year_month_day date{
      std::chrono::year(year), std::chrono::month(static_cast<unsigned>(month)),
      std::chrono::day(static_cast<unsigned>(day))};
  // A leap second (60) is not accepted.
  if (!date.ok() || hour > 23 || minute > 59 || second > 59) {
    throw invalid();
  }

  std::size_t at = 19;
  int milliseconds = 0;
  if (charAt(text, at, '.')) {
    ++at;
    const auto first = at;
    while (at < text.size() &&
           std::isdigit(static_cast<unsigned char>(text[at]))) {
      if (at - first < 3) {
        milliseconds = milliseconds * 10 + (text[at] - '0');
      }
      ++at;
    }
    if (at == first) {
      throw invalid();
    }
    for (auto places = at - first; places < 3; ++places) {
      milliseconds *= 10;
    }
  }

  std::chrono::minutes offset{0};
  if (at + 1 == text.size() && (text[at] == 'Z' || text[at] == 'z')) {
    // UTC.
  } else if (at + 6 == text.size() && (text[at] == '+' || text[at] == '-')) {
    const int offsetHours = digits(text, at + 1, 2);
    const int offsetMinutes = digits(text, at + 4, 2);
    if (offsetHours < 0 || offsetMinutes < 0 || !charAt(text, at + 3, ':') ||
        offsetHours > 23 || offsetMinutes > 59) {
      throw invalid();
    }
    offset = std::chrono::hours(offsetHours) +
             std::chrono::minutes(offsetMinutes);
    if (text[at] == '-') {
      offset = -offset;
    }
  } else {
    throw invalid();
  }

  return Millis(std::chrono::sys_days(date)) + std::chrono::hours(hour) +
         std::chrono::minutes(minute) + std::chrono::seconds(second) +
         std::chrono::milliseconds(milliseconds) - offset;
}

std::chrono::seconds parseDuration(const std::string &text) {
  // The schema's pattern for a duration.
  static const std::regex pattern(
      R"(^(-?)P(?=\d|T\d)(?:(\d+)Y)?(?:(\d+)M)?(?:(\d+)([DW]))?)"
      R"((?:T(?:(\d+)H)?(?:(\d+)M)?(?:(\d+(?:\.\d+)?)S)?)?$)");
  constexpr std::size_t longest = 128;
  std::smatch match;
  if (text.size() > longest || !std::regex_match(text, match, pattern)) {
    throw InvalidObject(inQuotes(text) + " is not an ISO 8601 duration");
  }
  if (match[1].length() > 0) {
    throw InvalidObject(inQuotes(text) + " is negative");
  }
  if (durationPart(text, match[2].str()) != 0 ||
      durationPart(text, match[3].str()) != 0) {
    throw InvalidObject(inQuotes(text) +
                        " has years or months, whose length depends on the "
                        "calendar");
  }
  auto seconds = match[8].str();
  if (const auto point = seconds.find('.'); point != std::string::npos) {
    if (seconds.find_first_not_of('0', point + 1) != std::string::npos) {
      throw InvalidObject(inQuotes(text) + " has a fraction of a second");
    }
    seconds.resize(point);
  }

  const std::int64_t days = durationPart(text, match[4].str());
  const std::int64_t total =
      days * (match[5].str() == "W" ? 7 * 86400 : 86400) +
      durationPart(text, match[6].str()) * 3600 +
      durationPart(text, match[7].str()) * 60 + durationPart(text, seconds);
  if (total > maxDuration.count()) {
    throw InvalidObject(inQuotes(text) + " is longer than 10 years");
  }
  return std::chrono::seconds(total);
}

std::string formatDuration(std::chrono::seconds duration) {
  if (duration.count() < 0) {
    return "-" + formatDuration(-duration);
  }
  auto rest = duration.count();
  if (rest == 0) {
    return "PT0S";
  }
  const auto days = rest / 86400;
  rest %= 86400;
  std::string text = "P";
  if (days > 0) {
    text += std::to_string(days) + "D";
  }
  if (rest > 0) {
    text += "T";
    if (rest >= 3600) {
      text += std::to_string(rest / 3600) + "H";
    }
    if (rest % 3600 >= 60) {
      text += std::to_string(rest % 3600 / 60) + "M";
    }
    if (rest % 60 > 0) {
      text += std::to_string(rest % 60) + "S";
    }
  }
  return text;
}

bool isObjectId(const std::string &text) {
  if (text.empty() || text.size() > 128) {
    return false;
  }
  for (const char c : text) {
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') {
      return false;
    }
  }
  return true;
}

Event parseEvent(const json &value) {
  requireObject(value, "the event");
  const std::string where;
  checkObjectType(value, "EVENT", where);
  Event event;
  event.id = requiredId(value, "id", where);
  event.programId = requiredId(value, "programID", where);
  event.eventName = optionalString(value, "eventName", where);
  event.priority = optionalInt(value, "priority", where);
  if (event.priority && *event.priority < 0) {
    throw InvalidObject("priority is negative");
  }
  event.targets = parseValuesMaps(value, "targets", where);
  if (const auto *descriptors =
          optionalArray(value, "reportDescriptors", where)) {
    for (std::size_t i = 0; i < descriptors->size(); ++i) {
      event.reportDescriptors.push_back(parseReportDescriptor(
          (*descriptors)[i], "reportDescriptors " + std::to_string(i)));
    }
  }
  event.payloadDescriptors = parsePayloadDescriptors(value, where);
  event.period = parseIntervalPeriod(value, where);
  const auto *intervals = optionalArray(value, "intervals", where);
  if (intervals == nullptr) {
    throw InvalidObject("intervals is missing");
  }
  for (std::size_t i = 0; i < intervals->size(); ++i) {
    event.intervals.push_back(
        parseInterval((*intervals)[i], "interval " + std::to_string(i)));
  }
  // Informational, so read leniently.
  if (const auto *modified = member(value, "modificationDateTime");
      modified != nullptr && modified->is_string()) {
    try {
      event.modifiedAt = std::chrono::floor<std::chrono::seconds>(
          parseDateTime(modified->get<std::string>()));
    } catch (const InvalidObject &) {
      event.modifiedAt = std::nullopt;
    }
  }
  event.raw = value;
  return event;
}

Program parseProgram(const json &value) {
  requireObject(value, "the program");
  const std::string where;
  checkObjectType(value, "PROGRAM", where);
  Program program;
  program.id = requiredId(value, "id", where);
  program.programName = requiredString(value, "programName", where);
  program.payloadDescriptors = parsePayloadDescriptors(value, where);
  program.raw = value;
  return program;
}

Ven parseVen(const json &value) {
  requireObject(value, "the VEN");
  const std::string where;
  checkObjectType(value, "VEN", where);
  Ven ven;
  ven.id = requiredId(value, "id", where);
  ven.venName = requiredString(value, "venName", where);
  ven.targets = parseValuesMaps(value, "targets", where);
  return ven;
}

} // namespace grid_services::openadr3
