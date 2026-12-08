#include "protocols/openadr3/normalize.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>

#include <sodium.h>

namespace grid_services::openadr3 {

namespace {

using json = nlohmann::json;
using std::chrono::seconds;

// The value without object members that are null, at any depth.
json withoutNulls(const json &value) {
  if (value.is_object()) {
    json kept = json::object();
    for (const auto &[name, member] : value.items()) {
      if (!member.is_null()) {
        kept[name] = withoutNulls(member);
      }
    }
    return kept;
  }
  if (value.is_array()) {
    json kept = json::array();
    for (const auto &element : value) {
      kept.push_back(withoutNulls(element));
    }
    return kept;
  }
  return value;
}

bool nonEmptyArray(const json &object, const char *name) {
  const auto found = object.find(name);
  return found != object.end() && found->is_array() && !found->empty();
}

// Whether the event, or one of its report descriptors, has targets.
bool hasTargets(const json &event) {
  if (nonEmptyArray(event, "targets")) {
    return true;
  }
  const auto descriptors = event.find("reportDescriptors");
  if (descriptors == event.end() || !descriptors->is_array()) {
    return false;
  }
  return std::any_of(descriptors->begin(), descriptors->end(),
                     [](const json &descriptor) {
                       return descriptor.is_object() &&
                              nonEmptyArray(descriptor, "targets");
                     });
}

std::string sha256Hex(const std::string &text) {
  std::array<unsigned char, crypto_hash_sha256_BYTES> digest{};
  crypto_hash_sha256(digest.data(),
                     reinterpret_cast<const unsigned char *>(text.data()),
                     text.size());
  static const char *const hex = "0123456789abcdef";
  std::string out;
  out.reserve(digest.size() * 2);
  for (const auto byte : digest) {
    out += hex[byte >> 4];
    out += hex[byte & 0x0F];
  }
  return out;
}

// How each payload type the worker supports becomes a signal.
struct PayloadRule {
  enum class Values { Level, Any, NonNegative };

  const char *type;
  const char *signalName;
  const char *signalType;
  // The units its descriptor must give, if any.
  const char *units;
  // Whether its descriptor must give a currency.
  bool currency;
  Values values;
  // What a value is multiplied by: kW to W.
  double factor;
};

const std::array<PayloadRule, 6> payloadRules = {{
    {"SIMPLE", "SIMPLE", "level", nullptr, false, PayloadRule::Values::Level,
     1},
    {"PRICE", "PRICE", "price", "KWH", true, PayloadRule::Values::Any, 1},
    {"EXPORT_PRICE", "EXPORT_PRICE", "price", "KWH", true,
     PayloadRule::Values::Any, 1},
    {"IMPORT_CAPACITY_LIMIT", "import", "limit", "KW", false,
     PayloadRule::Values::NonNegative, 1000},
    {"EXPORT_CAPACITY_LIMIT", "export", "limit", "KW", false,
     PayloadRule::Values::NonNegative, 1000},
    {"DISPATCH_SETPOINT", "DISPATCH_SETPOINT", "setpoint", "KW", false,
     PayloadRule::Values::Any, 1000},
}};

const PayloadRule *ruleFor(const std::string &type) {
  for (const auto &rule : payloadRules) {
    if (type == rule.type) {
      return &rule;
    }
  }
  return nullptr;
}

// The event's descriptor for an event payload type, or else the
// program's.
const PayloadDescriptor *descriptorFor(const Event &event,
                                       const Program &program,
                                       const std::string &type) {
  for (const auto *descriptors :
       {&event.payloadDescriptors, &program.payloadDescriptors}) {
    for (const auto &descriptor : *descriptors) {
      if (!descriptor.reportOnly && descriptor.payloadType == type) {
        return &descriptor;
      }
    }
  }
  return nullptr;
}

// Why the descriptor does not let the worker read the type, if it does not.
std::optional<std::string> unitsProblem(const PayloadRule &rule,
                                        const PayloadDescriptor *descriptor) {
  if (rule.units != nullptr) {
    if (descriptor == nullptr || !descriptor->units) {
      return std::string(rule.type) + " gives no units; it is read only in " +
             rule.units;
    }
    if (*descriptor->units != rule.units) {
      return std::string(rule.type) + " is in " + *descriptor->units +
             "; it is read only in " + rule.units;
    }
  }
  if (rule.currency &&
      (descriptor == nullptr || !descriptor->currency ||
       descriptor->currency->empty())) {
    return std::string(rule.type) + " gives no currency";
  }
  return std::nullopt;
}

// The payload's one value, or why it has none the worker can use.
std::variant<double, std::string> payloadValue(const PayloadRule &rule,
                                               const ValuesMap &payload) {
  if (payload.values.size() != 1) {
    return "it has " + std::to_string(payload.values.size()) +
           " values, not one";
  }
  const auto &value = payload.values[0];
  if (!value.is_number()) {
    return value.dump() + " is not a number";
  }
  const auto number = value.get<double>();
  switch (rule.values) {
  case PayloadRule::Values::Level:
    if (number != std::floor(number) || number < 0 || number > 3) {
      return "level " + value.dump() + " is not 0, 1, 2 or 3";
    }
    break;
  case PayloadRule::Values::NonNegative:
    if (number < 0) {
      return "limit " + value.dump() + " is negative";
    }
    break;
  case PayloadRule::Values::Any:
    break;
  }
  return number * rule.factor;
}

struct Timing {
  std::vector<ResolvedInterval> intervals;
  Timestamp startAt{};
  // Zero when open-ended.
  int durationSeconds = 0;
  int startAfterSeconds = 0;
  // Null when open-ended; includes the randomisation window.
  std::optional<Timestamp> endsAt;
};

// Places the intervals in time (assumption A6 in the README).
std::variant<Timing, Refusal> resolveTiming(const Event &event) {
  const auto count = event.intervals.size();
  if (count == 0) {
    return Refusal{"the event has no intervals"};
  }
  std::size_t withPeriod = 0;
  for (std::size_t i = 0; i < count; ++i) {
    if (event.intervals[i].period) {
      ++withPeriod;
    } else if (!event.period) {
      return Refusal{"interval " + std::to_string(i) +
                     " has no intervalPeriod and the event has none"};
    }
  }
  if (withPeriod > 0 && withPeriod < count) {
    return Refusal{"some intervals have their own intervalPeriod and others "
                   "do not"};
  }

  const seconds eventDuration =
      event.period ? event.period->duration.value_or(seconds(0)) : seconds(0);
  const std::int64_t randomize =
      event.period ? event.period->randomizeStart.value_or(seconds(0)).count()
                   : 0;
  std::vector<Millis> starts;
  std::vector<std::int64_t> durations;
  std::int64_t total = 0;
  bool tooLong = false;
  if (withPeriod == 0) {
    // Every interval lasts the event's duration, from the event's start.
    if (count > 1 && eventDuration.count() == 0) {
      return Refusal{"the event's intervals have no duration"};
    }
    const auto each = eventDuration.count();
    if (each > 0 && static_cast<std::int64_t>(count) > maxDuration.count() /
                                                           each) {
      tooLong = true;
    } else {
      for (std::size_t i = 0; i < count; ++i) {
        starts.push_back(event.period->start +
                         seconds(each * static_cast<std::int64_t>(i)));
        durations.push_back(each);
        total += each;
      }
    }
  } else {
    for (const auto &interval : event.intervals) {
      starts.push_back(interval.period->start);
      durations.push_back(
          interval.period->duration.value_or(eventDuration).count());
      total += durations.back();
    }
  }

  if (!tooLong) {
    for (std::size_t i = 0; i + 1 < count; ++i) {
      if (durations[i] == 0) {
        return Refusal{"interval " + std::to_string(i) +
                       " is open-ended but is not the last"};
      }
    }
    for (std::size_t i = 0; i + 1 < count; ++i) {
      if (starts[i + 1] != starts[i] + seconds(durations[i])) {
        return Refusal{"intervals " + std::to_string(i) + " and " +
                       std::to_string(i + 1) + " overlap or leave a gap"};
      }
    }
  }
  const auto first = tooLong ? event.period->start : starts.front();
  if (first != std::chrono::floor<seconds>(first)) {
    return Refusal{"sub-second timing is not supported"};
  }
  for (std::size_t i = 0; i < count; ++i) {
    const auto &period = event.intervals[i].period;
    if (period && period->randomizeStart &&
        period->randomizeStart->count() > 0) {
      return Refusal{"interval " + std::to_string(i) +
                     " asks for its own randomizeStart, which is not "
                     "supported"};
    }
  }
  if (tooLong || total + randomize > maxDuration.count()) {
    return Refusal{"the event is longer than 10 years"};
  }

  Timing timing;
  timing.startAt = std::chrono::floor<seconds>(starts.front());
  for (std::size_t i = 0; i < count; ++i) {
    timing.intervals.push_back(
        {static_cast<int>(i), event.intervals[i].id,
         std::chrono::floor<seconds>(starts[i]),
         static_cast<int>(durations[i])});
  }
  timing.startAfterSeconds = static_cast<int>(randomize);
  if (durations.back() > 0) {
    timing.durationSeconds = static_cast<int>(total);
    timing.endsAt = timing.startAt + seconds(total + randomize);
  }
  return timing;
}

} // namespace

Identity makeIdentity(const Openadr3Settings &settings,
                      const std::vector<ValuesMap> &venTargets,
                      const std::vector<ReportPoint> &points) {
  Identity identity;
  identity.values["VEN_NAME"].insert(settings.venName);
  identity.values["PROGRAM_NAME"].insert(settings.programName);
  for (const auto &point : points) {
    identity.values["RESOURCE_NAME"].insert(point.resourceName);
  }
  for (const auto &target : settings.targets) {
    identity.values[target.type].insert(target.values.begin(),
                                        target.values.end());
  }
  for (const auto &target : venTargets) {
    for (const auto &value : target.values) {
      if (value.is_string()) {
        identity.values[target.type].insert(value.get<std::string>());
      }
    }
  }
  return identity;
}

bool targetsMatch(const std::vector<ValuesMap> &targets,
                  const Identity &identity) {
  return std::all_of(
      targets.begin(), targets.end(), [&](const ValuesMap &target) {
        const auto held = identity.values.find(target.type);
        if (held == identity.values.end()) {
          return false;
        }
        return std::any_of(target.values.begin(), target.values.end(),
                           [&](const json &value) {
                             return value.is_string() &&
                                    held->second.count(
                                        value.get<std::string>()) > 0;
                           });
      });
}

std::string contentHash(const json &event, const HashContext &context) {
  auto canonical = withoutNulls(event);
  if (canonical.is_object()) {
    canonical.erase("createdDateTime");
    canonical.erase("modificationDateTime");
  }
  auto accepted = context.acceptedPayloads;
  std::sort(accepted.begin(), accepted.end());

  json document = {{"v", 1},
                   {"accepted", accepted},
                   {"event", canonical},
                   {"program_payload_descriptors",
                    withoutNulls(context.programDescriptors)}};
  if (event.is_object() && hasTargets(event)) {
    json identity = json::object();
    for (const auto &[type, values] : context.identity.values) {
      identity[type] = values;
    }
    document["identity"] = std::move(identity);
  }
  if (event.is_object() && nonEmptyArray(event, "reportDescriptors")) {
    std::vector<std::array<std::string, 4>> points;
    for (const auto &point : context.points) {
      points.push_back({point.payloadType, point.readingType,
                        point.resourceName, point.point.pointId});
    }
    std::sort(points.begin(), points.end());
    document["report_points"] = points;
  }
  return sha256Hex(document.dump());
}

bool isUnchanged(const EventIndexEntry &entry, const std::string &hash,
                 Timestamp now) {
  if (entry.hash != hash) {
    return false;
  }
  switch (entry.status) {
  case ProgramStatus::Pending:
  case ProgramStatus::Active:
    // An open event whose version was refused has not been ended yet.
    return !entry.refused;
  case ProgramStatus::Completed:
    return entry.endsAt && now >= *entry.endsAt;
  case ProgramStatus::Cancelled:
    return entry.refused;
  case ProgramStatus::Superseded:
    return false;
  }
  return false;
}

Normalization normalizeEvent(const Event &event, const Program &program,
                             const Identity &identity,
                             const Openadr3Settings &settings, Timestamp now,
                             bool known) {
  if (!targetsMatch(event.targets, identity)) {
    return NotForUs{};
  }

  auto timed = resolveTiming(event);
  if (const auto *refusal = std::get_if<Refusal>(&timed)) {
    return *refusal;
  }
  auto &timing = std::get<Timing>(timed);
  if (!known && timing.endsAt && now >= *timing.endsAt) {
    return Expired{};
  }

  // Every payload type, in the order the intervals first give it.
  std::vector<std::string> types;
  for (const auto &interval : event.intervals) {
    for (const auto &payload : interval.payloads) {
      if (std::find(types.begin(), types.end(), payload.type) == types.end()) {
        types.push_back(payload.type);
      }
    }
  }
  const auto accepted = [&](const std::string &type) {
    return std::find(settings.acceptedPayloads.begin(),
                     settings.acceptedPayloads.end(),
                     type) != settings.acceptedPayloads.end();
  };
  for (const auto &type : types) {
    if (ruleFor(type) != nullptr && !accepted(type)) {
      return Refusal{type + " is not accepted by this connection"};
    }
  }

  Normalized normalized;
  normalized.detail.payloads = json::array();
  for (const auto &type : types) {
    const auto *rule = ruleFor(type);
    if (rule == nullptr) {
      normalized.detail.payloads.push_back(
          {{"type", type}, {"ignored", "not supported by this worker"}});
      continue;
    }
    const auto *descriptor = descriptorFor(event, program, type);
    if (auto problem = unitsProblem(*rule, descriptor)) {
      return Refusal{*problem};
    }

    Signal signal{rule->signalName, rule->signalType, rule->type, {}};
    for (std::size_t i = 0; i < event.intervals.size(); ++i) {
      const ValuesMap *found = nullptr;
      for (const auto &payload : event.intervals[i].payloads) {
        if (payload.type != type) {
          continue;
        }
        if (found != nullptr) {
          return Refusal{type + " appears twice in interval " +
                         std::to_string(i)};
        }
        found = &payload;
      }
      if (found == nullptr) {
        return Refusal{type + " is not given for every interval"};
      }
      const auto value = payloadValue(*rule, *found);
      if (const auto *why = std::get_if<std::string>(&value)) {
        return Refusal{type + " in interval " + std::to_string(i) + ": " +
                       *why};
      }
      const auto &interval = timing.intervals[i];
      signal.intervals.push_back(
          {static_cast<int>((interval.start - timing.startAt).count()),
           interval.durationSeconds, std::get<double>(value)});
    }
    normalized.event.signals.push_back(std::move(signal));

    json entry = {{"type", type}, {"signal", rule->signalName}};
    if (descriptor != nullptr && descriptor->units) {
      entry["units"] = *descriptor->units;
    }
    if (descriptor != nullptr && descriptor->currency) {
      entry["currency"] = *descriptor->currency;
    }
    normalized.detail.payloads.push_back(std::move(entry));
  }
  if (normalized.event.signals.empty()) {
    return Refusal{"no payload this connection acts on"};
  }

  auto &out = normalized.event;
  out.programEventId = event.id;
  out.startAt = timing.startAt;
  out.durationSeconds = timing.durationSeconds;
  if (timing.startAfterSeconds > 0) {
    out.startAfterSeconds = timing.startAfterSeconds;
  }
  if (now < timing.startAt) {
    out.status = ProgramStatus::Pending;
  } else if (timing.endsAt && now >= *timing.endsAt) {
    out.status = ProgramStatus::Completed;
  } else {
    out.status = ProgramStatus::Active;
  }
  out.marketContext = program.programName;
  out.testEvent = false;
  out.responseRequired = false;
  out.comment = event.eventName;
  out.programRequestId = std::nullopt;
  out.declinable = true;

  auto &detail = normalized.detail;
  detail.programId = event.programId;
  detail.eventName = event.eventName;
  detail.priority = event.priority;
  detail.endsAt = timing.endsAt;
  detail.vtnModifiedAt = event.modifiedAt;
  const auto descriptors = event.raw.find("reportDescriptors");
  detail.reportDescriptors =
      descriptors != event.raw.end() && descriptors->is_array()
          ? *descriptors
          : json::array();
  detail.event = event.raw;

  normalized.intervals = std::move(timing.intervals);
  normalized.parsed = event;
  return normalized;
}

} // namespace grid_services::openadr3
