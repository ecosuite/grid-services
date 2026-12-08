#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <set>
#include <stdexcept>

#include "core/event_sink.hpp"
#include "core/logging.hpp"
#include "protocols/openadr3/openadr3_adapter.hpp"
#include "support/memory_store.hpp"
#include "support/openadr3_fixtures.hpp"
#include "support/scripted_rest.hpp"

using namespace std::chrono_literals;
using namespace grid_services;
using namespace grid_services::openadr3;
using namespace grid_services::testing;
namespace fixtures = grid_services::testing::openadr3_fixtures;
using nlohmann::json;

namespace {

const std::string secret = "s3cr3t-value";
const std::string token = "POST " + fixtures::basePath + "/auth/token";
const std::string programs = "GET " + fixtures::basePath + "/programs";
const std::string program = "GET " + fixtures::basePath + "/programs/program-1";
const std::string vens = "GET " + fixtures::basePath + "/vens";
const std::string createVen = "POST " + fixtures::basePath + "/vens";
const std::string ven = "GET " + fixtures::basePath + "/vens/ven-1";
const std::string events = "GET " + fixtures::basePath + "/events";

std::string eventKey(const std::string &id) {
  return "GET " + fixtures::basePath + "/events/" + id;
}

RestScript::Response response(long status, std::string body) {
  return {status, std::move(body), {}, std::nullopt};
}

std::string notFound() { return fixtures::problem(404, "Not Found"); }

// 2026-12-08T10:00:00Z.
const Timestamp start{std::chrono::sys_days{std::chrono::year{2026} /
                                            std::chrono::December / 8} +
                      10h};

// Two SIMPLE intervals of an hour from 11:00.
json upcoming(const std::string &id = "event-1",
              const std::vector<int> &levels = {1, 2}) {
  return fixtures::simpleEvent(id, "2026-12-08T11:00:00.000Z", "PT1H",
                               levels);
}

// Fails the named operations once each, as a database hiccup would.
class FlakyStore : public MemoryRunnerStore {
public:
  using MemoryRunnerStore::MemoryRunnerStore;

  void setProgramStatus(EventRowId id, ProgramStatus status) override {
    trip("setProgramStatus");
    MemoryRunnerStore::setProgramStatus(id, status);
  }
  void planReports(EventRowId eventId,
                   const std::vector<PlannedReport> &plan) override {
    trip("planReports");
    MemoryRunnerStore::planReports(eventId, plan);
  }
  int cancelPendingReports(EventRowId eventId,
                           const std::string &message) override {
    trip("cancelPendingReports");
    return MemoryRunnerStore::cancelPendingReports(eventId, message);
  }

  std::set<std::string> failOnce;

private:
  void trip(const std::string &operation) {
    if (failOnce.erase(operation) > 0) {
      throw std::runtime_error(operation + " failed");
    }
  }
};

class Openadr3AdapterTest : public ::testing::Test {
protected:
  void SetUp() override {
    ConnectionConfig config;
    config.protocol = "openadr3";
    connection = db->addConnection(config);
    store = std::make_unique<FlakyStore>(db, connection);
    sink = std::make_unique<StoreEventSink>(*store, Opt::In, *log);

    settings.vtnUrl = fixtures::base;
    settings.oauthClientId = "site-client";
    settings.venName = "site-ven";
    settings.programName = "site-program";

    rest->on(token, fixtures::tokenResponse());
    rest->on(programs, "[]");
    rest->on(vens, "[]");
    rest->on(events, "[]");
    rest->on(program, fixtures::program().dump());
    rest->on(ven, fixtures::ven().dump());
    adapter = makeAdapter();
  }

  std::unique_ptr<Openadr3Adapter> makeAdapter() {
    return std::make_unique<Openadr3Adapter>(
        db->connections.at(connection), settings,
        ClientCredentials{fixtures::base + "/auth/token", "site-client",
                          secret, std::nullopt},
        std::make_unique<ScriptedRest>(rest), *store, ReportSetup{},
        [this] { return clock; });
  }

  // Queues a page of `items` for the next listing of `key`; the default
  // empty page then ends it.
  void list(const std::string &key, const std::vector<json> &items) {
    rest->queue(key, response(200, json(items).dump()));
  }

  RegistrationInfo registerAdapter() {
    list(programs, {fixtures::program()});
    list(vens, {fixtures::ven()});
    return adapter->registerConnection(*sink);
  }

  PollResult poll(const std::vector<json> &listed) {
    list(events, listed);
    return adapter->poll(*sink);
  }

  std::optional<KnownEvent> stored(const std::string &id) {
    return store->findProgramEvent(id);
  }

  MemoryDatabase::StoredOpenadr3Event detail(const std::string &id) {
    return db->openadr3Events.at(stored(id)->id);
  }

  std::vector<std::string> activity() const {
    return db->activityMessages(connection);
  }

  bool logged(const std::string &text) const {
    const auto messages = activity();
    return std::any_of(messages.begin(), messages.end(),
                       [&](const std::string &message) {
                         return message.find(text) != std::string::npos;
                       });
  }

  Timestamp clock = start;
  Openadr3Settings settings;
  std::shared_ptr<MemoryDatabase> db = std::make_shared<MemoryDatabase>();
  std::shared_ptr<RestScript> rest = std::make_shared<RestScript>();
  std::shared_ptr<spdlog::logger> log = makeLogger("test");
  ConnectionId connection = 0;
  std::unique_ptr<FlakyStore> store;
  std::unique_ptr<StoreEventSink> sink;
  std::unique_ptr<Openadr3Adapter> adapter;
};

AdapterError failure(const std::function<void()> &operation) {
  try {
    operation();
  } catch (const AdapterError &error) {
    return error;
  }
  ADD_FAILURE() << "expected an AdapterError";
  return AdapterError::stopped();
}

} // namespace

// ---------------------------------------------------------------------------
// Registration

TEST_F(Openadr3AdapterTest, RegistersWithTokenProgramAndExistingVen) {
  const auto info = registerAdapter();

  EXPECT_EQ(info.clientId, "site-ven");
  EXPECT_EQ(info.registrationId, "ven-1");
  EXPECT_FALSE(info.pollIntervalSeconds);
  EXPECT_EQ(rest->count(token), 1u);
  const auto lookups = rest->requestsTo(vens);
  ASSERT_EQ(lookups.size(), 2u);
  EXPECT_EQ(lookups[0].target,
            fixtures::basePath + "/vens?venName=site-ven&skip=0&limit=50");
  EXPECT_EQ(rest->count(createVen), 0u);

  poll({upcoming()});
  EXPECT_EQ(rest->requestsTo(events)[0].target,
            fixtures::basePath +
                "/events?programID=program-1&skip=0&limit=50");
  EXPECT_TRUE(stored("event-1"));
}

TEST_F(Openadr3AdapterTest, RegistersByCreatingItsVen) {
  list(programs, {fixtures::program()});
  rest->queue(createVen, response(201, fixtures::ven("ven-9").dump()));

  const auto info = adapter->registerConnection(*sink);

  EXPECT_EQ(info.clientId, "site-ven");
  EXPECT_EQ(info.registrationId, "ven-9");
  const auto posts = rest->requestsTo(createVen);
  ASSERT_EQ(posts.size(), 1u);
  EXPECT_EQ(json::parse(posts[0].body), json({{"venName", "site-ven"}}));
}

TEST_F(Openadr3AdapterTest, VenConflictLooksAgain) {
  list(programs, {fixtures::program()});
  list(vens, {});
  list(vens, {fixtures::ven("ven-3")});
  rest->queue(createVen, response(409, fixtures::problem(409, "Conflict")));

  EXPECT_EQ(adapter->registerConnection(*sink).registrationId, "ven-3");

  // The VTN has it, but does not show it to this client.
  list(programs, {fixtures::program()});
  rest->queue(createVen, response(409, fixtures::problem(409, "Conflict")));
  const auto error = failure([&] { adapter->registerConnection(*sink); });
  EXPECT_EQ(error.kind(), AdapterError::Kind::Permanent);
  EXPECT_STREQ(error.what(), "the VTN says VEN \"site-ven\" exists but does "
                             "not show it to this client");
}

TEST_F(Openadr3AdapterTest, VenCreationForbiddenIsPermanent) {
  list(programs, {fixtures::program()});
  rest->on(createVen, fixtures::problem(403, "Forbidden", "no write_vens"),
           403);

  const auto error = failure([&] { adapter->registerConnection(*sink); });

  EXPECT_EQ(error.kind(), AdapterError::Kind::Permanent);
  EXPECT_STREQ(error.what(),
               "the VTN does not let this client create VEN \"site-ven\"; "
               "ask the utility to provision it, with this name, for OAuth "
               "client site-client");
  EXPECT_EQ(rest->count(createVen), 2u) << "once more with a fresh token";
}

TEST_F(Openadr3AdapterTest, MissingProgramIsPermanent) {
  list(programs, {fixtures::program("p-a", "other-a"),
                  fixtures::program("p-b", "other-b")});
  auto error = failure([&] { adapter->registerConnection(*sink); });
  EXPECT_EQ(error.kind(), AdapterError::Kind::Permanent);
  EXPECT_STREQ(error.what(), "the VTN has no program named \"site-program\" "
                             "(it lists: \"other-a\", \"other-b\")");

  std::vector<json> many;
  for (int i = 0; i < 12; ++i) {
    many.push_back(fixtures::program("p-" + std::to_string(i),
                                     "p" + std::to_string(i)));
  }
  list(programs, many);
  error = failure([&] { adapter->registerConnection(*sink); });
  EXPECT_STREQ(error.what(),
               "the VTN has no program named \"site-program\" (it lists: "
               "\"p0\", \"p1\", \"p2\", \"p3\", \"p4\", \"p5\", \"p6\", "
               "\"p7\", \"p8\", \"p9\", ...)");

  error = failure([&] { adapter->registerConnection(*sink); });
  EXPECT_STREQ(error.what(), "the VTN has no program named \"site-program\" "
                             "(it lists none)");
  EXPECT_EQ(rest->count(vens), 0u);
}

TEST_F(Openadr3AdapterTest, AmbiguousProgramIsPermanent) {
  list(programs, {fixtures::program("program-1"),
                  fixtures::program("program-2")});

  const auto error = failure([&] { adapter->registerConnection(*sink); });

  EXPECT_EQ(error.kind(), AdapterError::Kind::Permanent);
  EXPECT_STREQ(error.what(),
               "the VTN has 2 programs named \"site-program\"");
}

TEST_F(Openadr3AdapterTest, OverlappingPagesAreNotAmbiguous) {
  list(programs, {fixtures::program("p-a", "other-a"), fixtures::program()});
  // A program created meanwhile shifts the second page back by one.
  list(programs, {fixtures::program(), fixtures::program("p-b", "other-b")});
  list(vens, {fixtures::ven()});

  EXPECT_EQ(adapter->registerConnection(*sink).registrationId, "ven-1");
  const auto pages = rest->requestsTo(programs);
  ASSERT_EQ(pages.size(), 3u);
  EXPECT_EQ(pages[1].target, fixtures::basePath + "/programs?skip=2&limit=50");
}

TEST_F(Openadr3AdapterTest, BadCredentialsArePermanent) {
  rest->on(token,
           json{{"error", "invalid_client"},
                {"error_description", "unknown client"}}
               .dump(),
           400);

  const auto error = failure([&] { adapter->registerConnection(*sink); });

  EXPECT_EQ(error.kind(), AdapterError::Kind::Permanent);
  EXPECT_STREQ(error.what(), "the VTN refused the connection's client "
                             "credentials (invalid_client: unknown client)");
  EXPECT_EQ(rest->count(programs), 0u);
}

// ---------------------------------------------------------------------------
// Resume and test

TEST_F(Openadr3AdapterTest, ResumeAssignsRegistration) {
  ConnectionState state;
  state.registration = Registration::Registered;
  state.clientId = "site-ven";
  state.registrationId = "ven-1";
  list(programs, {fixtures::program()});

  const auto info = adapter->resume(state, *sink);

  ASSERT_TRUE(info);
  EXPECT_EQ(info->clientId, "site-ven");
  EXPECT_EQ(info->registrationId, "ven-1");
  EXPECT_EQ(rest->count(ven), 1u);
  EXPECT_EQ(rest->count(vens), 0u);

  poll({upcoming()});
  EXPECT_TRUE(stored("event-1"));
}

TEST_F(Openadr3AdapterTest, ResumeReturnsNothingWhenVenIsGone) {
  ConnectionState state;
  state.registration = Registration::Registered;
  state.registrationId = "ven-1";

  rest->on(ven, notFound(), 404);
  EXPECT_FALSE(adapter->resume(state, *sink));

  rest->on(ven, fixtures::ven("ven-1", "another-ven").dump());
  EXPECT_FALSE(adapter->resume(state, *sink)) << "the id is another VEN's";

  const auto before = rest->requests.size();
  state.registrationId = "ven 1";
  EXPECT_FALSE(adapter->resume(state, *sink)) << "not an objectID";
  EXPECT_EQ(rest->requests.size(), before);

  EXPECT_EQ(failure([&] { adapter->poll(*sink); }).kind(),
            AdapterError::Kind::Transient);
}

TEST_F(Openadr3AdapterTest, ResumeReturnsNothingWhenProgramIsGone) {
  ConnectionState state;
  state.registration = Registration::Registered;
  state.registrationId = "ven-1";
  list(programs, {fixtures::program("program-2", "another-program")});

  EXPECT_FALSE(adapter->resume(state, *sink));
  EXPECT_EQ(failure([&] { adapter->poll(*sink); }).kind(),
            AdapterError::Kind::Transient);
}

TEST_F(Openadr3AdapterTest, ResumeKeepsRegistrationUnlessListingShowsItGone) {
  ConnectionState state;
  state.registration = Registration::Registered;
  state.registrationId = "ven-1";

  // A VTN that ignores skip repeats its first page.
  list(programs, {fixtures::program("program-2", "another-program")});
  list(programs, {fixtures::program("program-2", "another-program")});
  const auto error = failure([&] { adapter->resume(state, *sink); });
  EXPECT_EQ(error.kind(), AdapterError::Kind::Transient);
  EXPECT_STREQ(error.what(),
               "program \"site-program\" is not in the VTN's program list, "
               "which could not be read completely (the VTN repeated a "
               "page)");

  // A program deleted between pages shifted ours past the listing.
  list(programs, {fixtures::program("program-2", "another-program")});
  list(programs, {});
  list(programs, {fixtures::program()});
  const auto info = adapter->resume(state, *sink);
  ASSERT_TRUE(info);
  EXPECT_EQ(info->registrationId, "ven-1");
}

TEST_F(Openadr3AdapterTest, TestReportsRegistrationWithoutCreating) {
  list(programs, {fixtures::program()});
  auto result = adapter->test(*sink);
  EXPECT_FALSE(result.registered);
  EXPECT_FALSE(result.clientId);
  EXPECT_EQ(result.description,
            "The VTN issued a token. Program \"site-program\" is program-1. "
            "VEN \"site-ven\" is not registered.");
  EXPECT_EQ(rest->count(createVen), 0u);

  list(programs, {fixtures::program()});
  list(vens, {fixtures::ven()});
  result = adapter->test(*sink);
  EXPECT_TRUE(result.registered);
  EXPECT_EQ(result.clientId, "site-ven");
  EXPECT_EQ(result.description,
            "The VTN issued a token. Program \"site-program\" is program-1. "
            "VEN \"site-ven\" is registered as ven-1.");

  result = adapter->test(*sink);
  EXPECT_EQ(result.description,
            "The VTN issued a token. The VTN has no program named "
            "\"site-program\". VEN \"site-ven\" is not registered.");
}

TEST_F(Openadr3AdapterTest, TestDoesNotTouchRegistration) {
  registerAdapter();

  const auto result = adapter->test(*sink);
  EXPECT_FALSE(result.registered);

  const auto polled = poll({upcoming()});
  EXPECT_EQ(polled.outcome, PollOutcome::Ok);
  EXPECT_TRUE(stored("event-1"));
  EXPECT_EQ(rest->requestsTo(events)[0].target,
            fixtures::basePath +
                "/events?programID=program-1&skip=0&limit=50");
}

TEST_F(Openadr3AdapterTest, TestNotesIncompleteListing) {
  // A VTN that ignores skip repeats its first page.
  list(programs, {fixtures::program()});
  list(programs, {fixtures::program()});
  list(vens, {fixtures::ven()});

  const auto result = adapter->test(*sink);

  EXPECT_EQ(result.description,
            "The VTN issued a token. Program \"site-program\" is program-1. "
            "VEN \"site-ven\" is registered as ven-1. The VTN's lists could "
            "not be read completely (the VTN repeated a page); events it "
            "stops listing are confirmed one at a time.");
}

TEST_F(Openadr3AdapterTest, UnregisterMakesNoRequestAndKeepsReports) {
  registerAdapter();
  poll({upcoming()});
  const auto eventId = stored("event-1")->id;
  PlannedReport report;
  report.eventId = eventId;
  report.programId = "program-1";
  report.programEventId = "event-1";
  report.reportName = "event-1-d0-r0";
  report.payloadType = "USAGE";
  report.readingType = "DIRECT_READ";
  report.readyAt = start + 3h;
  report.dueAt = report.readyAt;
  store->planReports(eventId, {report});

  const auto before = rest->requests.size();
  adapter->unregisterConnection(*sink);

  EXPECT_EQ(rest->requests.size(), before);
  const auto reports = db->openadr3ReportsFor(connection);
  ASSERT_EQ(reports.size(), 1u);
  EXPECT_EQ(reports[0].status, ReportStatus::Pending);
  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Pending);
  EXPECT_FALSE(adapter->dueWorkIn());
  EXPECT_EQ(failure([&] { adapter->poll(*sink); }).kind(),
            AdapterError::Kind::Transient);
}

TEST_F(Openadr3AdapterTest, PollBeforeResumeIsTransient) {
  const auto error = failure([&] { adapter->poll(*sink); });
  EXPECT_EQ(error.kind(), AdapterError::Kind::Transient);
  EXPECT_STREQ(error.what(), "the registration has not been resumed yet");
  EXPECT_TRUE(rest->requests.empty());
}

// ---------------------------------------------------------------------------
// Polling

TEST_F(Openadr3AdapterTest, PollStoresNewEvent) {
  registerAdapter();
  const auto listed = upcoming();

  const auto result = poll({listed});

  EXPECT_EQ(result.outcome, PollOutcome::Ok);
  EXPECT_EQ(result.summary,
            "Received events from the program (1 changed, 0 ignored)");
  EXPECT_FALSE(result.moreQueued);
  EXPECT_FALSE(result.pollIntervalSeconds);

  const auto event = stored("event-1");
  ASSERT_TRUE(event);
  EXPECT_EQ(event->status, ProgramStatus::Pending);
  EXPECT_EQ(event->modificationNumber, 0);
  EXPECT_EQ(event->startAt, start + 1h);
  EXPECT_EQ(event->durationSeconds, 7200);
  EXPECT_FALSE(event->responseRequired);
  EXPECT_TRUE(event->declinable);
  EXPECT_EQ(event->opt, Opt::In);
  EXPECT_EQ(signalsToJson(event->signals), json::parse(R"([
    {"name": "SIMPLE", "type": "level", "id": "SIMPLE",
     "intervals": [{"offset_seconds": 0, "duration_seconds": 3600, "value": 1},
                   {"offset_seconds": 3600, "duration_seconds": 3600,
                    "value": 2}]}])"));

  const auto kept = detail("event-1");
  EXPECT_FALSE(kept.refused);
  EXPECT_EQ(kept.detail.programId, "program-1");
  EXPECT_EQ(kept.detail.eventName, "Event event-1");
  EXPECT_EQ(kept.detail.endsAt, start + 3h);
  EXPECT_EQ(kept.detail.contentHash.size(), 64u);
  EXPECT_EQ(kept.detail.event, listed);
  EXPECT_TRUE(logged("Event received from the program"));
}

TEST_F(Openadr3AdapterTest, UnchangedEventIsNotAChange) {
  registerAdapter();
  poll({upcoming()});
  const auto before = activity();

  const auto result = poll({upcoming()});

  EXPECT_FALSE(result.summary);
  EXPECT_EQ(activity(), before);
  EXPECT_EQ(stored("event-1")->modificationNumber, 0);
}

TEST_F(Openadr3AdapterTest, ModificationDateTimeAloneIsNotAChange) {
  registerAdapter();
  poll({upcoming()});

  auto touched = upcoming();
  touched["modificationDateTime"] = "2026-12-08T09:59:59.999Z";
  const auto result = poll({touched});

  EXPECT_FALSE(result.summary);
  EXPECT_EQ(stored("event-1")->modificationNumber, 0);
}

TEST_F(Openadr3AdapterTest, ChangedEventBumpsModification) {
  registerAdapter();
  poll({upcoming()});

  auto result = poll({upcoming("event-1", {1, 3})});

  EXPECT_EQ(result.summary,
            "Received events from the program (1 changed, 0 ignored)");
  const auto event = stored("event-1");
  EXPECT_EQ(event->modificationNumber, 1);
  EXPECT_EQ(event->signals[0].intervals[1].value, 3);
  EXPECT_TRUE(logged("Event updated by the program (modification 1)"));

  result = poll({upcoming("event-1", {1, 3})});
  EXPECT_FALSE(result.summary);
  EXPECT_EQ(stored("event-1")->modificationNumber, 1);
}

TEST_F(Openadr3AdapterTest, MissingEventIsConfirmedBeforeItEnds) {
  registerAdapter();
  poll({upcoming()});
  rest->on(eventKey("event-1"), notFound(), 404);

  const auto result = poll({});

  EXPECT_EQ(rest->count(eventKey("event-1")), 1u);
  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Cancelled);
  EXPECT_EQ(result.summary,
            "Received events from the program (1 changed, 0 ignored)");
  EXPECT_TRUE(logged("Event withdrawn by the program"));

  EXPECT_FALSE(poll({}).summary);
  EXPECT_EQ(rest->count(eventKey("event-1")), 1u) << "it is no longer open";
}

TEST_F(Openadr3AdapterTest, MissingEventTheVtnNoLongerShowsEnds) {
  registerAdapter();
  poll({upcoming(), upcoming("event-2")});
  // The VTN lists the program's events but refuses this one, even with a
  // fresh token.
  rest->on(eventKey("event-1"), fixtures::problem(403, "Forbidden"), 403);

  const auto result = poll({upcoming("event-2")});

  EXPECT_EQ(rest->count(eventKey("event-1")), 2u) << "once more, freshly";
  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Cancelled);
  EXPECT_EQ(stored("event-2")->status, ProgramStatus::Pending);
  EXPECT_EQ(result.summary,
            "Received events from the program (1 changed, 0 ignored)");
  EXPECT_TRUE(logged("Event event-1 is no longer shown to this VEN: "
                     "GET /events/event-1 gave 403: Forbidden"));

  EXPECT_FALSE(poll({upcoming("event-2")}).summary);
  EXPECT_EQ(rest->count(eventKey("event-1")), 2u) << "it is no longer open";
}

TEST_F(Openadr3AdapterTest, EventSkippedByPagingRaceIsNotCancelled) {
  registerAdapter();
  poll({upcoming()});
  const auto before = activity();
  rest->on(eventKey("event-1"), upcoming().dump());

  const auto result = poll({});

  EXPECT_EQ(rest->count(eventKey("event-1")), 1u);
  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Pending);
  EXPECT_EQ(stored("event-1")->modificationNumber, 0);
  EXPECT_FALSE(result.summary);
  EXPECT_EQ(activity(), before);

  // A change found this way is stored like a listed one.
  rest->on(eventKey("event-1"), upcoming("event-1", {3, 3}).dump());
  EXPECT_EQ(poll({}).summary,
            "Received events from the program (1 changed, 0 ignored)");
  EXPECT_EQ(stored("event-1")->modificationNumber, 1);
}

TEST_F(Openadr3AdapterTest, EventMovedToAnotherProgramIsCancelled) {
  registerAdapter();
  poll({upcoming()});
  const auto moved = fixtures::simpleEvent(
      "event-1", "2026-12-08T11:00:00.000Z", "PT1H", {1, 2}, "program-2");
  rest->on(eventKey("event-1"), moved.dump());

  const auto result = poll({});

  EXPECT_EQ(rest->count(eventKey("event-1")), 1u);
  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Cancelled);
  EXPECT_EQ(result.summary,
            "Received events from the program (1 changed, 0 ignored)");
  EXPECT_TRUE(logged("Event event-1 moved to another program"));

  EXPECT_FALSE(poll({}).summary);
  EXPECT_EQ(rest->count(eventKey("event-1")), 1u) << "it is no longer open";
}

TEST_F(Openadr3AdapterTest, ConfirmationsAreCappedPerPoll) {
  registerAdapter();
  std::vector<json> listed;
  for (int i = 0; i < 25; ++i) {
    const auto minute = (i < 10 ? "0" : "") + std::to_string(i);
    listed.push_back(fixtures::simpleEvent(
        "event-" + minute, "2026-12-08T11:" + minute + ":00Z", "PT1H", {1}));
  }
  // Pages are read until an empty one.
  poll(listed);
  ASSERT_EQ(store->openProgramEvents().size(), 25u);

  // Nothing is scripted for the events, so each is 404.
  auto result = poll({});
  EXPECT_EQ(result.summary,
            "Received events from the program (20 changed, 0 ignored)");
  EXPECT_EQ(stored("event-19")->status, ProgramStatus::Cancelled);
  EXPECT_EQ(stored("event-20")->status, ProgramStatus::Pending)
      << "the earliest are confirmed first";
  EXPECT_EQ(store->openProgramEvents().size(), 5u);

  result = poll({});
  EXPECT_EQ(result.summary,
            "Received events from the program (5 changed, 0 ignored)");
  EXPECT_TRUE(store->openProgramEvents().empty());
}

TEST_F(Openadr3AdapterTest, StillPresentEventsDoNotStarveConfirmations) {
  registerAdapter();
  std::vector<json> listed;
  for (int i = 0; i < 25; ++i) {
    const auto minute = (i < 10 ? "0" : "") + std::to_string(i);
    listed.push_back(fixtures::simpleEvent(
        "event-" + minute, "2026-12-08T11:" + minute + ":00Z", "PT1H", {1}));
    // The VTN stops listing them all, but still has the earliest 20.
    if (i < 20) {
      rest->on(eventKey("event-" + minute), listed.back().dump());
    }
  }
  poll(listed);

  EXPECT_FALSE(poll({}).summary);
  EXPECT_EQ(rest->count(eventKey("event-19")), 1u);
  EXPECT_EQ(rest->count(eventKey("event-20")), 0u);

  const auto result = poll({});

  EXPECT_EQ(result.summary,
            "Received events from the program (5 changed, 0 ignored)");
  EXPECT_EQ(stored("event-20")->status, ProgramStatus::Cancelled)
      << "those not confirmed yet go first";
  EXPECT_EQ(stored("event-24")->status, ProgramStatus::Cancelled);
  EXPECT_EQ(rest->count(eventKey("event-00")), 2u);
  EXPECT_EQ(rest->count(eventKey("event-15")), 1u);
  EXPECT_EQ(store->openProgramEvents().size(), 20u);

  poll({});
  EXPECT_EQ(rest->count(eventKey("event-15")), 2u)
      << "then those confirmed longest ago";
}

TEST_F(Openadr3AdapterTest, ConfirmedEventPastItsEndIsCompleted) {
  registerAdapter();
  const auto event = fixtures::simpleEvent("event-1", "2026-12-08T10:30:00Z",
                                           "PT30M", {1});
  poll({event});
  rest->on(eventKey("event-1"), event.dump());

  EXPECT_FALSE(poll({}).summary) << "still there and not over";
  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Pending);

  clock = start + 2h;
  EXPECT_EQ(poll({}).summary,
            "Received events from the program (1 changed, 0 ignored)");
  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Completed);
  EXPECT_TRUE(logged("Event completed"));

  poll({});
  EXPECT_EQ(rest->count(eventKey("event-1")), 2u) << "it is no longer open";
}

TEST_F(Openadr3AdapterTest, ListedEventPastItsEndIsCompleted) {
  registerAdapter();
  auto event = fixtures::simpleEvent("event-1", "2026-12-08T10:30:00Z",
                                     "PT30M", {1});
  event["intervalPeriod"]["randomizeStart"] = "PT15M";
  poll({event});

  clock = start + 65min;
  EXPECT_FALSE(poll({event}).summary)
      << "its randomisation window is still open";
  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Pending);

  clock = start + 75min;
  EXPECT_EQ(poll({event}).summary,
            "Received events from the program (1 changed, 0 ignored)");
  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Completed);
  EXPECT_TRUE(logged("Event completed"));
  EXPECT_EQ(rest->count(eventKey("event-1")), 0u);

  EXPECT_FALSE(poll({event}).summary) << "a completed event stays so";
}

TEST_F(Openadr3AdapterTest, MissingEventAfterEndIsCompleted) {
  registerAdapter();
  poll({fixtures::simpleEvent("event-1", "2026-12-08T10:30:00Z", "PT30M",
                              {1})});
  clock = start + 2h;
  rest->on(eventKey("event-1"), notFound(), 404);

  poll({});

  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Completed);
  EXPECT_TRUE(logged("Event completed"));
}

TEST_F(Openadr3AdapterTest, CancelledEventListedAgainIsRevived) {
  registerAdapter();
  poll({upcoming()});
  store->setOpt(stored("event-1")->id, Opt::Out, OptSource::Operator);
  rest->queue(eventKey("event-1"), response(404, notFound()));
  poll({});
  ASSERT_EQ(stored("event-1")->status, ProgramStatus::Cancelled);

  const auto result = poll({upcoming()});

  EXPECT_EQ(result.summary,
            "Received events from the program (1 changed, 0 ignored)");
  const auto event = stored("event-1");
  EXPECT_EQ(event->modificationNumber, 1);
  EXPECT_EQ(event->status, ProgramStatus::Pending);
  EXPECT_EQ(event->opt, Opt::Out) << "the operator's opt out is kept";
  EXPECT_EQ(event->optSource, OptSource::Operator);
}

TEST_F(Openadr3AdapterTest, RefusedModificationRevertedIsRevived) {
  registerAdapter();
  poll({upcoming()});

  poll({upcoming("event-1", {1, 7})});
  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Cancelled);
  EXPECT_TRUE(detail("event-1").refused);
  EXPECT_TRUE(logged("Event event-1 was changed by the program in a way this "
                     "connection cannot act on (SIMPLE in interval 1: level 7 "
                     "is not 0, 1, 2 or 3); it is no longer acted on"));

  const auto result = poll({upcoming()});

  EXPECT_EQ(result.summary,
            "Received events from the program (1 changed, 0 ignored)");
  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Pending);
  EXPECT_EQ(stored("event-1")->modificationNumber, 1);
  EXPECT_FALSE(detail("event-1").refused);
}

TEST_F(Openadr3AdapterTest, RefusedKnownEventIsNotLoggedAgainAfterRestart) {
  registerAdapter();
  poll({upcoming()});
  poll({upcoming("event-1", {1, 7})});
  const auto before = activity();

  // A new process resumes the registration.
  adapter = makeAdapter();
  ConnectionState state;
  state.registration = Registration::Registered;
  state.registrationId = "ven-1";
  list(programs, {fixtures::program()});
  ASSERT_TRUE(adapter->resume(state, *sink));

  EXPECT_FALSE(poll({upcoming("event-1", {1, 7})}).summary);
  EXPECT_EQ(activity(), before);
  EXPECT_EQ(rest->count(eventKey("event-1")), 0u);
}

TEST_F(Openadr3AdapterTest, EventsOfOtherProgramsAreSkipped) {
  registerAdapter();
  auto noId = upcoming("event-3");
  noId.erase("id");
  auto badId = upcoming("event-4");
  badId["id"] = "event 4";

  const auto result =
      poll({fixtures::simpleEvent("event-2", "2026-12-08T11:00:00.000Z",
                                  "PT1H", {1}, "program-2"),
            noId, badId, json("event-5")});

  EXPECT_FALSE(result.summary);
  EXPECT_TRUE(store->openProgramEvents().empty());
  EXPECT_TRUE(activity().empty());
}

TEST_F(Openadr3AdapterTest, UntargetedOrForeignEventsAreFiltered) {
  registerAdapter();
  auto foreign = upcoming("event-2");
  foreign["targets"] =
      json::array({fixtures::target("VEN_NAME", {"other-ven"})});
  auto ours = upcoming("event-3");
  ours["targets"] = json::array({fixtures::target("VEN_NAME", {"site-ven"})});

  const auto result = poll({upcoming("event-1"), foreign, ours});

  EXPECT_EQ(result.summary,
            "Received events from the program (2 changed, 0 ignored)");
  EXPECT_TRUE(stored("event-1"));
  EXPECT_FALSE(stored("event-2"));
  EXPECT_TRUE(stored("event-3"));
}

TEST_F(Openadr3AdapterTest, EventNoLongerTargetingUsEnds) {
  registerAdapter();
  poll({upcoming()});

  auto retargeted = upcoming();
  retargeted["targets"] =
      json::array({fixtures::target("VEN_NAME", {"other-ven"})});
  const auto result = poll({retargeted});

  EXPECT_EQ(result.summary,
            "Received events from the program (1 changed, 0 ignored)");
  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Cancelled);
  EXPECT_TRUE(logged("Event event-1 no longer targets this VEN"));

  EXPECT_FALSE(poll({retargeted}).summary);
}

TEST_F(Openadr3AdapterTest, IdentityChangeReevaluatesKnownEvents) {
  const auto grouped = fixtures::ven(
      "ven-1", "site-ven", {fixtures::target("GROUP", {"north"})});
  rest->on(ven, grouped.dump());
  list(programs, {fixtures::program()});
  list(vens, {grouped});
  adapter->registerConnection(*sink);
  auto event = upcoming();
  event["targets"] = json::array({fixtures::target("GROUP", {"north"})});
  poll({event, upcoming("event-2")});
  ASSERT_TRUE(stored("event-1"));

  // The utility moves the VEN to another group.
  rest->on(ven, fixtures::ven().dump());
  const auto result = poll({event, upcoming("event-2")});

  EXPECT_EQ(result.summary,
            "Received events from the program (1 changed, 0 ignored)");
  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Cancelled);
  EXPECT_EQ(stored("event-2")->status, ProgramStatus::Pending)
      << "an untargeted event is not affected";
  EXPECT_EQ(stored("event-2")->modificationNumber, 0);
}

TEST_F(Openadr3AdapterTest, RefusedNewEventIsNotStoredAndLoggedOnce) {
  registerAdapter();
  const auto event = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, {fixtures::payload("SIMPLE", {1}),
                              fixtures::payload("IMPORT_CAPACITY_LIMIT",
                                                {5})})});

  auto result = poll({event});

  EXPECT_EQ(result.summary,
            "Received events from the program (0 changed, 1 ignored)");
  EXPECT_FALSE(stored("event-1"));
  EXPECT_EQ(activity(),
            std::vector<std::string>{
                "Ignored event event-1 from the program: "
                "IMPORT_CAPACITY_LIMIT is not accepted by this connection"});

  result = poll({event});
  EXPECT_FALSE(result.summary);
  EXPECT_EQ(activity().size(), 1u);

  auto changed = event;
  changed["eventName"] = "Renamed";
  EXPECT_EQ(poll({changed}).summary,
            "Received events from the program (0 changed, 1 ignored)")
      << "a new version is reported";
  EXPECT_EQ(activity().size(), 2u);
}

TEST_F(Openadr3AdapterTest, EventWithNulCharacterIsRefusedNotStored) {
  registerAdapter();
  // PostgreSQL cannot store a NUL in text or jsonb, so storing the event
  // would fail on every poll.
  auto event = upcoming();
  event["eventName"] = std::string("bad\0name", 8);

  auto result = poll({event});

  EXPECT_EQ(result.summary,
            "Received events from the program (0 changed, 1 ignored)");
  EXPECT_FALSE(stored("event-1"));
  EXPECT_EQ(activity(),
            std::vector<std::string>{
                "Ignored event event-1 from the program: it contains a NUL "
                "character (\\u0000), which cannot be stored"});
  EXPECT_FALSE(poll({event}).summary) << "logged once";

  // A stored event changed to have one is ended, with its version kept.
  poll({upcoming("event-2")});
  auto changed = upcoming("event-2");
  changed["extra"] = {{std::string("key\0", 4), 1}};
  result = poll({changed});
  EXPECT_EQ(result.summary,
            "Received events from the program (1 changed, 0 ignored)");
  EXPECT_EQ(stored("event-2")->status, ProgramStatus::Cancelled);
  EXPECT_EQ(stored("event-2")->modificationNumber, 0);
  EXPECT_EQ(detail("event-2").detail.event, upcoming("event-2"));
  EXPECT_TRUE(detail("event-2").refused);
}

TEST_F(Openadr3AdapterTest, RefusedVersionOfAStoredEventEndsItAfterAll) {
  registerAdapter();
  const auto refused = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, {fixtures::payload("SIMPLE", {1}),
                              fixtures::payload("PRICE", {0.3})})});
  poll({refused});
  ASSERT_FALSE(stored("event-1"));
  poll({upcoming()});
  ASSERT_EQ(stored("event-1")->status, ProgramStatus::Pending);

  // The utility goes back to the version refused when the event was new.
  const auto result = poll({refused});

  EXPECT_EQ(result.summary,
            "Received events from the program (1 changed, 0 ignored)");
  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Cancelled);
  EXPECT_TRUE(detail("event-1").refused);
  EXPECT_TRUE(logged("Event event-1 was changed by the program in a way this "
                     "connection cannot act on (PRICE is not accepted by "
                     "this connection); it is no longer acted on"));
}

TEST_F(Openadr3AdapterTest, RefusedModificationEndsKnownEvent) {
  registerAdapter();
  poll({upcoming()});

  const auto refused = fixtures::event(
      "event-1", "2026-12-08T11:00:00Z", "PT1H",
      {fixtures::interval(0, {fixtures::payload("SIMPLE", {1}),
                              fixtures::payload("PRICE", {0.3})})});
  const auto result = poll({refused});

  EXPECT_EQ(result.summary,
            "Received events from the program (1 changed, 0 ignored)");
  const auto event = stored("event-1");
  EXPECT_EQ(event->status, ProgramStatus::Cancelled);
  EXPECT_EQ(event->modificationNumber, 0) << "the refused version is not "
                                             "stored";
  EXPECT_TRUE(logged("Event event-1 was changed by the program in a way this "
                     "connection cannot act on (PRICE is not accepted by "
                     "this connection); it is no longer acted on"));
  EXPECT_EQ(detail("event-1").detail.event, upcoming())
      << "the stored version is kept";
}

TEST_F(Openadr3AdapterTest, RefusalInterruptedBeforeTheEventEndsIsFinished) {
  registerAdapter();
  poll({upcoming()});
  const auto refused = upcoming("event-1", {1, 7});

  store->failOnce = {"setProgramStatus"};
  list(events, {refused});
  EXPECT_EQ(failure([&] { adapter->poll(*sink); }).kind(),
            AdapterError::Kind::Transient);
  ASSERT_EQ(stored("event-1")->status, ProgramStatus::Pending);

  poll({refused});

  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Cancelled);
  EXPECT_TRUE(detail("event-1").refused);
  EXPECT_TRUE(logged("Event withdrawn by the program"));
}

TEST_F(Openadr3AdapterTest, ReportsArePlannedAfterAnInterruptedPoll) {
  registerAdapter();
  auto event = upcoming();
  event["reportDescriptors"] = json::array({{{"payloadType", "USAGE"}}});

  store->failOnce = {"planReports"};
  list(events, {event});
  EXPECT_EQ(failure([&] { adapter->poll(*sink); }).kind(),
            AdapterError::Kind::Transient);
  ASSERT_TRUE(db->openadr3ReportsFor(connection).empty());

  poll({event});

  const auto reports = db->openadr3ReportsFor(connection);
  ASSERT_EQ(reports.size(), 1u);
  EXPECT_EQ(reports[0].status, ReportStatus::Skipped);
  EXPECT_TRUE(logged("Event event-1 asks for 1 report(s) this connection "
                     "will not send"));
  EXPECT_FALSE(poll({event}).summary);
}

TEST_F(Openadr3AdapterTest, WithdrawalInterruptedBeforeReportsIsFinished) {
  registerAdapter();
  poll({upcoming()});
  PlannedReport report;
  report.eventId = stored("event-1")->id;
  report.programId = "program-1";
  report.programEventId = "event-1";
  report.reportName = "event-1-d0-r0";
  report.payloadType = "USAGE";
  report.readingType = "DIRECT_READ";
  report.readyAt = start + 3h;
  report.dueAt = report.readyAt;
  store->planReports(report.eventId, {report});
  rest->on(eventKey("event-1"), notFound(), 404);

  store->failOnce = {"cancelPendingReports"};
  EXPECT_EQ(failure([&] { poll({}); }).kind(), AdapterError::Kind::Transient);

  poll({});

  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Cancelled);
  const auto reports = db->openadr3ReportsFor(connection);
  ASSERT_EQ(reports.size(), 1u);
  EXPECT_EQ(reports[0].status, ReportStatus::Cancelled);
  EXPECT_EQ(reports[0].message, "the program withdrew the event");
}

TEST_F(Openadr3AdapterTest, ExpiredHistoryIsSilent) {
  registerAdapter();
  const auto before = activity();

  const auto result =
      poll({fixtures::simpleEvent("event-1", "2026-12-07T10:00:00Z", "PT1H",
                                  {1}),
            fixtures::event("event-2", "2026-12-07T10:00:00Z", "PT1H",
                            {fixtures::interval(
                                0, {fixtures::payload("PRICE", {1})})})});

  EXPECT_FALSE(result.summary);
  EXPECT_FALSE(stored("event-1"));
  EXPECT_FALSE(stored("event-2"));
  EXPECT_EQ(activity(), before);
}

TEST_F(Openadr3AdapterTest, PagedEventsAreAllRead) {
  registerAdapter();
  std::vector<json> first;
  std::vector<json> second;
  for (int i = 0; i < 60; ++i) {
    (i < 50 ? first : second).push_back(upcoming("event-" + std::to_string(i)));
  }
  list(events, first);
  list(events, second);

  const auto result = adapter->poll(*sink);

  EXPECT_EQ(result.summary,
            "Received events from the program (60 changed, 0 ignored)");
  EXPECT_EQ(store->openProgramEvents().size(), 60u);
  const auto pages = rest->requestsTo(events);
  ASSERT_EQ(pages.size(), 3u);
  EXPECT_EQ(pages[1].target, fixtures::basePath +
                                 "/events?programID=program-1&skip=50&"
                                 "limit=50");
  EXPECT_EQ(pages[2].target, fixtures::basePath +
                                 "/events?programID=program-1&skip=60&"
                                 "limit=50");
}

TEST_F(Openadr3AdapterTest, IncompleteEventListingIsNotedOnce) {
  registerAdapter();
  // A VTN that ignores skip repeats its first page.
  list(events, {upcoming()});

  const auto result = poll({upcoming()});

  EXPECT_EQ(result.summary,
            "Received events from the program (1 changed, 0 ignored); the "
            "VTN's event list could not be read completely (the VTN repeated "
            "a page), so events missing from it are confirmed one at a time");
  EXPECT_TRUE(stored("event-1"));

  list(events, {upcoming()});
  EXPECT_FALSE(poll({upcoming()}).summary) << "the note is given once";
}

// ---------------------------------------------------------------------------
// Registration loss and errors

TEST_F(Openadr3AdapterTest, VenGoneCancelsRegistration) {
  registerAdapter();
  poll({upcoming()});
  rest->on(ven, notFound(), 404);
  const auto listings = rest->count(events);

  const auto result = adapter->poll(*sink);

  EXPECT_EQ(result.outcome, PollOutcome::RegistrationCancelled);
  EXPECT_EQ(result.summary, "The VTN no longer has VEN site-ven");
  EXPECT_EQ(rest->count(events), listings) << "events are not listed";
  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Pending)
      << "open events are reconciled by a later registration's polls";
  EXPECT_EQ(failure([&] { adapter->poll(*sink); }).kind(),
            AdapterError::Kind::Transient);

  // A ven object that is another VEN's is as good as gone.
  registerAdapter();
  rest->on(ven, fixtures::ven("ven-1", "another-ven").dump());
  EXPECT_EQ(adapter->poll(*sink).outcome, PollOutcome::RegistrationCancelled);
}

TEST_F(Openadr3AdapterTest, ProgramGoneRequestsReregistration) {
  registerAdapter();
  rest->on(program, notFound(), 404);

  const auto result = adapter->poll(*sink);

  EXPECT_EQ(result.outcome, PollOutcome::ReregistrationRequested);
  EXPECT_EQ(result.summary,
            "The VTN no longer has program site-program under id program-1");
  EXPECT_EQ(rest->count(events), 0u);

  // The BL recreated the program under another id.
  list(programs, {fixtures::program("program-2")});
  list(vens, {fixtures::ven()});
  adapter->registerConnection(*sink);
  rest->on("GET " + fixtures::basePath + "/programs/program-2",
           fixtures::program("program-2").dump());
  poll({fixtures::simpleEvent("event-1", "2026-12-08T11:00:00.000Z", "PT1H",
                              {1}, "program-2")});
  EXPECT_EQ(rest->requestsTo(events)[0].target,
            fixtures::basePath +
                "/events?programID=program-2&skip=0&limit=50");
  EXPECT_TRUE(stored("event-1"));
}

TEST_F(Openadr3AdapterTest, ListingErrorIsTransientAndChangesNothing) {
  registerAdapter();
  poll({upcoming()});
  const auto before = activity();
  rest->queue(events,
              response(503, fixtures::problem(503, "Service Unavailable")));

  const auto error = failure([&] { adapter->poll(*sink); });

  EXPECT_EQ(error.kind(), AdapterError::Kind::Transient);
  EXPECT_STREQ(error.what(),
               "GET /events gave 503: Service Unavailable");
  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Pending);
  EXPECT_EQ(activity(), before);
  EXPECT_EQ(rest->count(eventKey("event-1")), 0u);
}

// ---------------------------------------------------------------------------
// Behaviour

TEST_F(Openadr3AdapterTest, TokenExpiryMidPollRefetches) {
  rest->on(token, fixtures::tokenResponse("token-1", 600));
  registerAdapter();
  EXPECT_EQ(rest->count(token), 1u);

  // Past the token's refresh time: the poll fetches another first.
  clock += 10min;
  poll({upcoming()});
  EXPECT_EQ(rest->count(token), 2u);
  EXPECT_TRUE(stored("event-1"));

  // The VTN refuses the token midway through a poll.
  rest->on(token, fixtures::tokenResponse("token-2", 600));
  rest->queue(events, response(401, fixtures::problem(401, "Unauthorized")));
  poll({upcoming("event-2")});
  EXPECT_EQ(rest->count(token), 3u);
  EXPECT_TRUE(stored("event-2"));
  const auto listings = rest->requestsTo(events);
  const auto &retried = listings[listings.size() - 2];
  EXPECT_NE(std::find(retried.headers.begin(), retried.headers.end(),
                      "Authorization: Bearer token-2"),
            retried.headers.end());
}

TEST_F(Openadr3AdapterTest, RespondDoesNothing) {
  registerAdapter();
  poll({upcoming()});
  const auto before = rest->requests.size();

  adapter->respond(*stored("event-1"), Opt::Out, *sink);

  EXPECT_EQ(rest->requests.size(), before);
  EXPECT_TRUE(db->responsesFor(stored("event-1")->id).empty());
}

TEST_F(Openadr3AdapterTest, NoRequestedPollInterval) {
  EXPECT_FALSE(adapter->requestedPollInterval());
  EXPECT_TRUE(adapter->jittersPolls());
  EXPECT_FALSE(registerAdapter().pollIntervalSeconds);
  EXPECT_FALSE(adapter->requestedPollInterval());
}

TEST_F(Openadr3AdapterTest, DescribesClientAsVen) {
  EXPECT_EQ(adapter->describeClient("site-ven"), "VEN site-ven");
  EXPECT_EQ(adapter->describeParticipation(Participation::Paused, Opt::In),
            "Participation paused. New events will be opted out here; "
            "OpenADR 3 has no opt answers, so the program is not told.");
  EXPECT_EQ(adapter->describeParticipation(Participation::Active, Opt::In),
            "Participation resumed. New events will be opted in here.");
}

TEST_F(Openadr3AdapterTest, ExchangeNeverCarriesSecretOrToken) {
  registerAdapter();
  const auto registration = adapter->takeExchange();
  ASSERT_TRUE(registration.is_array());
  EXPECT_EQ(registration[0]["direction"], "to_program");
  EXPECT_EQ(registration[0]["format"], "json");
  EXPECT_EQ(registration[0]["url"], fixtures::base + "/auth/token");

  poll({upcoming()});
  const auto polled = adapter->takeExchange();
  ASSERT_TRUE(polled.is_array());
  EXPECT_TRUE(adapter->takeExchange().is_null()) << "taking it clears it";

  for (const auto &exchange : {registration, polled}) {
    const auto text = exchange.dump();
    EXPECT_EQ(text.find(secret), std::string::npos);
    EXPECT_EQ(text.find("token-1"), std::string::npos);
    EXPECT_EQ(text.find("Authorization"), std::string::npos);
  }
  EXPECT_NE(registration.dump().find("client_secret=[redacted]"),
            std::string::npos);
}
