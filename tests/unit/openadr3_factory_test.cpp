#include <gtest/gtest.h>

#include "core/errors.hpp"
#include "core/event_sink.hpp"
#include "core/logging.hpp"
#include "crypto/sealed_box.hpp"
#include "protocols/openadr3/openadr3_adapter.hpp"
#include "support/memory_store.hpp"
#include "support/openadr3_fixtures.hpp"
#include "support/scripted_rest.hpp"

using namespace grid_services;
using namespace grid_services::openadr3;
using namespace grid_services::testing;
namespace fixtures = grid_services::testing::openadr3_fixtures;
using nlohmann::json;

namespace {

// Records every request's whole URL, which ScriptedRest keys by path alone.
class RecordingRest : public http::HttpClient {
public:
  RecordingRest(std::shared_ptr<RestScript> script,
                std::shared_ptr<std::vector<std::string>> urls)
      : rest_(std::move(script)), urls_(std::move(urls)) {}

  http::Response send(const http::Request &request) override {
    urls_->push_back(request.url);
    return rest_.send(request);
  }

private:
  ScriptedRest rest_;
  std::shared_ptr<std::vector<std::string>> urls_;
};

// A store whose targets setting cannot be read.
class BadTargetsStore : public MemoryRunnerStore {
public:
  using MemoryRunnerStore::MemoryRunnerStore;

  Openadr3Settings loadOpenadr3Settings() override {
    auto settings = MemoryRunnerStore::loadOpenadr3Settings();
    settings.targets = parseTargets(json{{"type", "GROUP"}});
    return settings;
  }
};

class Openadr3FactoryTest : public ::testing::Test {
protected:
  void SetUp() override {
    ConnectionConfig config;
    config.protocol = "openadr3";
    connection = db->addConnection(config);
    Openadr3Settings settings;
    settings.vtnUrl = fixtures::base;
    settings.oauthClientId = "site-client";
    settings.clientSecretSealed = seal(keys.publicKeyBase64, "s3cr3t");
    settings.venName = "site-ven";
    settings.programName = "site-program";
    db->openadr3[connection] = settings;
    store = std::make_unique<MemoryRunnerStore>(db, connection);

    rest->on("POST " + fixtures::basePath + "/auth/token",
             fixtures::tokenResponse());
    rest->on("GET " + fixtures::basePath + "/programs", "[]");
    rest->on("GET " + fixtures::basePath + "/vens", "[]");
  }

  std::unique_ptr<Adapter> create(const SecretOpener *opener) {
    return create(opener, *store);
  }

  std::unique_ptr<Adapter> create(const SecretOpener *opener,
                                  RunnerStore &from) {
    return makeOpenadr3Factory(opener, {},
                               [this](http::TlsSettings settings) {
                                 tls.push_back(std::move(settings));
                                 return std::make_unique<RecordingRest>(rest,
                                                                        urls);
                               })({db->connections.at(connection), from,
                                   abort});
  }

  AdapterError failure(const SecretOpener *opener) {
    try {
      create(opener);
    } catch (const AdapterError &error) {
      return error;
    }
    ADD_FAILURE() << "expected an AdapterError";
    return AdapterError::stopped();
  }

  // Runs the connection test, which fetches a token and looks the program
  // and the VEN up.
  TestResult runTest(Adapter &adapter) {
    StoreEventSink sink(*store, Opt::In, *log);
    return adapter.test(sink);
  }

  KeyPair keys = generateKeyPair();
  SecretOpener opener{keys.secretKeyBase64};
  std::shared_ptr<MemoryDatabase> db = std::make_shared<MemoryDatabase>();
  std::shared_ptr<RestScript> rest = std::make_shared<RestScript>();
  std::shared_ptr<std::vector<std::string>> urls =
      std::make_shared<std::vector<std::string>>();
  std::vector<http::TlsSettings> tls;
  std::shared_ptr<spdlog::logger> log = makeLogger("test");
  ConnectionId connection = 0;
  std::unique_ptr<MemoryRunnerStore> store;
  std::atomic<bool> abort{false};
};

} // namespace

TEST_F(Openadr3FactoryTest, BuildsAdapterFromSealedSecret) {
  const auto adapter = create(&opener);
  ASSERT_TRUE(adapter);
  EXPECT_EQ(adapter->describeClient("site-ven"), "VEN site-ven");

  const auto result = runTest(*adapter);
  EXPECT_FALSE(result.registered);
  const auto tokens =
      rest->requestsTo("POST " + fixtures::basePath + "/auth/token");
  ASSERT_EQ(tokens.size(), 1u);
  EXPECT_EQ(tokens[0].body, "grant_type=client_credentials&client_id=site-"
                            "client&client_secret=s3cr3t");
}

TEST_F(Openadr3FactoryTest, MissingWorkerKeyIsPermanent) {
  const auto error = failure(nullptr);
  EXPECT_EQ(error.kind(), AdapterError::Kind::Permanent);
  EXPECT_STREQ(error.what(), "the OAuth client secret is sealed but the "
                             "worker has no secret key "
                             "(GRID_SERVICES_SECRET_KEY)");
}

TEST_F(Openadr3FactoryTest, BadSealIsPermanent) {
  const SecretOpener other(generateKeyPair().secretKeyBase64);
  auto error = failure(&other);
  EXPECT_EQ(error.kind(), AdapterError::Kind::Permanent)
      << "sealed for another worker";
  EXPECT_EQ(std::string(error.what()).rfind("cannot open the OAuth client "
                                            "secret: ",
                                            0),
            0u)
      << error.what();

  db->openadr3[connection].clientSecretSealed = "not sealed";
  EXPECT_EQ(failure(&opener).kind(), AdapterError::Kind::Permanent);
}

TEST_F(Openadr3FactoryTest, MissingSettingsFails) {
  db->openadr3.erase(connection);
  EXPECT_THROW(create(&opener), std::runtime_error);
}

TEST_F(Openadr3FactoryTest, BadTargetsFail) {
  BadTargetsStore bad(db, connection);
  try {
    create(&opener, bad);
    ADD_FAILURE() << "expected an AdapterError";
  } catch (const AdapterError &error) {
    EXPECT_EQ(error.kind(), AdapterError::Kind::Permanent);
    EXPECT_STREQ(error.what(), "targets is not an array");
  }
}

TEST_F(Openadr3FactoryTest, TokenUrlDefaultsUnderVtnUrl) {
  db->openadr3[connection].vtnUrl = fixtures::base + "//";
  runTest(*create(&opener));

  ASSERT_GE(urls->size(), 2u);
  EXPECT_EQ((*urls)[0], fixtures::base + "/auth/token");
  EXPECT_EQ((*urls)[1], fixtures::base + "/programs?skip=0&limit=50")
      << "the trailing slashes are trimmed";
}

TEST_F(Openadr3FactoryTest, ConfiguredTokenUrlIsUsed) {
  db->openadr3[connection].tokenUrl = "https://auth.example.com/oauth2/token";
  db->openadr3[connection].scope = "read_all write_vens write_reports";
  rest->on("POST /oauth2/token", fixtures::tokenResponse());
  runTest(*create(&opener));

  ASSERT_GE(urls->size(), 2u);
  EXPECT_EQ((*urls)[0], "https://auth.example.com/oauth2/token");
  EXPECT_EQ(rest->count("POST " + fixtures::basePath + "/auth/token"), 0u);
  const auto tokens = rest->requestsTo("POST /oauth2/token");
  ASSERT_EQ(tokens.size(), 1u);
  EXPECT_NE(tokens[0].body.find(
                "&scope=read_all%20write_vens%20write_reports"),
            std::string::npos);
  EXPECT_EQ((*urls)[1], fixtures::base + "/programs?skip=0&limit=50");
}

TEST_F(Openadr3FactoryTest, TlsSettingsFollowTheConnection) {
  create(&opener);
  ASSERT_EQ(tls.size(), 1u);
  EXPECT_TRUE(tls[0].verifyServer);
  EXPECT_EQ(tls[0].caCertPem, "");
  EXPECT_EQ(tls[0].clientCertPem, "");
  EXPECT_EQ(tls[0].clientKeyPem, "");
  EXPECT_EQ(tls[0].cipherList, "") << "libcurl's default ciphers";
  EXPECT_EQ(tls[0].sslVersion, CURL_SSLVERSION_TLSv1_2);

  db->openadr3[connection].verifyServerCertificate = false;
  db->openadr3[connection].caCertPem = "CA";
  db->clientCredentials[connection] = {"CERT",
                                       seal(keys.publicKeyBase64, "KEY")};
  create(&opener);
  ASSERT_EQ(tls.size(), 2u);
  EXPECT_FALSE(tls[1].verifyServer);
  EXPECT_EQ(tls[1].caCertPem, "CA");
  EXPECT_EQ(tls[1].clientCertPem, "CERT");
  EXPECT_EQ(tls[1].clientKeyPem, "KEY");
}

TEST_F(Openadr3FactoryTest, ReportPointsWithoutDataCredentialIsAConfigError) {
  TelemetryPoint energy;
  energy.pointId = "site-energy";
  energy.item.kind = "energy_real";
  energy.item.units = "Wh";
  energy.source.nodeId = 604;
  energy.source.sourceId = "/M/1";
  energy.source.property = "wattHours";
  db->telemetryPoints[connection] = {energy};
  db->openadr3ReportPoints[connection] = {
      {"USAGE", "DIRECT_READ", "meter-1", "site-energy"}};

  const auto error = failure(&opener);
  EXPECT_EQ(error.kind(), AdapterError::Kind::Permanent);
  EXPECT_STREQ(error.what(), "report points are configured but the "
                             "connection has no SolarNetwork credential to "
                             "read their values with");

  db->dataCredentials[connection] = {"data.solarnetwork.net", "token",
                                     seal(keys.publicKeyBase64, "secret")};
  EXPECT_TRUE(create(&opener));

  // A point of the wrong kind is a configuration error too.
  db->openadr3ReportPoints[connection][0].payloadType = "DEMAND";
  EXPECT_EQ(failure(&opener).kind(), AdapterError::Kind::Permanent);
}
