#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "core/adapter.hpp"
#include "http/curl_http_client.hpp"
#include "protocols/openadr3/model.hpp"
#include "protocols/openadr3/normalize.hpp"
#include "protocols/openadr3/oauth.hpp"
#include "protocols/openadr3/reporter.hpp"
#include "protocols/openadr3/reports.hpp"
#include "protocols/openadr3/store.hpp"
#include "protocols/openadr3/vtn_client.hpp"

namespace grid_services {
class SecretOpener;
}

namespace grid_services::openadr3 {

struct Openadr3Options {
  std::chrono::seconds connectTimeout{10};
  std::chrono::seconds requestTimeout{30};
  // How long after a covered interval ends its report is due.
  std::chrono::seconds reportSettle{20};
  // The longest wait for datums past the end of a report's intervals.
  std::chrono::seconds reportDatumWait{900};
  // How often a report waiting for datums looks again.
  std::chrono::seconds reportRecheck{30};
  // The wait after a failed report, doubling with each attempt up to
  // reportRetryMax.
  std::chrono::seconds reportRetry{60};
  std::chrono::seconds reportRetryMax{900};
  // How long after its data is ready a report is given up on.
  std::chrono::hours reportGiveUp{24};
  // How many open events missing from the VTN's listing one poll confirms
  // with GET /events/{id}.
  int maxConfirmationsPerPoll = 20;
};

// An OpenADR 3.0.1 VEN that polls (assumptions A1 to A17 in the README).
//
// Every request carries an OAuth 2.0 client-credentials token. Registering
// finds the connection's program by name and its ven object by name,
// creating the ven object when the VTN has none; the VEN name is the
// connection's client id and the ven object's id its registration id.
// Unregistering asks nothing of the VTN, which has no way to.
//
// Each poll checks that the ven object and the program are still there,
// then lists the program's events. Each event is hashed with everything its
// normalisation depends on, and only a new or changed hash is normalised and
// stored, with a modification number one above the stored one. An open
// event the VTN no longer lists is confirmed with GET /events/{id} before it
// ends. OpenADR 3 has no opt answers, so events are stored with
// responseRequired false and opt changes stay local.
//
// The reports a stored event's report descriptors ask for are planned when
// it is stored, and sent as due work by the Reporter.
class Openadr3Adapter : public Adapter {
public:
  // `wallClock` says when events start and end, and when tokens expire;
  // tests replace it.
  Openadr3Adapter(ConnectionConfig config, Openadr3Settings settings,
                  ClientCredentials credentials,
                  std::unique_ptr<http::HttpClient> http, Openadr3Store &store,
                  ReportSetup reports = {},
                  std::function<Timestamp()> wallClock = nullptr,
                  Openadr3Options options = {});

  std::optional<RegistrationInfo> resume(const ConnectionState &state,
                                         ProgramEventSink &sink) override;
  RegistrationInfo registerConnection(ProgramEventSink &sink) override;
  void unregisterConnection(ProgramEventSink &sink) override;
  TestResult test(ProgramEventSink &sink) override;
  PollResult poll(ProgramEventSink &sink) override;
  // Does nothing: OpenADR 3 takes no opt answers.
  void respond(const KnownEvent &event, Opt opt,
               ProgramEventSink &sink) override;
  void runDueWork(ProgramEventSink &sink) override;
  // Until the earliest pending report is due.
  std::optional<std::chrono::milliseconds> dueWorkIn() const override;
  void setParticipation(Participation participation) override;
  // None: OpenADR 3 gives no poll interval, so the connection's applies.
  std::optional<std::chrono::seconds> requestedPollInterval() const override;
  std::string describeParticipation(Participation participation,
                                    Opt defaultOpt) const override;
  std::string describeClient(const std::string &clientId) const override;
  nlohmann::json takeExchange() override;

private:
  // What one poll works with and counts.
  struct PollState {
    Timestamp now{};
    std::map<std::string, EventIndexEntry> index;
    HashContext context;
    int changed = 0;
    int ignored = 0;
    int expired = 0;
  };

  // Starts an operation with a fresh exchange record.
  void begin();
  // The program named in the settings, if the VTN has exactly one. Throws
  // AdapterError::permanent when it has several. `seen` receives the
  // listing.
  std::optional<Program> lookUpProgram(Listing *seen = nullptr);
  // The same, throwing AdapterError::permanent, with the names the VTN has,
  // when it has none.
  Program findProgram();
  // The ven object named in the settings, if the VTN shows this client one.
  // Throws AdapterError::permanent when it shows several.
  std::optional<Ven> findVen();
  Ven createVen();
  RegistrationInfo info() const;
  bool resumed() const { return venId_.has_value() && program_.has_value(); }
  // Checks the ven object and the program are still there. Returns the
  // poll's result when one is not.
  std::optional<PollResult> checkRegistration();
  // Stores what the listing says of the program's events, confirms the
  // open ones it no longer lists, and returns the poll's summary.
  std::optional<std::string> syncEvents(const Listing &listing,
                                        ProgramEventSink &sink);
  // Acts on one event the VTN listed or confirmed.
  void process(const std::string &id, const nlohmann::json &item,
               PollState &state, ProgramEventSink &sink);
  Identity identity() const;
  // Ends an open event that the connection no longer acts on.
  void endEvent(const KnownEvent &event, ProgramStatus status,
                const std::string &reportsMessage, PollState &state,
                ProgramEventSink &sink);
  // Drops the registration and the token.
  void forget();

  ConnectionConfig config_;
  Openadr3Settings settings_;
  Openadr3Store &store_;
  ReportSetup reports_;
  std::function<Timestamp()> wallClock_;
  Openadr3Options options_;
  VtnClient client_;
  Reporter reporter_;

  // Set together by registering, resuming and polling, and cleared together
  // by forget().
  std::optional<std::string> venId_;
  std::optional<Program> program_;
  std::vector<ValuesMap> venTargets_;
  // New events refused in this process, by id, with the hash of the version
  // refused, so each version is reported once.
  std::map<std::string, std::string> ignored_;
  // Open events missing from the listing that GET /events/{id} found still
  // there, by id, with the poll that last confirmed them, so those not
  // confirmed lately go first and none is starved by the cap.
  std::map<std::string, std::uint64_t> confirmedOnPoll_;
  std::uint64_t polls_ = 0;
  bool incompleteNoted_ = false;
  std::optional<Timestamp> nextReportDue_;
  Participation participation_ = Participation::Active;
};

// Makes the HTTP client an adapter talks to the token endpoint and the VTN
// through.
using HttpClientMaker =
    std::function<std::unique_ptr<http::HttpClient>(http::TlsSettings)>;

// Builds adapters for 'openadr3' connections. `opener` opens the sealed
// OAuth client secret and client key; without it no openadr3 connection
// starts. `makeHttp` replaces the libcurl client, for tests.
AdapterFactory makeOpenadr3Factory(const SecretOpener *opener,
                                   Openadr3Options options = {},
                                   HttpClientMaker makeHttp = nullptr);

} // namespace grid_services::openadr3
