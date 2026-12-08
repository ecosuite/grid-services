#include "protocols/openadr3/openadr3_adapter.hpp"

#include <algorithm>

#include <spdlog/spdlog.h>

#include "core/errors.hpp"
#include "crypto/client_credential.hpp"
#include "datum/solarnetwork_client.hpp"

namespace grid_services::openadr3 {

namespace {

using json = nlohmann::json;

// Runs an operation so that anything other than an AdapterError, such as a
// store or JSON failure, surfaces as a transient error.
template <typename Fn> auto guarded(const char *what, Fn &&fn) {
  try {
    return fn();
  } catch (const AdapterError &) {
    throw;
  } catch (const std::exception &error) {
    throw AdapterError::transient(std::string(what) + ": " + error.what());
  }
}

std::string withoutTrailingSlashes(std::string url) {
  while (!url.empty() && url.back() == '/') {
    url.pop_back();
  }
  return url;
}

std::string inQuotes(const std::string &text) { return "\"" + text + "\""; }

// The object's string member, or nothing.
std::optional<std::string> stringMember(const json &object, const char *name) {
  if (!object.is_object()) {
    return std::nullopt;
  }
  const auto found = object.find(name);
  if (found == object.end() || !found->is_string()) {
    return std::nullopt;
  }
  return found->get<std::string>();
}

// Whether a string anywhere in `value`, or a member name, has a NUL
// character, which PostgreSQL cannot store in text or jsonb.
bool hasNul(const json &value) {
  if (value.is_string()) {
    return value.get_ref<const std::string &>().find('\0') !=
           std::string::npos;
  }
  if (value.is_object()) {
    for (const auto &[name, member] : value.items()) {
      if (name.find('\0') != std::string::npos || hasNul(member)) {
        return true;
      }
    }
    return false;
  }
  if (value.is_array()) {
    return std::any_of(value.begin(), value.end(),
                       [](const json &item) { return hasNul(item); });
  }
  return false;
}

// When a stored event ends: by its detail, which includes the randomisation
// window, or else by its own window. Null when open-ended.
std::optional<Timestamp> endOf(const KnownEvent &event,
                               const EventIndexEntry *entry) {
  if (entry != nullptr && entry->endsAt) {
    return entry->endsAt;
  }
  if (event.durationSeconds > 0) {
    return event.startAt + std::chrono::seconds(event.durationSeconds);
  }
  return std::nullopt;
}

ProgramStatus endedStatus(const std::optional<Timestamp> &end, Timestamp now) {
  return end && now >= *end ? ProgramStatus::Completed
                            : ProgramStatus::Cancelled;
}

constexpr std::size_t namesListed = 10;

} // namespace

Openadr3Adapter::Openadr3Adapter(ConnectionConfig config,
                                 Openadr3Settings settings,
                                 ClientCredentials credentials,
                                 std::unique_ptr<http::HttpClient> http,
                                 Openadr3Store &store, ReportSetup reports,
                                 std::function<Timestamp()> wallClock,
                                 Openadr3Options options)
    : config_(std::move(config)), settings_(std::move(settings)),
      store_(store), reports_(std::move(reports)),
      wallClock_(wallClock ? std::move(wallClock)
                           : std::function<Timestamp()>(
                                 [] { return grid_services::now(); })),
      options_(options),
      client_(withoutTrailingSlashes(settings_.vtnUrl), std::move(credentials),
              std::move(http), wallClock_),
      reporter_(client_, store_, reports_, wallClock_, options_) {}

void Openadr3Adapter::begin() { client_.takeExchange(); }

nlohmann::json Openadr3Adapter::takeExchange() {
  return client_.takeExchange();
}

void Openadr3Adapter::forget() {
  venId_.reset();
  program_.reset();
  venTargets_.clear();
  ignored_.clear();
  confirmedOnPoll_.clear();
  client_.dropToken();
}

RegistrationInfo Openadr3Adapter::info() const {
  return {settings_.venName, *venId_, std::nullopt};
}

Identity Openadr3Adapter::identity() const {
  return makeIdentity(settings_, venTargets_, reports_.points);
}

// ---------------------------------------------------------------------------
// Registration

std::optional<Program> Openadr3Adapter::lookUpProgram(Listing *seen) {
  auto listing = client_.list("/programs", {});
  std::vector<Program> found;
  for (const auto &item : listing.items) {
    if (stringMember(item, "programName") != settings_.programName) {
      continue;
    }
    try {
      found.push_back(parseProgram(item));
    } catch (const InvalidObject &error) {
      throw AdapterError::permanent("the VTN's program " +
                                    inQuotes(settings_.programName) +
                                    " cannot be read: " + error.what());
    }
  }
  if (seen != nullptr) {
    *seen = std::move(listing);
  }
  if (found.size() > 1) {
    throw AdapterError::permanent("the VTN has " +
                                  std::to_string(found.size()) +
                                  " programs named " +
                                  inQuotes(settings_.programName));
  }
  if (found.empty()) {
    return std::nullopt;
  }
  return found.front();
}

Program Openadr3Adapter::findProgram() {
  Listing listing;
  if (auto program = lookUpProgram(&listing)) {
    return *program;
  }
  std::vector<std::string> names;
  for (const auto &item : listing.items) {
    if (auto name = stringMember(item, "programName")) {
      names.push_back(inQuotes(*name));
    }
  }
  std::string lists;
  for (std::size_t i = 0; i < names.size() && i < namesListed; ++i) {
    lists += (i == 0 ? "" : ", ") + names[i];
  }
  if (names.size() > namesListed) {
    lists += ", ...";
  }
  throw AdapterError::permanent(
      "the VTN has no program named " + inQuotes(settings_.programName) +
      (names.empty() ? " (it lists none)" : " (it lists: " + lists + ")"));
}

std::optional<Ven> Openadr3Adapter::findVen() {
  Listing listing;
  try {
    listing = client_.list("/vens", {{"venName", settings_.venName}});
  } catch (const Forbidden &error) {
    throw Forbidden("the VTN does not let this client look up VEN " +
                    inQuotes(settings_.venName) +
                    "; ask the utility to provision it, with this name, for "
                    "OAuth client " +
                    settings_.oauthClientId + " (" + error.what() + ")");
  }
  std::vector<Ven> found;
  for (const auto &item : listing.items) {
    // The VTN may not filter by name.
    if (stringMember(item, "venName") != settings_.venName) {
      continue;
    }
    try {
      found.push_back(parseVen(item));
    } catch (const InvalidObject &error) {
      throw AdapterError::permanent("the VTN's VEN " +
                                    inQuotes(settings_.venName) +
                                    " cannot be read: " + error.what());
    }
  }
  if (found.size() > 1) {
    throw AdapterError::permanent("the VTN has " +
                                  std::to_string(found.size()) +
                                  " VENs named " + inQuotes(settings_.venName));
  }
  if (found.empty()) {
    return std::nullopt;
  }
  return found.front();
}

Ven Openadr3Adapter::createVen() {
  json created;
  try {
    created = client_.post("/vens", {{"venName", settings_.venName}});
  } catch (const Conflict &) {
    // Another client, or an earlier attempt whose answer was lost, created
    // it first.
    if (auto ven = findVen()) {
      return *ven;
    }
    throw AdapterError::permanent("the VTN says VEN " +
                                  inQuotes(settings_.venName) +
                                  " exists but does not show it to this "
                                  "client");
  } catch (const Forbidden &) {
    throw AdapterError::permanent(
        "the VTN does not let this client create VEN " +
        inQuotes(settings_.venName) +
        "; ask the utility to provision it, with this name, for OAuth "
        "client " +
        settings_.oauthClientId);
  }
  try {
    auto ven = parseVen(created);
    if (ven.venName != settings_.venName) {
      throw InvalidObject("venName is " + inQuotes(ven.venName));
    }
    return ven;
  } catch (const InvalidObject &error) {
    throw AdapterError::transient(
        "the VTN's answer to POST /vens is not this VEN: " +
        std::string(error.what()));
  }
}

RegistrationInfo Openadr3Adapter::registerConnection(ProgramEventSink &) {
  return guarded("registration", [&] {
    begin();
    forget();
    client_.refreshToken();
    auto program = findProgram();
    auto ven = findVen();
    if (!ven) {
      ven = createVen();
    }
    venId_ = ven->id;
    venTargets_ = ven->targets;
    program_ = std::move(program);
    nextReportDue_ = store_.nextReportDue();
    return info();
  });
}

std::optional<RegistrationInfo>
Openadr3Adapter::resume(const ConnectionState &state, ProgramEventSink &) {
  using Resumed = std::optional<RegistrationInfo>;
  return guarded("registration check", [&]() -> Resumed {
    begin();
    forget();
    if (!state.registrationId || !isObjectId(*state.registrationId)) {
      return std::nullopt;
    }
    client_.refreshToken();
    Ven ven;
    try {
      ven = parseVen(client_.get("/vens/" + *state.registrationId));
    } catch (const NotFound &) {
      return std::nullopt;
    }
    if (ven.venName != settings_.venName) {
      return std::nullopt;
    }
    // Only a complete listing shows the program is gone, and a program
    // deleted between pages can shift it past one, so look twice.
    Listing listing;
    auto program = lookUpProgram(&listing);
    if (!program && listing.complete) {
      program = lookUpProgram(&listing);
    }
    if (!program) {
      if (!listing.complete) {
        throw AdapterError::transient(
            "program " + inQuotes(settings_.programName) +
            " is not in the VTN's program list, which could not be read "
            "completely (" +
            listing.incompleteBecause.value_or("") + ")");
      }
      return std::nullopt;
    }
    venId_ = *state.registrationId;
    venTargets_ = ven.targets;
    program_ = std::move(program);
    nextReportDue_ = store_.nextReportDue();
    return info();
  });
}

void Openadr3Adapter::unregisterConnection(ProgramEventSink &) {
  // OpenADR 3 has no deregistration, and the utility may have provisioned
  // the ven object, so it stays on the VTN (assumption A4). Pending reports
  // stay too: they are sent if the connection registers again with the
  // same program.
  begin();
  forget();
}

TestResult Openadr3Adapter::test(ProgramEventSink &) {
  return guarded("connection test", [&] {
    begin();
    client_.refreshToken();
    Listing programs;
    const auto program = lookUpProgram(&programs);
    const auto ven = findVen();

    TestResult result;
    result.description = "The VTN issued a token. ";
    result.description +=
        program ? "Program " + inQuotes(settings_.programName) + " is " +
                      program->id + ". "
                : "The VTN has no program named " +
                      inQuotes(settings_.programName) + ". ";
    result.description +=
        "VEN " + inQuotes(settings_.venName) +
        (ven ? " is registered as " + ven->id + "." : " is not registered.");
    if (!programs.complete) {
      result.description +=
          " The VTN's lists could not be read completely (" +
          programs.incompleteBecause.value_or("") +
          "); events it stops listing are confirmed one at a time.";
    }
    result.registered = ven.has_value();
    if (ven) {
      result.clientId = settings_.venName;
    }
    return result;
  });
}

// ---------------------------------------------------------------------------
// Polling and events

PollResult Openadr3Adapter::poll(ProgramEventSink &sink) {
  return guarded("poll", [&]() -> PollResult {
    begin();
    if (!resumed()) {
      throw AdapterError::transient("the registration has not been resumed "
                                    "yet");
    }
    if (auto lost = checkRegistration()) {
      return *lost;
    }
    const auto listing =
        client_.list("/events", {{"programID", program_->id}});
    PollResult result;
    result.summary = syncEvents(listing, sink);
    return result;
  });
}

std::optional<PollResult> Openadr3Adapter::checkRegistration() {
  const auto venName = settings_.venName;
  const auto cancelled = [&] {
    forget();
    return PollResult{PollOutcome::RegistrationCancelled,
                      "The VTN no longer has VEN " + venName};
  };
  Ven ven;
  try {
    ven = parseVen(client_.get("/vens/" + *venId_));
  } catch (const NotFound &) {
    return cancelled();
  }
  if (ven.venName != venName) {
    return cancelled();
  }
  venTargets_ = ven.targets;

  Program program;
  try {
    program = parseProgram(client_.get("/programs/" + program_->id));
  } catch (const NotFound &) {
    // Registering again finds the program by name, if the VTN has it under
    // another id.
    const auto missing = "The VTN no longer has program " +
                         settings_.programName + " under id " + program_->id;
    forget();
    return PollResult{PollOutcome::ReregistrationRequested, missing};
  }
  program_ = std::move(program);
  return std::nullopt;
}

std::optional<std::string>
Openadr3Adapter::syncEvents(const Listing &listing, ProgramEventSink &sink) {
  PollState state;
  state.now = wallClock_();
  state.index = store_.loadEventIndex();
  const auto descriptors = program_->raw.find("payloadDescriptors");
  state.context.programDescriptors =
      descriptors != program_->raw.end() && descriptors->is_array()
          ? *descriptors
          : json::array();
  state.context.acceptedPayloads = settings_.acceptedPayloads;
  state.context.identity = identity();
  state.context.points = reports_.points;

  std::set<std::string> seen;
  int dropped = 0;
  for (const auto &item : listing.items) {
    const auto id = stringMember(item, "id");
    if (!id || !isObjectId(*id) ||
        stringMember(item, "programID") != program_->id) {
      ++dropped;
      continue;
    }
    seen.insert(*id);
    process(*id, item, state, sink);
  }

  // Open events past their end are completed; those the VTN no longer
  // lists are confirmed first, as a deletion between pages can shift an
  // event past the listing (assumption A11).
  std::vector<std::pair<KnownEvent, std::optional<Timestamp>>> missing;
  for (const auto &open : sink.openEvents()) {
    const auto entry = state.index.find(open.programEventId);
    const auto end =
        endOf(open, entry == state.index.end() ? nullptr : &entry->second);
    if (seen.count(open.programEventId) > 0) {
      if (end && state.now >= *end) {
        sink.eventEnded(open, ProgramStatus::Completed);
        ++state.changed;
      }
      continue;
    }
    missing.emplace_back(open, end);
  }
  // Those not confirmed lately go first, then the earliest, so events that
  // are still there do not keep the others from being confirmed.
  ++polls_;
  std::map<std::string, std::uint64_t> confirmed;
  for (const auto &candidate : missing) {
    const auto found = confirmedOnPoll_.find(candidate.first.programEventId);
    if (found != confirmedOnPoll_.end()) {
      confirmed.insert(*found);
    }
  }
  const auto lastConfirmed = [&](const KnownEvent &event) -> std::uint64_t {
    const auto found = confirmed.find(event.programEventId);
    return found == confirmed.end() ? 0 : found->second;
  };
  std::stable_sort(missing.begin(), missing.end(),
                   [&](const auto &a, const auto &b) {
                     return std::make_pair(lastConfirmed(a.first),
                                           a.first.startAt) <
                            std::make_pair(lastConfirmed(b.first),
                                           b.first.startAt);
                   });
  const auto confirming =
      std::min(missing.size(),
               static_cast<std::size_t>(
                   std::max(options_.maxConfirmationsPerPoll, 0)));
  for (std::size_t i = 0; i < confirming; ++i) {
    const auto &[open, end] = missing[i];
    const auto &id = open.programEventId;
    const auto gone = [&](const std::string &reportsMessage) {
      const auto status = endedStatus(end, state.now);
      // Reports first: an event that has ended is not looked at again.
      if (status == ProgramStatus::Cancelled) {
        store_.cancelPendingReports(open.id, reportsMessage);
      }
      sink.eventEnded(open, status);
      ++state.changed;
    };
    json body;
    try {
      body = client_.get("/events/" + id);
    } catch (const NotFound &) {
      gone("the program withdrew the event");
      continue;
    } catch (const Forbidden &error) {
      // The listing was read with the same token, so the VTN no longer lets
      // this VEN see the event: like one that no longer targets it, it
      // ends, rather than stopping the connection.
      sink.activity({.category = ActivityCategory::Events,
                     .message = "Event " + id +
                                " is no longer shown to this VEN: " +
                                error.what(),
                     .eventId = open.id});
      gone("the VTN no longer shows the event to this VEN");
      continue;
    }
    const auto programId = stringMember(body, "programID");
    if (programId && *programId != program_->id) {
      sink.activity({.category = ActivityCategory::Events,
                     .message = "Event " + id + " moved to another program",
                     .eventId = open.id});
      endEvent(open, ProgramStatus::Cancelled,
               "the event moved to another program", state, sink);
      continue;
    }
    process(id, body, state, sink);
    confirmed[id] = polls_;
    // As for a listed event, one still open past its end is completed.
    if (const auto current = sink.knownEvent(id);
        current && !isTerminal(current->status)) {
      const auto entry = state.index.find(id);
      const auto currentEnd = endOf(
          *current, entry == state.index.end() ? nullptr : &entry->second);
      if (currentEnd && state.now >= *currentEnd) {
        sink.eventEnded(*current, ProgramStatus::Completed);
        ++state.changed;
      }
    }
  }
  confirmedOnPoll_ = std::move(confirmed);
  if (missing.size() > confirming) {
    spdlog::debug("connection {}: {} missing events are left to confirm on "
                  "the next poll",
                  config_.id, missing.size() - confirming);
  }
  if (dropped > 0 || state.expired > 0) {
    spdlog::debug("connection {}: dropped {} listed objects that are not "
                  "events of program {}, and {} events that ended before "
                  "they were seen",
                  config_.id, dropped, program_->id, state.expired);
  }

  std::string note;
  if (!listing.complete && !incompleteNoted_) {
    note = "; the VTN's event list could not be read completely (" +
           listing.incompleteBecause.value_or("") +
           "), so events missing from it are confirmed one at a time";
    incompleteNoted_ = true;
  }

  nextReportDue_ = store_.nextReportDue();
  if (state.changed + state.ignored == 0 && note.empty()) {
    return std::nullopt;
  }
  return "Received events from the program (" +
         std::to_string(state.changed) + " changed, " +
         std::to_string(state.ignored) + " ignored)" + note;
}

void Openadr3Adapter::endEvent(const KnownEvent &event, ProgramStatus status,
                               const std::string &reportsMessage,
                               PollState &state, ProgramEventSink &sink) {
  // Reports first: an event that has ended is not looked at again.
  store_.cancelPendingReports(event.id, reportsMessage);
  sink.eventEnded(event, status);
  ++state.changed;
}

void Openadr3Adapter::process(const std::string &id, const json &item,
                              PollState &state, ProgramEventSink &sink) {
  const auto hash = contentHash(item, state.context);
  const auto entry = state.index.find(id);
  const EventIndexEntry *indexed =
      entry == state.index.end() ? nullptr : &entry->second;
  if (indexed == nullptr) {
    // Only a new event's refusals are remembered here; a stored one's are
    // in the index.
    if (const auto refused = ignored_.find(id);
        refused != ignored_.end() && refused->second == hash) {
      return;
    }
  } else if (isUnchanged(*indexed, hash, state.now)) {
    return;
  }
  const auto known =
      indexed != nullptr ? sink.knownEvent(id) : std::optional<KnownEvent>();
  const bool open = known && !isTerminal(known->status);

  Normalization result;
  try {
    auto parsed = parseEvent(item);
    if (parsed.id != id) {
      throw InvalidObject("the VTN gave event " + parsed.id + " for " + id);
    }
    result = normalizeEvent(parsed, *program_, state.context.identity,
                            settings_, state.now, known.has_value());
  } catch (const InvalidObject &error) {
    result = Refusal{error.what()};
  }
  // Refused rather than stored, as storing it would fail on every poll.
  if (std::holds_alternative<Normalized>(result) && hasNul(item)) {
    result = Refusal{"it contains a NUL character (\\u0000), which cannot "
                     "be stored"};
  }

  if (std::holds_alternative<NotForUs>(result)) {
    if (open) {
      sink.activity({.category = ActivityCategory::Events,
                     .message = "Event " + id + " no longer targets this VEN",
                     .eventId = known->id});
      endEvent(*known, endedStatus(endOf(*known, indexed), state.now),
               "the event no longer targets this VEN", state, sink);
    }
    return;
  }

  if (std::holds_alternative<Expired>(result)) {
    ++state.expired;
    return;
  }

  if (const auto *refusal = std::get_if<Refusal>(&result)) {
    if (!known) {
      ignored_[id] = hash;
      sink.activity({.category = ActivityCategory::Events,
                     .message = "Ignored event " + id +
                                " from the program: " + refusal->reason});
      ++state.ignored;
      return;
    }
    if (!open) {
      store_.recordEventRefusal(known->id, hash, refusal->reason);
      spdlog::debug("connection {}: ended event {} was changed in a way it "
                    "cannot be acted on: {}",
                    config_.id, id, refusal->reason);
      return;
    }
    sink.activity(
        {.category = ActivityCategory::Events,
         .message = "Event " + id +
                    " was changed by the program in a way this connection "
                    "cannot act on (" +
                    refusal->reason + "); it is no longer acted on",
         .eventId = known->id});
    // Ended before the refusal is recorded, as a recorded refusal makes the
    // version unchanged.
    endEvent(*known, endedStatus(endOf(*known, indexed), state.now),
             "the program changed the event in a way this connection cannot "
             "act on",
             state, sink);
    store_.recordEventRefusal(known->id, hash, refusal->reason);
    return;
  }

  auto &normalized = std::get<Normalized>(result);
  normalized.event.modificationNumber =
      known ? known->modificationNumber + 1 : 0;
  normalized.detail.contentHash = hash;
  const auto update = sink.eventReceived(normalized.event);
  if (!update.changed) {
    return;
  }
  ignored_.erase(id);

  const auto plan = planReports(
      update.event.id, normalized.parsed, normalized.intervals,
      reports_.points, state.context.identity, options_.reportSettle,
      state.now, std::chrono::duration_cast<std::chrono::seconds>(
                     options_.reportGiveUp));
  store_.planReports(update.event.id, plan);
  // The hash last: once it is recorded, this version is not handled again.
  store_.recordEventDetail(update.event.id, normalized.detail);
  state.index[id] = {update.event.id, normalized.event.status, hash,
                     normalized.detail.endsAt, false};
  const auto skipped = std::count_if(
      plan.begin(), plan.end(), [](const PlannedReport &report) {
        return report.status == ReportStatus::Skipped;
      });
  if (skipped > 0) {
    std::string why;
    for (const auto &report : plan) {
      if (report.status == ReportStatus::Skipped) {
        why += (why.empty() ? "" : "; ") + report.reportName + ": " +
               report.message.value_or("");
      }
    }
    sink.activity({.category = ActivityCategory::Reports,
                   .message = "Event " + id + " asks for " +
                              std::to_string(skipped) +
                              " report(s) this connection will not send: " +
                              why,
                   .eventId = update.event.id});
  }

  std::string ignoredPayloads;
  for (const auto &payload : normalized.detail.payloads) {
    if (payload.contains("ignored")) {
      ignoredPayloads +=
          (ignoredPayloads.empty() ? "" : ", ") +
          payload["type"].get<std::string>() + " (" +
          payload["ignored"].get<std::string>() + ")";
    }
  }
  if (!ignoredPayloads.empty()) {
    sink.activity({.category = ActivityCategory::Events,
                   .message = "Event " + id +
                              ": payloads not acted on: " + ignoredPayloads,
                   .eventId = update.event.id});
  }
  ++state.changed;
}

// ---------------------------------------------------------------------------

void Openadr3Adapter::respond(const KnownEvent &, Opt, ProgramEventSink &) {
  // OpenADR 3 takes no opt answers, and events are stored with
  // responseRequired false, so the runner never calls this.
}

void Openadr3Adapter::runDueWork(ProgramEventSink &sink) {
  if (!resumed()) {
    return;
  }
  guarded("reports", [&] {
    begin();
    std::vector<std::string> failures;
    reporter_.sendDue(*program_, settings_.venName, sink, failures);
    nextReportDue_ = store_.nextReportDue();
    if (!failures.empty()) {
      std::string joined;
      for (const auto &failure : failures) {
        joined += (joined.empty() ? "" : "; ") + failure;
      }
      throw AdapterError::transient(joined);
    }
  });
}

std::optional<std::chrono::milliseconds> Openadr3Adapter::dueWorkIn() const {
  if (!resumed() || !nextReportDue_) {
    return std::nullopt;
  }
  return std::max(std::chrono::milliseconds(0),
                  std::chrono::duration_cast<std::chrono::milliseconds>(
                      *nextReportDue_ - wallClock_()));
}

void Openadr3Adapter::setParticipation(Participation participation) {
  participation_ = participation;
}

std::optional<std::chrono::seconds>
Openadr3Adapter::requestedPollInterval() const {
  return std::nullopt;
}

std::string Openadr3Adapter::describeParticipation(Participation participation,
                                                   Opt defaultOpt) const {
  return participation == Participation::Paused
             ? "Participation paused. New events will be opted out here; "
               "OpenADR 3 has no opt answers, so the program is not told."
             : "Participation resumed. New events will be opted " +
                   toString(defaultOpt) + " here.";
}

std::string Openadr3Adapter::describeClient(const std::string &clientId) const {
  return "VEN " + clientId;
}

AdapterFactory makeOpenadr3Factory(const SecretOpener *opener,
                                   Openadr3Options options,
                                   HttpClientMaker makeHttp) {
  return [opener, options, makeHttp](const AdapterContext &context)
             -> std::unique_ptr<Adapter> {
    auto &store = openadr3Store(context.store);
    Openadr3Settings settings;
    try {
      settings = store.loadOpenadr3Settings();
    } catch (const std::invalid_argument &error) {
      throw AdapterError::permanent(error.what());
    }
    auto secret = openSealedSecret(settings.clientSecretSealed, opener,
                                   "the OAuth client secret");

    http::TlsSettings tls;
    tls.verifyServer = settings.verifyServerCertificate;
    tls.caCertPem = settings.caCertPem.value_or("");
    if (const auto credential = context.store.loadClientCredential()) {
      auto opened = openClientCredential(*credential, opener);
      tls.clientCertPem = std::move(opened.certPem);
      tls.clientKeyPem = std::move(opened.keyPem);
    }

    ReportSetup reports;
    try {
      const auto rows = store.loadReportPoints();
      if (!rows.empty()) {
        reports.points =
            bindReportPoints(rows, context.store.loadTelemetryPoints());
      }
    } catch (const std::invalid_argument &error) {
      throw AdapterError::permanent(error.what());
    }
    if (const auto credential = context.store.loadDataCredential()) {
      auto opened = openDataCredential(*credential, opener);
      reports.reader = std::make_shared<datum::SolarNetworkClient>(
          datum::SolarNetworkCredential{std::move(opened.host),
                                        std::move(opened.token),
                                        std::move(opened.secret)},
          options.connectTimeout, options.requestTimeout, &context.abort);
    } else if (!reports.points.empty()) {
      throw AdapterError::permanent(
          "report points are configured but the connection has no "
          "SolarNetwork credential to read their values with");
    }

    const auto baseUrl = withoutTrailingSlashes(settings.vtnUrl);
    ClientCredentials credentials{
        settings.tokenUrl.value_or(baseUrl + "/auth/token"),
        settings.oauthClientId, std::move(secret), settings.scope};
    std::unique_ptr<http::HttpClient> http =
        makeHttp ? makeHttp(std::move(tls))
                 : std::make_unique<http::CurlHttpClient>(
                       std::move(tls), options.connectTimeout,
                       options.requestTimeout, &context.abort);
    return std::make_unique<Openadr3Adapter>(
        context.config, std::move(settings), std::move(credentials),
        std::move(http), store, std::move(reports), nullptr, options);
  };
}

} // namespace grid_services::openadr3
