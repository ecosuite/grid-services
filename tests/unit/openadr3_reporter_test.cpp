#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <stdexcept>

#include "core/event_sink.hpp"
#include "core/logging.hpp"
#include "protocols/openadr3/openadr3_adapter.hpp"
#include "support/fake_datum_reader.hpp"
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

const std::string token = "POST " + fixtures::basePath + "/auth/token";
const std::string programs = "GET " + fixtures::basePath + "/programs";
const std::string program = "GET " + fixtures::basePath + "/programs/program-1";
const std::string vens = "GET " + fixtures::basePath + "/vens";
const std::string ven = "GET " + fixtures::basePath + "/vens/ven-1";
const std::string events = "GET " + fixtures::basePath + "/events";
const std::string postReport = "POST " + fixtures::basePath + "/reports";
const std::string listReports = "GET " + fixtures::basePath + "/reports";

RestScript::Response response(long status, std::string body) {
  return {status, std::move(body), {}, std::nullopt};
}

// 2026-12-08T10:00:00Z, when the events below start.
const Timestamp tenAm{std::chrono::sys_days{std::chrono::year{2026} /
                                            std::chrono::December / 8} +
                      10h};
// When the whole-event report of event() is ready: the end of its two
// 5-minute intervals, and the default 20 s to settle.
const Timestamp ready = tenAm + 10min + 20s;

const datum::NodeId node = 7;
const std::string meter = "/site/meter";

json usage() { return {{"payloadType", "USAGE"}, {"units", "KWH"}}; }

json perInterval() {
  return {{"payloadType", "USAGE"},
          {"startInterval", 0},
          {"numIntervals", 1},
          {"frequency", 1},
          {"repeat", -1}};
}

// SIMPLE intervals of 5 minutes from 10:00, one per level, asking for
// `descriptors`.
json event(const std::vector<json> &descriptors = {usage()},
           const std::string &id = "event-1",
           const std::vector<int> &levels = {1, 1}) {
  auto object = fixtures::simpleEvent(id, "2026-12-08T10:00:00.000Z", "PT5M",
                                      levels);
  object["reportDescriptors"] = descriptors;
  return object;
}

TelemetryPoint energyPoint() {
  TelemetryPoint point;
  point.pointId = "site-energy";
  point.item.kind = "energy_real";
  point.item.units = "Wh";
  point.source.nodeId = node;
  point.source.sourceId = meter;
  point.source.property = "wattHours";
  point.source.propertyClass = datum::PropertyClass::Accumulating;
  point.source.reduce = datum::Reduce::Difference;
  return point;
}

// Sends through ScriptedRest, after calling the test's hook, if it has one.
class HookedRest : public http::HttpClient {
public:
  HookedRest(std::shared_ptr<RestScript> script,
             const std::function<void(const http::Request &)> *hook)
      : rest_(std::move(script)), hook_(hook) {}

  http::Response send(const http::Request &request) override {
    if (*hook_) {
      (*hook_)(request);
    }
    return rest_.send(request);
  }

private:
  ScriptedRest rest_;
  const std::function<void(const http::Request &)> *hook_;
};

class Openadr3ReporterTest : public ::testing::Test {
protected:
  void SetUp() override {
    ConnectionConfig config;
    config.protocol = "openadr3";
    connection = db->addConnection(config);
    store = std::make_unique<MemoryRunnerStore>(db, connection);
    sink = std::make_unique<StoreEventSink>(*store, Opt::In, *log);

    settings.vtnUrl = fixtures::base;
    settings.oauthClientId = "site-client";
    settings.venName = "site-ven";
    settings.programName = "site-program";

    rest->on(token, fixtures::tokenResponse());
    rest->on(programs, "[]");
    rest->on(vens, "[]");
    rest->on(events, "[]");
    rest->on(listReports, "[]");
    rest->on(program, fixtures::program().dump());
    rest->on(ven, fixtures::ven().dump());
    rest->on(postReport, report("report-1").dump(), 201);
    adapter = makeAdapter();
  }

  // Starts again from nothing, for a test that tries several outcomes.
  void reset() {
    db = std::make_shared<MemoryDatabase>();
    rest = std::make_shared<RestScript>();
    reader = std::make_shared<FakeDatumReader>();
    beforeSend = nullptr;
    clock = tenAm - 10min;
    adapter.reset();
    sink.reset();
    store.reset();
    SetUp();
  }

  ReportSetup reports() const {
    return {bindReportPoints({{"USAGE", "DIRECT_READ", "meter-1",
                               "site-energy"}},
                             {energyPoint()}),
            reader};
  }

  std::unique_ptr<Openadr3Adapter>
  makeAdapter(std::optional<ReportSetup> setup = std::nullopt) {
    return std::make_unique<Openadr3Adapter>(
        db->connections.at(connection), settings,
        ClientCredentials{fixtures::base + "/auth/token", "site-client",
                          "s3cr3t", std::nullopt},
        std::make_unique<HookedRest>(rest, &beforeSend), *store,
        setup ? *setup : reports(), [this] { return clock; }, options);
  }

  json report(const std::string &id,
              const std::string &name = "event-1-d0-r0") const {
    return fixtures::report(id, name, "event-1");
  }

  void list(const std::string &key, const std::vector<json> &items) {
    rest->queue(key, response(200, json(items).dump()));
  }

  void registerAdapter(const json &listedProgram = fixtures::program()) {
    list(programs, {listedProgram});
    list(vens, {fixtures::ven()});
    adapter->registerConnection(*sink);
  }

  PollResult poll(const std::vector<json> &listed) {
    list(events, listed);
    return adapter->poll(*sink);
  }

  // Registers and stores event(), which plans its report.
  void planned(const json &listed = event()) {
    registerAdapter();
    poll({listed});
  }

  // The wattHours meter reading every 5 minutes from 9:55 to 10:10, so the
  // intervals used 1234 Wh and 1500 Wh.
  void meterReadings() {
    double reading = 0;
    for (const auto &[at, used] :
         std::vector<std::pair<Timestamp, double>>{{tenAm - 5min, 500},
                                                   {tenAm, 500},
                                                   {tenAm + 5min, 1234},
                                                   {tenAm + 10min, 1500}}) {
      reading += used;
      reader->add(node, meter, {at, {{"wattHours", reading}}});
    }
  }

  // Runs due work, returning the error it throws, if any.
  std::optional<AdapterError> runDueWork() {
    try {
      adapter->runDueWork(*sink);
    } catch (const AdapterError &error) {
      return error;
    }
    return std::nullopt;
  }

  std::vector<ReportRow> rows() const {
    return db->openadr3ReportsFor(connection);
  }

  ReportRow row(std::size_t i = 0) const {
    const auto all = rows();
    EXPECT_GT(all.size(), i);
    return all.size() > i ? all[i] : ReportRow{};
  }

  std::vector<ReportDelivery> deliveries() const {
    return db->reportDeliveriesFor(connection);
  }

  std::optional<KnownEvent> stored(const std::string &id) {
    return store->findProgramEvent(id);
  }

  bool logged(const std::string &text) const {
    const auto messages = db->activityMessages(connection);
    return std::any_of(messages.begin(), messages.end(),
                       [&](const std::string &message) {
                         return message.find(text) != std::string::npos;
                       });
  }

  Timestamp clock = tenAm - 10min;
  Openadr3Settings settings;
  Openadr3Options options;
  std::shared_ptr<MemoryDatabase> db = std::make_shared<MemoryDatabase>();
  std::shared_ptr<RestScript> rest = std::make_shared<RestScript>();
  std::shared_ptr<FakeDatumReader> reader =
      std::make_shared<FakeDatumReader>();
  std::function<void(const http::Request &)> beforeSend;
  std::shared_ptr<spdlog::logger> log = makeLogger("test");
  ConnectionId connection = 0;
  std::unique_ptr<MemoryRunnerStore> store;
  std::unique_ptr<StoreEventSink> sink;
  std::unique_ptr<Openadr3Adapter> adapter;
};

} // namespace

TEST_F(Openadr3ReporterTest, SendsDueReport) {
  planned();
  meterReadings();
  ASSERT_EQ(rows().size(), 1u);
  EXPECT_EQ(row().status, ReportStatus::Pending);
  EXPECT_EQ(row().dueAt, ready);

  clock = ready;
  EXPECT_FALSE(runDueWork());

  const auto posts = rest->requestsTo(postReport);
  ASSERT_EQ(posts.size(), 1u);
  EXPECT_EQ(json::parse(posts[0].body), json::parse(R"({
    "programID": "program-1", "eventID": "event-1", "clientName": "site-ven",
    "reportName": "event-1-d0-r0",
    "payloadDescriptors": [{"objectType": "REPORT_PAYLOAD_DESCRIPTOR",
                            "payloadType": "USAGE",
                            "readingType": "DIRECT_READ", "units": "KWH"}],
    "resources": [{"resourceName": "meter-1", "intervals": [
      {"id": 0, "intervalPeriod": {"start": "2026-12-08T10:00:00.000Z",
                                   "duration": "PT5M"},
       "payloads": [{"type": "USAGE", "values": [1.234]},
                    {"type": "DATA_QUALITY", "values": ["OK"]}]},
      {"id": 1, "intervalPeriod": {"start": "2026-12-08T10:05:00.000Z",
                                   "duration": "PT5M"},
       "payloads": [{"type": "USAGE", "values": [1.5]},
                    {"type": "DATA_QUALITY", "values": ["OK"]}]}]}]})"));

  const auto sent = row();
  EXPECT_EQ(sent.status, ReportStatus::Sent);
  EXPECT_EQ(sent.attempts, 1);
  EXPECT_FALSE(sent.outcomeUnknown);
  EXPECT_EQ(sent.vtnReportId, "report-1");
  EXPECT_FALSE(sent.message);

  const auto delivered = deliveries();
  ASSERT_EQ(delivered.size(), 1u);
  const auto &delivery = delivered[0];
  EXPECT_TRUE(delivery.ok);
  EXPECT_EQ(delivery.report, "event-1-d0-r0");
  EXPECT_FALSE(delivery.programRequestId);
  EXPECT_EQ(delivery.responseCode, "201");
  EXPECT_EQ(delivery.intervalStart, tenAm);
  EXPECT_EQ(delivery.intervalEnd, tenAm + 10min);
  ASSERT_EQ(delivery.payload.size(), 2u);
  EXPECT_EQ(delivery.payload[0]["rid"], "meter-1/USAGE");
  EXPECT_EQ(delivery.payload[0]["point_id"], "site-energy");
  EXPECT_EQ(delivery.payload[0]["interval_id"], 0);
  EXPECT_EQ(delivery.payload[0]["dtstart"], "2026-12-08T10:00:00.000Z");
  EXPECT_EQ(delivery.payload[0]["duration_seconds"], 300);
  EXPECT_DOUBLE_EQ(delivery.payload[0]["value"].get<double>(), 1.234);
  EXPECT_EQ(delivery.payload[0]["units"], "KWH");
  EXPECT_EQ(delivery.payload[0]["quality"], "good");
  EXPECT_EQ(delivery.payload[0]["source"]["property"], "wattHours");
  EXPECT_DOUBLE_EQ(delivery.payload[1]["value"].get<double>(), 1.5);
  ASSERT_EQ(delivery.reads.size(), 2u);
  EXPECT_EQ(delivery.reads[0]["kind"], "most_recent");
  EXPECT_EQ(delivery.reads[1]["kind"], "list");
  EXPECT_EQ(delivery.reads[1]["datum_count"], 4);
  ASSERT_EQ(reader->listCalls.size(), 1u);
  EXPECT_EQ(reader->listCalls[0].start, tenAm - 5min);
  EXPECT_EQ(reader->listCalls[0].end, tenAm + 10min + 1s);

  ASSERT_TRUE(delivery.exchange.is_array());
  ASSERT_EQ(delivery.exchange.size(), 2u);
  EXPECT_EQ(delivery.exchange[0]["direction"], "to_program");
  EXPECT_EQ(delivery.exchange[0]["format"], "json");
  EXPECT_EQ(delivery.exchange[0]["method"], "POST");
  EXPECT_EQ(delivery.exchange[0]["url"], fixtures::base + "/reports");
  EXPECT_EQ(json::parse(delivery.exchange[0]["body"].get<std::string>()),
            json::parse(posts[0].body));
  EXPECT_EQ(delivery.exchange[1]["direction"], "from_program");
  EXPECT_EQ(delivery.exchange[1]["status"], 201);

  EXPECT_FALSE(adapter->dueWorkIn());
  rest->requests.clear();
  EXPECT_FALSE(runDueWork());
  EXPECT_TRUE(rest->requests.empty()) << "a sent report is not sent again";
}

TEST_F(Openadr3ReporterTest, MarksOutcomeUnknownBeforePosting) {
  planned();
  meterReadings();
  clock = ready;
  std::optional<ReportRow> inFlight;
  beforeSend = [&](const http::Request &request) {
    if (request.method == http::Method::Post &&
        request.url == fixtures::base + "/reports") {
      inFlight = db->openadr3ReportsFor(connection).at(0);
    }
  };

  EXPECT_FALSE(runDueWork());

  ASSERT_TRUE(inFlight);
  EXPECT_EQ(inFlight->status, ReportStatus::Pending);
  EXPECT_EQ(inFlight->attempts, 1);
  EXPECT_TRUE(inFlight->outcomeUnknown);
  ASSERT_TRUE(inFlight->dueAt);
  EXPECT_GT(*inFlight->dueAt, clock);
  EXPECT_EQ(inFlight->message, "sending");
  EXPECT_EQ(row().status, ReportStatus::Sent);
}

TEST_F(Openadr3ReporterTest, WaitsForDatumsThenSendsMissingAfterTheWait) {
  planned();
  clock = ready;

  EXPECT_FALSE(runDueWork());

  EXPECT_EQ(rest->count(postReport), 0u);
  EXPECT_TRUE(deliveries().empty()) << "waiting is not a delivery";
  auto waiting = row();
  EXPECT_EQ(waiting.status, ReportStatus::Pending);
  EXPECT_EQ(waiting.attempts, 0);
  EXPECT_FALSE(waiting.outcomeUnknown);
  EXPECT_EQ(waiting.dueAt, ready + 30s);
  EXPECT_EQ(waiting.message, "waiting for datums");
  EXPECT_EQ(adapter->dueWorkIn(), 30s);

  // A datum from before the end is not enough either.
  reader->add(node, meter, {tenAm + 9min, {{"wattHours", 1}}});
  clock = ready + 30s;
  EXPECT_FALSE(runDueWork());
  EXPECT_EQ(rest->count(postReport), 0u);
  EXPECT_EQ(row().dueAt, ready + 60s);

  // After the wait, what there is is sent, as missing.
  reader = std::make_shared<FakeDatumReader>();
  adapter = makeAdapter();
  registerAdapter();
  clock = ready + options.reportDatumWait;
  EXPECT_FALSE(runDueWork());

  const auto posts = rest->requestsTo(postReport);
  ASSERT_EQ(posts.size(), 1u);
  const auto body = json::parse(posts[0].body);
  for (const auto &interval : body["resources"][0]["intervals"]) {
    EXPECT_EQ(interval["payloads"],
              json::array({fixtures::payload("DATA_QUALITY",
                                             json::array({"MISSING"}))}))
        << "no value is made up";
  }
  EXPECT_EQ(row().status, ReportStatus::Sent);
  const auto delivered = deliveries();
  ASSERT_EQ(delivered.size(), 1u);
  EXPECT_TRUE(delivered[0].payload[0]["value"].is_null());
  EXPECT_EQ(delivered[0].payload[0]["quality"], "no_value");
}

TEST_F(Openadr3ReporterTest, FailedReadIsRetriedNotSentAsMissing) {
  planned();
  meterReadings();
  // SolarNetwork shows the datums have arrived, then fails to list them.
  reader->listFailure = "SolarNetwork gave 503";
  clock = ready;

  const auto error = runDueWork();

  ASSERT_TRUE(error);
  EXPECT_EQ(error->kind(), AdapterError::Kind::Transient);
  EXPECT_STREQ(error->what(), "report event-1-d0-r0: SolarNetwork could not "
                              "be read: SolarNetwork gave 503");
  EXPECT_EQ(rest->count(postReport), 0u) << "a report once sent is final";
  EXPECT_TRUE(deliveries().empty());
  const auto retrying = row();
  EXPECT_EQ(retrying.status, ReportStatus::Pending);
  EXPECT_EQ(retrying.attempts, 1);
  EXPECT_FALSE(retrying.outcomeUnknown);
  EXPECT_EQ(retrying.dueAt, ready + 60s);
  EXPECT_EQ(retrying.message, "retrying: SolarNetwork could not be read: "
                              "SolarNetwork gave 503");

  // Once it reads, the values are sent.
  reader->listFailure.reset();
  clock = ready + 60s;
  EXPECT_FALSE(runDueWork());
  const auto posts = rest->requestsTo(postReport);
  ASSERT_EQ(posts.size(), 1u);
  const auto intervals =
      json::parse(posts[0].body)["resources"][0]["intervals"];
  EXPECT_EQ(intervals[0]["payloads"][0],
            fixtures::payload("USAGE", json::array({1.234})));
  EXPECT_EQ(row().status, ReportStatus::Sent);

  // An outage past the wait for datums is retried too.
  reset();
  planned();
  meterReadings();
  reader->failure = "SolarNetwork is down";
  clock = ready + options.reportDatumWait;
  EXPECT_TRUE(runDueWork());
  EXPECT_EQ(rest->count(postReport), 0u);
  EXPECT_EQ(row().status, ReportStatus::Pending);
  EXPECT_EQ(row().message, "retrying: SolarNetwork could not be read: "
                           "SolarNetwork is down");
}

TEST_F(Openadr3ReporterTest, ConflictCountsAsSent) {
  planned();
  meterReadings();
  rest->queue(postReport, response(409, fixtures::problem(409, "Conflict")));
  list(listReports, {report("report-7")});
  clock = ready;

  EXPECT_FALSE(runDueWork());

  EXPECT_EQ(rest->count(listReports), 2u) << "a page, then the empty one";
  const auto sent = row();
  EXPECT_EQ(sent.status, ReportStatus::Sent);
  EXPECT_FALSE(sent.outcomeUnknown);
  EXPECT_EQ(sent.vtnReportId, "report-7");
  EXPECT_EQ(sent.message, "the VTN already has this report");
  const auto delivered = deliveries();
  ASSERT_EQ(delivered.size(), 1u);
  EXPECT_TRUE(delivered[0].ok);
  EXPECT_EQ(delivered[0].responseCode, "409");
  EXPECT_EQ(delivered[0].exchange.size(), 6u)
      << "the post, then the lookup's two pages";
}

TEST_F(Openadr3ReporterTest, ConflictOverAnotherVensReportFails) {
  planned();
  meterReadings();
  // The VTN keeps report names unique among its VENs, and another VEN of
  // the event has posted this one.
  rest->queue(postReport, response(409, fixtures::problem(409, "Conflict")));
  list(listReports,
       {fixtures::report("report-5", "event-1-d0-r0", "event-1", "other-ven")});
  clock = ready;

  EXPECT_FALSE(runDueWork()) << "the VTN answered; nothing to retry";

  const auto failed = row();
  EXPECT_EQ(failed.status, ReportStatus::Failed);
  EXPECT_FALSE(failed.outcomeUnknown);
  EXPECT_FALSE(failed.vtnReportId);
  EXPECT_EQ(failed.message,
            "POST /reports gave 409: Conflict; the VTN has a report of this "
            "name, but does not list it as this VEN's");
  const auto delivered = deliveries();
  ASSERT_EQ(delivered.size(), 1u);
  EXPECT_FALSE(delivered[0].ok);
  EXPECT_EQ(delivered[0].responseCode, "409");

  // When the VTN's reports cannot be read, it is looked for again later.
  reset();
  planned();
  meterReadings();
  rest->queue(postReport, response(409, fixtures::problem(409, "Conflict")));
  rest->queue(listReports, response(500, fixtures::problem(500, "Broken")));
  clock = ready;

  EXPECT_TRUE(runDueWork());

  EXPECT_EQ(row().status, ReportStatus::Pending);
  EXPECT_TRUE(row().outcomeUnknown);
  ASSERT_EQ(deliveries().size(), 1u);
  EXPECT_EQ(deliveries()[0].responseCode, "409");
  EXPECT_EQ(deliveries()[0].message,
            "POST /reports gave 409: Conflict; looking for the report failed: "
            "GET /reports gave 500: Broken");

  list(listReports, {report("report-7")});
  clock = ready + 60s;
  EXPECT_FALSE(runDueWork());
  EXPECT_EQ(row().status, ReportStatus::Sent);
  EXPECT_EQ(row().vtnReportId, "report-7");
  EXPECT_EQ(rest->count(postReport), 1u);
}

TEST_F(Openadr3ReporterTest, BadRequestFails) {
  planned();
  meterReadings();
  rest->queue(postReport, response(400, fixtures::problem(400, "Bad Request",
                                                          "unknown event")));
  clock = ready;

  EXPECT_FALSE(runDueWork()) << "the VTN answered; nothing to retry";

  const auto failed = row();
  EXPECT_EQ(failed.status, ReportStatus::Failed);
  EXPECT_EQ(failed.attempts, 1);
  EXPECT_FALSE(failed.outcomeUnknown);
  EXPECT_EQ(failed.message,
            "POST /reports gave 400: Bad Request: unknown event");
  const auto delivered = deliveries();
  ASSERT_EQ(delivered.size(), 1u);
  EXPECT_FALSE(delivered[0].ok);
  EXPECT_EQ(delivered[0].responseCode, "400");
  EXPECT_TRUE(logged("A report was not delivered: POST /reports gave 400"));

  clock += 1h;
  EXPECT_FALSE(runDueWork());
  EXPECT_EQ(rest->count(postReport), 1u) << "failed is final";
}

TEST_F(Openadr3ReporterTest, TransientFailureRetriesWithBackoff) {
  options.reportRetryMax = 100s;
  adapter = makeAdapter();
  planned();
  meterReadings();
  rest->queue(postReport,
              response(503, fixtures::problem(503, "Unavailable")));
  rest->queue(postReport,
              response(503, fixtures::problem(503, "Unavailable")));
  rest->queue(postReport,
              response(503, fixtures::problem(503, "Unavailable")));
  clock = ready;

  auto error = runDueWork();
  ASSERT_TRUE(error);
  EXPECT_EQ(error->kind(), AdapterError::Kind::Transient);
  EXPECT_STREQ(error->what(), "report event-1-d0-r0: POST /reports gave 503: "
                              "Unavailable");
  auto retrying = row();
  EXPECT_EQ(retrying.status, ReportStatus::Pending);
  EXPECT_EQ(retrying.attempts, 1);
  EXPECT_TRUE(retrying.outcomeUnknown);
  EXPECT_EQ(retrying.dueAt, ready + 60s);
  EXPECT_EQ(retrying.message,
            "retrying: POST /reports gave 503: Unavailable");
  ASSERT_EQ(deliveries().size(), 1u);
  EXPECT_FALSE(deliveries()[0].ok);
  EXPECT_EQ(deliveries()[0].responseCode, "503");

  // Not due yet.
  clock = ready + 59s;
  EXPECT_FALSE(runDueWork());
  EXPECT_EQ(rest->count(postReport), 1u);

  clock = ready + 60s;
  EXPECT_TRUE(runDueWork());
  EXPECT_EQ(row().attempts, 2);
  EXPECT_EQ(row().dueAt, clock + 100s) << "120 s, capped";

  clock += 100s;
  EXPECT_TRUE(runDueWork());
  EXPECT_EQ(row().attempts, 3);
  EXPECT_EQ(row().dueAt, clock + 100s);

  clock += 100s;
  EXPECT_FALSE(runDueWork());
  EXPECT_EQ(row().status, ReportStatus::Sent);
  EXPECT_EQ(row().attempts, 4);
  EXPECT_EQ(rest->count(postReport), 4u);
  EXPECT_EQ(rest->count(listReports), 3u)
      << "each retry first looks for the report on the VTN";
}

TEST_F(Openadr3ReporterTest, FailingVtnPutsOffTheRestOfTheBatch) {
  planned(event({perInterval()}));
  meterReadings();
  ASSERT_EQ(rows().size(), 2u);
  rest->queue(postReport,
              {0, "", {}, AdapterError::transient("operation timed out")});
  // The VTN takes 30 s not to answer.
  beforeSend = [&](const http::Request &request) {
    if (request.method == http::Method::Post &&
        request.url == fixtures::base + "/reports") {
      clock += 30s;
    }
  };
  clock = ready;

  const auto error = runDueWork();

  ASSERT_TRUE(error);
  EXPECT_EQ(error->kind(), AdapterError::Kind::Transient);
  EXPECT_EQ(rest->count(postReport), 1u) << "the second is not tried";
  const auto tried = row(0);
  EXPECT_EQ(tried.attempts, 1);
  EXPECT_TRUE(tried.outcomeUnknown);
  EXPECT_EQ(tried.dueAt, ready + 30s + 60s) << "from when it failed";
  const auto held = row(1);
  EXPECT_EQ(held.status, ReportStatus::Pending);
  EXPECT_EQ(held.attempts, 0);
  EXPECT_FALSE(held.outcomeUnknown);
  EXPECT_EQ(held.dueAt, ready + 30s + 60s);
  EXPECT_EQ(held.message, "held back, as report event-1-d0-r0 could not be "
                          "sent: operation timed out");
  EXPECT_EQ(adapter->dueWorkIn(), 60s);

  // A report the VTN fails on alone does not hold the others back longer
  // than the shortest delay.
  rest->queue(postReport,
              {0, "", {}, AdapterError::transient("operation timed out")});
  beforeSend = nullptr;
  clock = ready + 90s;
  EXPECT_TRUE(runDueWork());
  EXPECT_EQ(row(0).attempts, 2);
  EXPECT_EQ(row(0).dueAt, clock + 120s);
  EXPECT_EQ(row(1).dueAt, clock + 60s);

  clock += 60s;
  EXPECT_FALSE(runDueWork());
  EXPECT_EQ(row(1).status, ReportStatus::Sent);
  EXPECT_EQ(row(0).status, ReportStatus::Pending);
}

TEST_F(Openadr3ReporterTest, OverdueReportFailsWithoutSending) {
  planned();
  meterReadings();
  clock = ready + 24h + 1s;

  EXPECT_FALSE(runDueWork());

  EXPECT_EQ(rest->count(postReport), 0u);
  EXPECT_TRUE(deliveries().empty());
  const auto failed = row();
  EXPECT_EQ(failed.status, ReportStatus::Failed);
  EXPECT_EQ(failed.attempts, 0);
  EXPECT_EQ(failed.message,
            "gave up: not sent within 24 h of the data being ready");
}

TEST_F(Openadr3ReporterTest, UnknownOutcomeChecksVtnBeforeRepost) {
  planned();
  meterReadings();
  rest->queue(postReport,
              response(503, fixtures::problem(503, "Unavailable")));
  clock = ready;
  ASSERT_TRUE(runDueWork());
  ASSERT_TRUE(row().outcomeUnknown);

  // The VTN took the first post after all.
  list(listReports, {report("report-0", "event-1-d0-r9"), report("report-7")});
  clock = ready + 60s;
  EXPECT_FALSE(runDueWork());

  // A page, then the empty page that ends the listing.
  const auto lookups = rest->requestsTo(listReports);
  ASSERT_EQ(lookups.size(), 2u);
  EXPECT_EQ(lookups[0].target,
            fixtures::basePath +
                "/reports?eventID=event-1&clientName=site-ven&skip=0&limit=50");
  EXPECT_EQ(rest->count(postReport), 1u) << "not posted again";
  const auto found = row();
  EXPECT_EQ(found.status, ReportStatus::Sent);
  EXPECT_EQ(found.vtnReportId, "report-7");
  EXPECT_FALSE(found.outcomeUnknown);
  EXPECT_EQ(found.message, "found on the VTN");
  EXPECT_EQ(found.attempts, 1);

  // Not found: posted again.
  reset();
  planned();
  meterReadings();
  rest->queue(postReport,
              response(503, fixtures::problem(503, "Unavailable")));
  clock = ready;
  ASSERT_TRUE(runDueWork());
  list(listReports, {report("report-0", "event-1-d0-r9")});
  clock = ready + 60s;

  EXPECT_FALSE(runDueWork());

  EXPECT_EQ(rest->count(listReports), 2u);
  EXPECT_EQ(rest->count(postReport), 2u);
  EXPECT_EQ(row().status, ReportStatus::Sent);
  EXPECT_EQ(row().vtnReportId, "report-1");
  EXPECT_FALSE(row().outcomeUnknown);
}

TEST_F(Openadr3ReporterTest, ReportOfAnotherVenOrEventIsNotTakenAsSent) {
  planned();
  meterReadings();
  rest->queue(postReport,
              response(503, fixtures::problem(503, "Unavailable")));
  clock = ready;
  ASSERT_TRUE(runDueWork());
  ASSERT_TRUE(row().outcomeUnknown);

  // Every VEN of the event uses the same report names, and this VTN does
  // not filter by client.
  list(listReports,
       {fixtures::report("report-5", "event-1-d0-r0", "event-1", "other-ven"),
        fixtures::report("report-6", "event-1-d0-r0", "event-9"),
        fixtures::report("report-8", "event-1-d0-r0", "event-1", "other-ven")
            .patch(json::parse(R"([{"op": "remove", "path": "/clientName"}])"))});
  clock = ready + 60s;

  EXPECT_FALSE(runDueWork());

  EXPECT_EQ(rest->count(postReport), 2u) << "posted, as the VTN lacks it";
  EXPECT_EQ(row().status, ReportStatus::Sent);
  EXPECT_EQ(row().vtnReportId, "report-1");
}

TEST_F(Openadr3ReporterTest, ModifiedEventReplansPendingKeepsSent) {
  planned(event({perInterval()}));
  meterReadings();
  ASSERT_EQ(rows().size(), 2u);
  clock = tenAm + 5min + 20s;
  EXPECT_FALSE(runDueWork());
  ASSERT_EQ(row(0).status, ReportStatus::Sent);
  ASSERT_EQ(row(1).status, ReportStatus::Pending);

  // The VTN adds a third interval.
  poll({event({perInterval()}, "event-1", {1, 1, 2})});
  EXPECT_EQ(stored("event-1")->modificationNumber, 1);

  const auto replanned = rows();
  ASSERT_EQ(replanned.size(), 3u);
  EXPECT_EQ(replanned[0].reportName, "event-1-d0-r0");
  EXPECT_EQ(replanned[0].status, ReportStatus::Sent);
  EXPECT_EQ(replanned[0].attempts, 1);
  EXPECT_EQ(replanned[0].vtnReportId, "report-1");
  EXPECT_EQ(replanned[1].reportName, "event-1-d0-r1");
  EXPECT_EQ(replanned[1].status, ReportStatus::Pending);
  EXPECT_EQ(replanned[1].dueAt, tenAm + 10min + 20s);
  EXPECT_EQ(replanned[2].reportName, "event-1-d0-r2");
  EXPECT_EQ(replanned[2].status, ReportStatus::Pending);
  EXPECT_EQ(replanned[2].dueAt, tenAm + 15min + 20s);
  EXPECT_EQ(replanned[2].intervals.size(), 1u);
  EXPECT_EQ(replanned[2].intervals[0].id, 2);

  // Asking for no reports any more drops those not sent.
  poll({event({}, "event-1", {1, 1, 2})});
  const auto dropped = rows();
  ASSERT_EQ(dropped.size(), 1u);
  EXPECT_EQ(dropped[0].status, ReportStatus::Sent);
}

TEST_F(Openadr3ReporterTest, CancelledEventCancelsPendingReports) {
  planned();
  rest->queue("GET " + fixtures::basePath + "/events/event-1",
              response(404, fixtures::problem(404, "Not Found")));

  poll({});

  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Cancelled);
  EXPECT_EQ(row().status, ReportStatus::Cancelled);
  EXPECT_EQ(row().message, "the program withdrew the event");
  EXPECT_FALSE(adapter->dueWorkIn());
  clock = ready;
  EXPECT_FALSE(runDueWork());
  EXPECT_EQ(rest->count(postReport), 0u);
}

TEST_F(Openadr3ReporterTest, RevivedEventRevivesCancelledReports) {
  planned();
  rest->queue("GET " + fixtures::basePath + "/events/event-1",
              response(404, fixtures::problem(404, "Not Found")));
  poll({});
  ASSERT_EQ(row().status, ReportStatus::Cancelled);

  poll({event()});

  EXPECT_EQ(stored("event-1")->status, ProgramStatus::Pending);
  ASSERT_EQ(rows().size(), 1u);
  EXPECT_EQ(row().status, ReportStatus::Pending);
  EXPECT_EQ(row().dueAt, ready);
  EXPECT_FALSE(row().message);

  meterReadings();
  clock = ready;
  EXPECT_FALSE(runDueWork());
  EXPECT_EQ(row().status, ReportStatus::Sent);
}

TEST_F(Openadr3ReporterTest, ReRegisteringKeepsReportsForOpenEvents) {
  planned();
  meterReadings();
  adapter->unregisterConnection(*sink);
  ASSERT_EQ(row().status, ReportStatus::Pending);

  registerAdapter();
  clock = ready;
  EXPECT_EQ(adapter->dueWorkIn(), 0ms);
  EXPECT_FALSE(runDueWork());

  EXPECT_EQ(rest->count(postReport), 1u);
  EXPECT_EQ(row().status, ReportStatus::Sent);
}

TEST_F(Openadr3ReporterTest, ReportOfAnotherProgramIsCancelled) {
  planned();
  meterReadings();
  adapter->unregisterConnection(*sink);
  registerAdapter(fixtures::program("program-2"));
  clock = ready;

  EXPECT_FALSE(runDueWork());

  EXPECT_EQ(rest->count(postReport), 0u);
  EXPECT_EQ(row().status, ReportStatus::Cancelled);
  EXPECT_EQ(row().message, "the connection now follows program program-2");
}

TEST_F(Openadr3ReporterTest, ReportWhosePointWasRemovedIsSkipped) {
  planned();
  meterReadings();
  // The connection restarts without the report point.
  adapter = makeAdapter(ReportSetup{{}, reader});
  registerAdapter();
  clock = ready;

  EXPECT_FALSE(runDueWork());

  EXPECT_EQ(rest->count(postReport), 0u);
  EXPECT_EQ(row().status, ReportStatus::Skipped);
  EXPECT_EQ(row().message,
            "report point USAGE/DIRECT_READ is no longer configured");
  EXPECT_FALSE(adapter->dueWorkIn());
}

TEST_F(Openadr3ReporterTest, AddingReportPointReplansSkippedReports) {
  adapter = makeAdapter(ReportSetup{});
  planned();
  ASSERT_EQ(rows().size(), 1u);
  EXPECT_EQ(row().status, ReportStatus::Skipped);
  EXPECT_EQ(row().message,
            "this connection has no report point for USAGE/DIRECT_READ");
  EXPECT_TRUE(logged("Event event-1 asks for 1 report(s) this connection "
                     "will not send: event-1-d0-r0: this connection has no "
                     "report point for USAGE/DIRECT_READ"));
  EXPECT_FALSE(adapter->dueWorkIn());

  // The connection restarts with the point.
  adapter = makeAdapter();
  registerAdapter();
  poll({event()});

  EXPECT_EQ(stored("event-1")->modificationNumber, 1);
  ASSERT_EQ(rows().size(), 1u);
  EXPECT_EQ(row().status, ReportStatus::Pending);
  EXPECT_EQ(row().dueAt, ready);
  EXPECT_EQ(row().resourceName, "meter-1");
}

TEST_F(Openadr3ReporterTest, EveryDueRowLeavesPendingOrInTheFuture) {
  struct Outcome {
    std::string name;
    std::function<void()> arrange;
  };
  const auto post = [&](long status) {
    return [this, status] {
      rest->queue(postReport,
                  response(status, fixtures::problem(static_cast<int>(status),
                                                     "Status")));
    };
  };
  const std::vector<Outcome> outcomes = {
      {"201", post(201)},
      {"409", post(409)},
      {"400", post(400)},
      {"403", post(403)},
      {"404", post(404)},
      {"418", post(418)},
      {"429", post(429)},
      {"503", post(503)},
      {"not JSON",
       [this] { rest->queue(postReport, response(201, "<html>")); }},
      {"transport",
       [this] {
         rest->queue(postReport,
                     {0, "", {}, AdapterError::transient("connection reset")});
       }},
      {"unexpected",
       [this] {
         beforeSend = [](const http::Request &request) {
           if (request.method == http::Method::Post &&
               request.url.find("/reports") != std::string::npos) {
             throw std::runtime_error("out of memory");
           }
         };
       }},
      {"waiting", [this] { reader = std::make_shared<FakeDatumReader>(); }},
      {"unreadable", [this] { reader->failure = "SolarNetwork is down"; }},
      {"overdue", [this] { clock += 25h; }},
      {"found",
       [this, post] {
         post(503)();
         runDueWork();
         clock += 60s;
         list(listReports, {report("report-7"),
                            report("report-8", "event-1-d1-r0")});
       }},
      {"lookup fails",
       [this, post] {
         post(503)();
         runDueWork();
         clock += 60s;
         rest->queue(listReports,
                     response(500, fixtures::problem(500, "Broken")));
       }},
  };

  for (const auto &outcome : outcomes) {
    SCOPED_TRACE(outcome.name);
    reset();
    planned(event({usage(), perInterval()}));
    meterReadings();
    clock = ready;
    outcome.arrange();
    // The reader is the adapter's.
    adapter = makeAdapter();
    registerAdapter();

    runDueWork();

    const auto all = rows();
    ASSERT_EQ(all.size(), 3u);
    for (const auto &report : all) {
      EXPECT_TRUE(report.status != ReportStatus::Pending ||
                  (report.dueAt && *report.dueAt > clock))
          << report.reportName << " is still due";
    }
    EXPECT_GT(adapter->dueWorkIn().value_or(1ms), 0ms);
  }
}

TEST_F(Openadr3ReporterTest, DueWorkBeforeResumeDoesNothing) {
  planned();
  meterReadings();
  // A restart whose resume has not succeeded yet.
  adapter = makeAdapter();
  rest->requests.clear();
  clock = ready;

  EXPECT_FALSE(adapter->dueWorkIn());
  EXPECT_FALSE(runDueWork());

  EXPECT_TRUE(rest->requests.empty());
  EXPECT_TRUE(reader->listCalls.empty());
  EXPECT_EQ(row().status, ReportStatus::Pending);
  EXPECT_EQ(row().attempts, 0);
}

TEST_F(Openadr3ReporterTest, DueWorkInFollowsNextDue) {
  registerAdapter();
  EXPECT_FALSE(adapter->dueWorkIn());

  poll({event({perInterval()})});
  EXPECT_EQ(adapter->dueWorkIn(), 15min + 20s);

  clock = tenAm;
  EXPECT_EQ(adapter->dueWorkIn(), 5min + 20s);
  clock = tenAm + 6min;
  EXPECT_EQ(adapter->dueWorkIn(), 0ms) << "overdue is due now";

  meterReadings();
  clock = tenAm + 5min + 20s;
  EXPECT_FALSE(runDueWork());
  EXPECT_EQ(adapter->dueWorkIn(), 5min);

  clock = ready;
  EXPECT_FALSE(runDueWork());
  EXPECT_FALSE(adapter->dueWorkIn());
}
