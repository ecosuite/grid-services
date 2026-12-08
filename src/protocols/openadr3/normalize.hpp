#pragma once

#include <map>
#include <set>
#include <string>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/types.hpp"
#include "protocols/openadr3/model.hpp"
#include "protocols/openadr3/reports.hpp"
#include "protocols/openadr3/store.hpp"

namespace grid_services::openadr3 {

// What the VEN is, for matching event targets: the values it has of each
// target type.
struct Identity {
  std::map<std::string, std::set<std::string>> values;
};

// VEN_NAME and PROGRAM_NAME from the settings, a RESOURCE_NAME for each
// report point, and the string values of the settings' targets and of the
// VTN's ven object's targets.
Identity makeIdentity(const Openadr3Settings &settings,
                      const std::vector<ValuesMap> &venTargets,
                      const std::vector<ReportPoint> &points);

// True when `targets` is empty, or when every entry has a value the identity
// holds for the entry's type. A type the identity does not have never
// matches.
bool targetsMatch(const std::vector<ValuesMap> &targets,
                  const Identity &identity);

// Everything besides the event that decides how it is normalised.
struct HashContext {
  // The program's payloadDescriptors, as the VTN sent them.
  nlohmann::json programDescriptors = nlohmann::json::array();
  std::vector<std::string> acceptedPayloads;
  Identity identity;
  std::vector<ReportPoint> points;
};

// SHA-256, in lowercase hex, of the event as the VTN sent it, without its
// null members and its top-level createdDateTime and modificationDateTime,
// and of its context: the program's payload descriptors, the accepted
// payloads, the identity when the event or one of its report descriptors
// has targets, and the report points when it has report descriptors. Equal
// hashes mean the event would be normalised the same way.
std::string contentHash(const nlohmann::json &event,
                        const HashContext &context);

// True when the stored event needs no second look: its hash is `hash`, and
// it is open and not refused, completed after its end, or cancelled because
// the VTN's latest version was refused. Any other ended event is evaluated
// again, so that a version the VTN lists again revives it.
bool isUnchanged(const EventIndexEntry &entry, const std::string &hash,
                 Timestamp now);

// One event interval, placed in time.
struct ResolvedInterval {
  // Its position in the event, and the VTN's id for it.
  int index = 0;
  int id = 0;
  Timestamp start{};
  // Zero when open-ended.
  int durationSeconds = 0;

  bool operator==(const ResolvedInterval &) const = default;
};

// Why the connection does not act on an event.
struct Refusal {
  std::string reason;
};
// The event targets other VENs.
struct NotForUs {};
// A new event that ended before the worker saw it.
struct Expired {};

struct Normalized {
  NormalizedEvent event;
  // Without its contentHash, which the caller computes.
  Openadr3EventDetail detail;
  std::vector<ResolvedInterval> intervals;
  Event parsed;
};

using Normalization = std::variant<Normalized, Refusal, NotForUs, Expired>;

// Converts an event into the protocol-neutral event, or says why it is not
// acted on. The first check that applies decides: the targets, the timing,
// whether a new event has already ended (`known` says whether it is stored),
// then the payloads. Payloads are refused, not guessed at: an event with a
// supported payload type the connection does not accept, an accepted type
// that is missing from an interval or invalid, or no accepted type at all is
// refused. Types the worker does not support are listed as ignored. The
// README's assumptions A5 to A9 and A13 give the rules.
//
// The modification number is left at 0 for the caller to set.
Normalization normalizeEvent(const Event &event, const Program &program,
                             const Identity &identity,
                             const Openadr3Settings &settings, Timestamp now,
                             bool known);

} // namespace grid_services::openadr3
