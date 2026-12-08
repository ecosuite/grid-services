#include <gtest/gtest.h>

#include "core/errors.hpp"
#include "crypto/client_credential.hpp"
#include "crypto/sealed_box.hpp"
#include "protocols/openadr3/store.hpp"
#include "support/memory_store.hpp"

using namespace std::chrono_literals;
using namespace grid_services;
using namespace grid_services::openadr3;
using namespace grid_services::testing;

namespace {

PlannedReport planned(EventRowId eventId, int sequence, Timestamp due) {
  PlannedReport report;
  report.eventId = eventId;
  report.programId = "program-1";
  report.programEventId = "event-1";
  report.sequence = sequence;
  report.reportName = "event-1-d0-r" + std::to_string(sequence);
  report.payloadType = "USAGE";
  report.readingType = "DIRECT_READ";
  report.units = "KWH";
  report.resourceName = "site";
  report.intervals = {{sequence, sequence, due - 1h, 3600}};
  report.readyAt = due;
  report.dueAt = due;
  return report;
}

} // namespace

TEST(Openadr3Store, ReportStatusRoundTrips) {
  for (const auto status :
       {ReportStatus::Pending, ReportStatus::Sent, ReportStatus::Failed,
        ReportStatus::Skipped, ReportStatus::Cancelled}) {
    EXPECT_EQ(parseReportStatus(toString(status)), status);
  }
  EXPECT_EQ(toString(ReportStatus::Cancelled), "cancelled");
  EXPECT_THROW(parseReportStatus("delivered"), std::invalid_argument);
  EXPECT_THROW(parseReportStatus("Sent"), std::invalid_argument);
}

TEST(Openadr3Store, ReadsTargetsSettings) {
  EXPECT_TRUE(parseTargets(nlohmann::json::array()).empty());
  const auto targets = parseTargets(nlohmann::json::parse(
      R"([{"type": "GROUP", "values": ["g1", "g2"], "note": "ignored"},
          {"type": "PRIVATE_LABEL", "values": []}])"));
  EXPECT_EQ(targets, (std::vector<Target>{{"GROUP", {"g1", "g2"}},
                                          {"PRIVATE_LABEL", {}}}));

  for (const char *bad :
       {R"({"type": "GROUP", "values": ["g1"]})", R"(["GROUP"])",
        R"([{"values": ["g1"]}])", R"([{"type": "", "values": ["g1"]}])",
        R"([{"type": 1, "values": ["g1"]}])", R"([{"type": "GROUP"}])",
        R"([{"type": "GROUP", "values": "g1"}])",
        R"([{"type": "GROUP", "values": [1]}])"}) {
    EXPECT_THROW(parseTargets(nlohmann::json::parse(bad)),
                 std::invalid_argument)
        << bad;
  }
}

TEST(Openadr3Store, OpensSealedSecretsOrFailsPermanently) {
  const auto pair = generateKeyPair();
  const SecretOpener opener(pair.secretKeyBase64);
  const auto sealed = seal(pair.publicKeyBase64, "s3cret");
  EXPECT_EQ(openSealedSecret(sealed, &opener, "the OAuth client secret"),
            "s3cret");

  try {
    openSealedSecret(sealed, nullptr, "the OAuth client secret");
    FAIL() << "expected the worker's key to be needed";
  } catch (const AdapterError &error) {
    EXPECT_EQ(error.kind(), AdapterError::Kind::Permanent);
    EXPECT_EQ(std::string(error.what()),
              "the OAuth client secret is sealed but the worker has no "
              "secret key (GRID_SERVICES_SECRET_KEY)");
  }
  const SecretOpener other(generateKeyPair().secretKeyBase64);
  try {
    openSealedSecret(sealed, &other, "the OAuth client secret");
    FAIL() << "expected another key not to open it";
  } catch (const AdapterError &error) {
    EXPECT_EQ(error.kind(), AdapterError::Kind::Permanent);
    const std::string message = error.what();
    EXPECT_EQ(message.rfind("cannot open the OAuth client secret: ", 0), 0u)
        << message;
  }
}

TEST(Openadr3Store, MemoryStoreIsAnOpenadr3Store) {
  auto db = std::make_shared<MemoryDatabase>();
  const auto id = db->addConnection({});
  MemoryRunnerStore store(db, id);
  EXPECT_EQ(&openadr3Store(store), static_cast<Openadr3Store *>(&store));
  EXPECT_THROW(store.loadOpenadr3Settings(), std::runtime_error);
  db->openadr3[id].venName = "ven-1";
  EXPECT_EQ(store.loadOpenadr3Settings().venName, "ven-1");
  EXPECT_EQ(store.loadOpenadr3Settings().acceptedPayloads,
            std::vector<std::string>{"SIMPLE"});
}

// The memory store plans reports as Postgres does, so adapter tests can
// rely on it.
TEST(Openadr3Store, MemoryStorePlansReportsAsPostgresDoes) {
  auto db = std::make_shared<MemoryDatabase>();
  const auto id = db->addConnection({});
  MemoryRunnerStore store(db, id);
  NormalizedEvent event;
  event.programEventId = "event-1";
  const auto eventId =
      store.upsertProgramEvent(event, Opt::In, OptSource::Default).id;
  const Timestamp t0{std::chrono::seconds(1'800'000'000)};

  store.planReports(eventId,
                    {planned(eventId, 0, t0), planned(eventId, 1, t0 + 60s),
                     planned(eventId, 2, t0 + 120s)});
  auto rows = db->openadr3ReportsFor(id);
  ASSERT_EQ(rows.size(), 3u);
  EXPECT_EQ(store.nextReportDue(), t0);
  EXPECT_EQ(store.dueReports(t0 + 60s, 1).size(), 1u);
  EXPECT_EQ(store.dueReports(t0 + 60s, 5).size(), 2u);

  store.updateReport(rows[0].id, {ReportStatus::Sent, 1, false, std::nullopt,
                                  "report-9", std::nullopt});
  store.updateReport(rows[1].id, {ReportStatus::Pending, 2, true, t0 + 600s,
                                  std::nullopt, "retrying"});
  EXPECT_THROW(store.updateReport(rows[2].id, {ReportStatus::Pending, 0,
                                               false, std::nullopt,
                                               std::nullopt, std::nullopt}),
               std::invalid_argument)
      << "a pending report needs a due time, as in Postgres";

  // Re-planning keeps the sent row, replaces the pending one but keeps its
  // attempts, and drops the one the plan no longer has.
  auto replanned = planned(eventId, 1, t0 + 90s);
  replanned.message = "replanned";
  auto resent = planned(eventId, 0, t0 + 30s);
  store.planReports(eventId, {resent, replanned});
  rows = db->openadr3ReportsFor(id);
  ASSERT_EQ(rows.size(), 2u);
  EXPECT_EQ(rows[0].status, ReportStatus::Sent);
  EXPECT_EQ(rows[0].dueAt, std::nullopt);
  EXPECT_EQ(rows[0].vtnReportId, "report-9");
  EXPECT_EQ(rows[1].dueAt, t0 + 90s);
  EXPECT_EQ(rows[1].attempts, 2);
  EXPECT_TRUE(rows[1].outcomeUnknown);
  EXPECT_EQ(rows[1].message, "replanned");

  EXPECT_EQ(store.cancelPendingReports(eventId, "withdrawn"), 1);
  EXPECT_EQ(store.cancelPendingReports(eventId, "withdrawn"), 0);
  EXPECT_FALSE(store.nextReportDue());
  store.planReports(eventId, {replanned});
  EXPECT_EQ(db->openadr3ReportsFor(id)[1].status, ReportStatus::Pending)
      << "a cancelled row comes back";
}
