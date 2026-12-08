#include <gtest/gtest.h>

#include <algorithm>
#include <functional>

#include "protocols/openadr3/vtn_client.hpp"
#include "support/scripted_rest.hpp"

using namespace std::chrono_literals;
using namespace grid_services;
using namespace grid_services::openadr3;
using namespace grid_services::testing;
using nlohmann::json;

namespace {

const std::string token = "POST /openadr3/3.0.1/auth/token";
const std::string events = "GET /openadr3/3.0.1/events";
const std::string program = "GET /openadr3/3.0.1/programs/program-1";
const std::string secret = "s3cr3t-value";

std::string tokenResponse(const std::string &value) {
  return json{{"access_token", value},
              {"token_type", "Bearer"},
              {"expires_in", 3600}}
      .dump();
}

RestScript::Response response(long status, std::string body = "") {
  return {status, std::move(body), {}, std::nullopt};
}

std::string problem(const std::string &title, const std::string &detail) {
  return json{{"title", title}, {"detail", detail}}.dump();
}

// A page of events with these ids.
std::string page(const std::vector<std::string> &ids) {
  auto items = json::array();
  for (const auto &id : ids) {
    items.push_back({{"id", id}, {"objectType", "EVENT"}});
  }
  return items.dump();
}

std::vector<std::string> idsOf(const Listing &listing) {
  std::vector<std::string> ids;
  for (const auto &item : listing.items) {
    ids.push_back(item.value("id", "<none>"));
  }
  return ids;
}

bool hasHeader(const RestScript::Request &request, const std::string &header) {
  return std::find(request.headers.begin(), request.headers.end(), header) !=
         request.headers.end();
}

class VtnClientTest : public ::testing::Test {
protected:
  void SetUp() override { rest->on(token, tokenResponse("tok-1")); }

  std::shared_ptr<RestScript> rest = std::make_shared<RestScript>();
  Timestamp at{std::chrono::sys_days{std::chrono::year{2026} /
                                     std::chrono::December / 8} +
               10h};
  VtnClient client{"https://vtn.example.com/openadr3/3.0.1",
                   {"https://vtn.example.com/openadr3/3.0.1/auth/token",
                    "ven-client", secret, std::nullopt},
                   std::make_unique<ScriptedRest>(rest),
                   [this] { return at; }};

  AdapterError failure(const std::function<void()> &operation) {
    try {
      operation();
    } catch (const AdapterError &error) {
      return error;
    }
    ADD_FAILURE() << "expected an AdapterError";
    return AdapterError::stopped();
  }
};

std::exception_ptr caught(const std::function<void()> &operation) {
  try {
    operation();
  } catch (...) {
    return std::current_exception();
  }
  ADD_FAILURE() << "expected an exception";
  return nullptr;
}

// Whether `error` is an E.
template <typename E> bool is(const std::exception_ptr &error) {
  try {
    std::rethrow_exception(error);
  } catch (const E &) {
    return true;
  } catch (...) {
    return false;
  }
}

AdapterError adapterError(const std::exception_ptr &error) {
  try {
    std::rethrow_exception(error);
  } catch (const AdapterError &adapter) {
    return adapter;
  } catch (...) {
  }
  ADD_FAILURE() << "expected an AdapterError";
  return AdapterError::stopped();
}

} // namespace

TEST_F(VtnClientTest, SendsBearerAndAcceptHeaders) {
  rest->on(program, R"({"id": "program-1"})");
  rest->on("POST /openadr3/3.0.1/reports", R"({"id": "report-1"})", 201);

  EXPECT_EQ(client.get("/programs/program-1"),
            json::parse(R"({"id": "program-1"})"));
  EXPECT_EQ(client.post("/reports", {{"reportName", "r"}}),
            json::parse(R"({"id": "report-1"})"));

  const auto tokens = rest->requestsTo(token);
  ASSERT_EQ(tokens.size(), 1u);
  EXPECT_TRUE(hasHeader(tokens[0],
                        "Content-Type: application/x-www-form-urlencoded"));
  EXPECT_TRUE(hasHeader(tokens[0], "Accept: application/json"));
  const auto gets = rest->requestsTo(program);
  ASSERT_EQ(gets.size(), 1u);
  EXPECT_TRUE(hasHeader(gets[0], "Authorization: Bearer tok-1"));
  EXPECT_TRUE(hasHeader(gets[0], "Accept: application/json"));
  EXPECT_EQ(gets[0].headers.size(), 2u);
  const auto posts = rest->requestsTo("POST /openadr3/3.0.1/reports");
  ASSERT_EQ(posts.size(), 1u);
  EXPECT_TRUE(hasHeader(posts[0], "Authorization: Bearer tok-1"));
  EXPECT_TRUE(hasHeader(posts[0], "Accept: application/json"));
  EXPECT_TRUE(hasHeader(posts[0], "Content-Type: application/json"));
  EXPECT_EQ(json::parse(posts[0].body), json::parse(R"({"reportName": "r"})"));
}

TEST_F(VtnClientTest, FetchesTokenOnceAndReusesIt) {
  rest->on(program, R"({"id": "program-1"})");

  client.get("/programs/program-1");
  at += 1h - 31s;
  client.get("/programs/program-1");
  client.get("/programs/program-1");

  EXPECT_EQ(rest->count(token), 1u);
  EXPECT_EQ(rest->count(program), 3u);

  // refreshToken fetches whatever the cache holds, and dropToken makes the
  // next request fetch one.
  client.refreshToken();
  EXPECT_EQ(rest->count(token), 2u);
  client.dropToken();
  client.get("/programs/program-1");
  EXPECT_EQ(rest->count(token), 3u);
}

TEST_F(VtnClientTest, RetriesOnceWithFreshTokenOn401) {
  rest->queue(token, response(200, tokenResponse("old")));
  rest->queue(token, response(200, tokenResponse("new")));
  rest->queue(program, response(401, problem("Unauthorized", "expired")));
  rest->queue(program, response(200, R"({"id": "program-1"})"));

  EXPECT_EQ(client.get("/programs/program-1")["id"], "program-1");

  EXPECT_EQ(rest->count(token), 2u);
  const auto gets = rest->requestsTo(program);
  ASSERT_EQ(gets.size(), 2u);
  EXPECT_TRUE(hasHeader(gets[0], "Authorization: Bearer old"));
  EXPECT_TRUE(hasHeader(gets[1], "Authorization: Bearer new"));

  // The fresh token is kept.
  rest->on(program, R"({"id": "program-1"})");
  client.get("/programs/program-1");
  EXPECT_EQ(rest->count(token), 2u);
  EXPECT_TRUE(hasHeader(rest->requestsTo(program)[2],
                        "Authorization: Bearer new"));
}

TEST_F(VtnClientTest, RetriesOnceOn403ThenForbidden) {
  rest->on(program, problem("Forbidden", "no read_all scope"), 403);

  const auto thrown = caught([&] { client.get("/programs/program-1"); });

  EXPECT_TRUE(is<Forbidden>(thrown));
  const auto error = adapterError(thrown);
  EXPECT_EQ(error.kind(), AdapterError::Kind::Permanent);
  EXPECT_STREQ(error.what(),
               "GET /programs/program-1 gave 403: Forbidden: no read_all "
               "scope");
  EXPECT_EQ(rest->count(program), 2u);
  EXPECT_EQ(rest->count(token), 2u);

}

TEST_F(VtnClientTest, Second401IsPermanent) {
  rest->on(program, "", 401);

  const auto error = failure([&] { client.get("/programs/program-1"); });

  EXPECT_EQ(error.kind(), AdapterError::Kind::Permanent);
  EXPECT_STREQ(error.what(), "the VTN does not accept the connection's token: "
                             "GET /programs/program-1 gave 401");
  // A token fetched in this operation still gets its one retry, and no
  // more.
  EXPECT_EQ(rest->count(program), 2u);
  EXPECT_EQ(rest->count(token), 2u);

  // The refused token is not used again.
  rest->on(program, R"({"id": "program-1"})");
  client.get("/programs/program-1");
  EXPECT_EQ(rest->count(token), 3u);
}

TEST_F(VtnClientTest, MapsStatuses) {
  const auto errorFor = [&](long status, const std::string &body = "") {
    rest->queue(program, response(status, body));
    return caught([&] { client.get("/programs/program-1"); });
  };

  const auto bad = errorFor(400, problem("Bad Request", "skip is negative"));
  EXPECT_TRUE(is<BadRequest>(bad));
  EXPECT_EQ(adapterError(bad).kind(), AdapterError::Kind::Permanent);
  EXPECT_STREQ(adapterError(bad).what(),
               "GET /programs/program-1 gave 400: Bad Request: skip is "
               "negative");

  const auto missing = errorFor(404, problem("Not Found", ""));
  EXPECT_TRUE(is<NotFound>(missing));
  EXPECT_EQ(adapterError(missing).kind(), AdapterError::Kind::Transient);
  EXPECT_STREQ(adapterError(missing).what(),
               "GET /programs/program-1 gave 404: Not Found");

  const auto conflict = errorFor(409);
  EXPECT_TRUE(is<Conflict>(conflict));
  EXPECT_EQ(adapterError(conflict).kind(), AdapterError::Kind::Permanent);
  EXPECT_STREQ(adapterError(conflict).what(),
               "GET /programs/program-1 gave 409");

  for (const long status : {408L, 425L, 429L, 500L, 503L}) {
    const auto busy = errorFor(status, "<html>busy</html>");
    EXPECT_EQ(adapterError(busy).kind(), AdapterError::Kind::Transient)
        << status;
    EXPECT_FALSE(is<NotFound>(busy));
    EXPECT_EQ(std::string(adapterError(busy).what()),
              "GET /programs/program-1 gave " + std::to_string(status));
  }

  const auto teapot = errorFor(418);
  EXPECT_EQ(adapterError(teapot).kind(), AdapterError::Kind::Permanent);
  EXPECT_FALSE(is<BadRequest>(teapot));
  EXPECT_FALSE(is<Forbidden>(teapot));
  EXPECT_STREQ(adapterError(teapot).what(),
               "GET /programs/program-1 gave 418");

  // Whatever the status, only one token was needed.
  EXPECT_EQ(rest->count(token), 1u);

  // A transport failure is the HTTP client's to classify.
  rest->queue(program, {0, "", {}, AdapterError::transient("timed out")});
  EXPECT_EQ(failure([&] { client.get("/programs/program-1"); }).kind(),
            AdapterError::Kind::Transient);
}

TEST_F(VtnClientTest, TokenEndpointErrorsArePermanent) {
  rest->queue(token,
              response(400, R"({"error": "invalid_client",
                                "error_description": "unknown client"})"));
  auto error = failure([&] { client.get("/programs/program-1"); });
  EXPECT_EQ(error.kind(), AdapterError::Kind::Permanent);
  EXPECT_STREQ(error.what(), "the VTN refused the connection's client "
                             "credentials (invalid_client: unknown client)");

  for (const long status : {401L, 403L}) {
    rest->queue(token, response(status));
    error = failure([&] { client.refreshToken(); });
    EXPECT_EQ(error.kind(), AdapterError::Kind::Permanent) << status;
    EXPECT_EQ(std::string(error.what()),
              "the VTN refused the connection's client credentials (the "
              "token endpoint gave " +
                  std::to_string(status) + ")");
  }

  for (const long status : {404L, 405L}) {
    rest->queue(token, response(status));
    error = failure([&] { client.refreshToken(); });
    EXPECT_EQ(error.kind(), AdapterError::Kind::Permanent) << status;
    EXPECT_STREQ(error.what(), "no token endpoint at "
                               "https://vtn.example.com/openadr3/3.0.1/auth/"
                               "token");
  }

  rest->queue(token, response(201, tokenResponse("tok")));
  EXPECT_EQ(failure([&] { client.refreshToken(); }).kind(),
            AdapterError::Kind::Permanent);
  rest->queue(token,
              response(200, R"({"access_token": "t", "token_type": "mac"})"));
  EXPECT_EQ(failure([&] { client.refreshToken(); }).kind(),
            AdapterError::Kind::Permanent);
  EXPECT_EQ(rest->count(program), 0u);
}

TEST_F(VtnClientTest, TokenEndpointOutageIsTransient) {
  for (const long status : {408L, 425L, 429L, 500L, 503L}) {
    rest->queue(token, response(status, problem("Unavailable", "restarting")));
    const auto error = failure([&] { client.get("/programs/program-1"); });
    EXPECT_EQ(error.kind(), AdapterError::Kind::Transient) << status;
    EXPECT_EQ(std::string(error.what()),
              "the token endpoint at "
              "https://vtn.example.com/openadr3/3.0.1/auth/token gave " +
                  std::to_string(status) + ": Unavailable: restarting");
  }
  rest->queue(token, response(200, "<html>proxy</html>"));
  EXPECT_EQ(failure([&] { client.refreshToken(); }).kind(),
            AdapterError::Kind::Transient);
  rest->queue(token, {0, "", {}, AdapterError::transient("refused")});
  EXPECT_EQ(failure([&] { client.refreshToken(); }).kind(),
            AdapterError::Kind::Transient);
  EXPECT_EQ(rest->count(program), 0u);

  // Once it answers, requests go ahead.
  rest->on(program, R"({"id": "program-1"})");
  EXPECT_EQ(client.get("/programs/program-1")["id"], "program-1");
}

TEST_F(VtnClientTest, NonJsonSuccessIsTransient) {
  for (const char *body : {"", "<html>ok</html>", "{\"id\": "}) {
    rest->queue("GET /openadr3/3.0.1/events", response(200, body));
    const auto error = failure([&] { client.get("/events"); });
    EXPECT_EQ(error.kind(), AdapterError::Kind::Transient) << body;
    EXPECT_STREQ(error.what(), "the VTN's answer to GET /events is not JSON");
  }
  // A listing needs a list.
  rest->queue(events, response(200, R"({"id": "event-1"})"));
  const auto error = failure([&] { client.list("/events", {}); });
  EXPECT_EQ(error.kind(), AdapterError::Kind::Transient);
  EXPECT_STREQ(error.what(), "the VTN's answer to GET /events is not a list");
}

TEST_F(VtnClientTest, ListsUntilEmptyPage) {
  std::vector<std::string> first;
  std::vector<std::string> second;
  for (int i = 0; i < 50; ++i) {
    first.push_back("e" + std::to_string(i));
    second.push_back("e" + std::to_string(50 + i));
  }
  rest->queue(events, response(200, page(first)));
  rest->queue(events, response(200, page(second)));
  rest->queue(events, response(200, "[]"));

  const auto listing = client.list("/events", {{"programID", "program-1"}});

  EXPECT_TRUE(listing.complete);
  EXPECT_EQ(listing.incompleteBecause, std::nullopt);
  ASSERT_EQ(listing.items.size(), 100u);
  EXPECT_EQ(listing.items[0]["id"], "e0");
  EXPECT_EQ(listing.items[99]["id"], "e99");
  const auto requests = rest->requestsTo(events);
  ASSERT_EQ(requests.size(), 3u);
  EXPECT_EQ(requests[0].target,
            "/openadr3/3.0.1/events?programID=program-1&skip=0&limit=50");
  EXPECT_EQ(requests[1].target,
            "/openadr3/3.0.1/events?programID=program-1&skip=50&limit=50");
  EXPECT_EQ(requests[2].target,
            "/openadr3/3.0.1/events?programID=program-1&skip=100&limit=50");
}

TEST_F(VtnClientTest, ShortPageDoesNotStopPaging) {
  // A VTN may cap its pages below the limit asked for.
  rest->queue(events, response(200, page({"e1", "e2"})));
  rest->queue(events, response(200, page({"e3"})));
  rest->queue(events, response(200, "[]"));

  const auto listing = client.list("/events", {});

  EXPECT_TRUE(listing.complete);
  EXPECT_EQ(idsOf(listing), (std::vector<std::string>{"e1", "e2", "e3"}));
  const auto requests = rest->requestsTo(events);
  ASSERT_EQ(requests.size(), 3u);
  EXPECT_EQ(requests[1].target, "/openadr3/3.0.1/events?skip=2&limit=50");
  EXPECT_EQ(requests[2].target, "/openadr3/3.0.1/events?skip=3&limit=50");
}

TEST_F(VtnClientTest, ListDeduplicatesItemsById) {
  // An event created between pages shifts one already read onto the next.
  rest->queue(events, response(200, page({"e1", "e2"})));
  rest->queue(events, response(200,
                               R"([{"id": "e2", "eventName": "again"},
                                   {"id": "e3"}, {"eventName": "no id"},
                                   {"id": 4}, "junk"])"));
  rest->queue(events, response(200, "[]"));

  const auto listing = client.list("/events", {});

  EXPECT_TRUE(listing.complete);
  ASSERT_EQ(listing.items.size(), 6u);
  EXPECT_EQ(listing.items[0]["id"], "e1");
  EXPECT_EQ(listing.items[1], json::parse(R"({"id": "e2",
                                             "objectType": "EVENT"})"));
  EXPECT_EQ(listing.items[2]["id"], "e3");
  // Items without a string id are the caller's to drop.
  EXPECT_EQ(listing.items[3], json::parse(R"({"eventName": "no id"})"));
  EXPECT_EQ(listing.items[4], json::parse(R"({"id": 4})"));
  EXPECT_EQ(listing.items[5], "junk");
  // Paging follows what the VTN sent, not what was kept.
  EXPECT_EQ(rest->requestsTo(events)[2].target,
            "/openadr3/3.0.1/events?skip=7&limit=50");
}

TEST_F(VtnClientTest, RepeatedPageIsIncomplete) {
  // A VTN that ignores skip.
  rest->on("GET /openadr3/3.0.1/events", page({"e1", "e2"}));

  const auto listing = client.list("/events", {});

  EXPECT_FALSE(listing.complete);
  EXPECT_EQ(listing.incompleteBecause, "the VTN repeated a page");
  EXPECT_EQ(idsOf(listing), (std::vector<std::string>{"e1", "e2"}));
  EXPECT_EQ(rest->count(events), 2u);
}

TEST_F(VtnClientTest, PageCapIsIncomplete) {
  for (int i = 0; i < VtnClient::maxPages + 1; ++i) {
    rest->queue(events, response(200, page({"e" + std::to_string(i)})));
  }

  const auto listing = client.list("/events", {});

  EXPECT_FALSE(listing.complete);
  EXPECT_EQ(listing.incompleteBecause, "more than 5000 objects");
  EXPECT_EQ(listing.items.size(), 100u);
  EXPECT_EQ(rest->count(events), 100u);
}

TEST_F(VtnClientTest, EncodesQueryValues) {
  rest->on("GET /openadr3/3.0.1/vens", "[]");

  client.get("/vens", {{"venName", "site 1/a&b=c+d"}});
  client.list("/vens", {{"venName", "VEN-é"}});

  const auto requests = rest->requestsTo("GET /openadr3/3.0.1/vens");
  ASSERT_EQ(requests.size(), 2u);
  EXPECT_EQ(requests[0].target,
            "/openadr3/3.0.1/vens?venName=site%201%2Fa%26b%3Dc%2Bd");
  EXPECT_EQ(requests[1].target,
            "/openadr3/3.0.1/vens?venName=VEN-%C3%A9&skip=0&limit=50");
}

TEST_F(VtnClientTest, ExchangeIsJsonWithMethodUrlStatusAndNoSecrets) {
  EXPECT_EQ(client.takeExchange(), nullptr);
  rest->on("GET /openadr3/3.0.1/vens", R"([{"id": "ven-1"}])");

  client.get("/vens", {{"venName", "site-1"}});
  const auto exchange = client.takeExchange();

  ASSERT_TRUE(exchange.is_array());
  ASSERT_EQ(exchange.size(), 4u);
  EXPECT_EQ(exchange[0]["direction"], "to_program");
  EXPECT_EQ(exchange[0]["format"], "json");
  EXPECT_EQ(exchange[0]["at"], "2026-12-08T10:00:00.000Z");
  EXPECT_EQ(exchange[0]["method"], "POST");
  EXPECT_EQ(exchange[0]["url"],
            "https://vtn.example.com/openadr3/3.0.1/auth/token");
  EXPECT_EQ(exchange[0]["body"], "grant_type=client_credentials"
                                 "&client_id=ven-client"
                                 "&client_secret=[redacted]");
  EXPECT_EQ(exchange[1]["direction"], "from_program");
  EXPECT_EQ(exchange[1]["format"], "json");
  EXPECT_EQ(exchange[1]["status"], 200);
  EXPECT_EQ(json::parse(exchange[1]["body"].get<std::string>()),
            json::parse(R"({"access_token": "[redacted]",
                            "token_type": "Bearer", "expires_in": 3600})"));
  EXPECT_EQ(exchange[2]["direction"], "to_program");
  EXPECT_EQ(exchange[2]["method"], "GET");
  EXPECT_EQ(exchange[2]["url"],
            "https://vtn.example.com/openadr3/3.0.1/vens?venName=site-1");
  EXPECT_EQ(exchange[2]["body"], "");
  EXPECT_EQ(exchange[3]["direction"], "from_program");
  EXPECT_EQ(exchange[3]["status"], 200);
  EXPECT_EQ(exchange[3]["body"], R"([{"id": "ven-1"}])");
  for (const auto &entry : exchange) {
    EXPECT_FALSE(entry.contains("headers"));
    EXPECT_FALSE(entry.contains("truncated"));
  }

  const auto text = exchange.dump();
  EXPECT_EQ(text.find(secret), std::string::npos);
  EXPECT_EQ(text.find("tok-1"), std::string::npos);
  EXPECT_EQ(text.find("Bearer tok"), std::string::npos);
  EXPECT_EQ(client.takeExchange(), nullptr);

  // A response that is not UTF-8 is recorded with the bad bytes replaced,
  // so the record is still JSON.
  rest->on(program, "\xff\xfe oops", 502);
  failure([&] { client.get("/programs/program-1"); });
  EXPECT_EQ(client.takeExchange()[1]["body"], "\xEF\xBF\xBD\xEF\xBF\xBD oops");

  // A NUL is replaced too, as PostgreSQL cannot store one in jsonb, and the
  // error text keeps none either.
  rest->on(program, std::string("raw\0nul", 7), 502);
  failure([&] { client.get("/programs/program-1"); });
  EXPECT_EQ(client.takeExchange()[1]["body"], "raw\xEF\xBF\xBDnul");

  rest->on(program, R"({"title": "Bad", "detail": "a\u0000b"})", 502);
  EXPECT_STREQ(failure([&] { client.get("/programs/program-1"); }).what(),
               "GET /programs/program-1 gave 502: Bad: a?b");
  client.takeExchange();
}

TEST_F(VtnClientTest, LargeListingsAreTruncatedInTheExchange) {
  // Multi-byte characters straddle the cut, which must not split one.
  const std::string large =
      "[\"a" + [] {
        std::string text;
        for (int i = 0; i < 40000; ++i) {
          text += "\xC3\xA9";
        }
        return text;
      }() + "\"]";
  rest->on(program, large);

  EXPECT_EQ(client.get("/programs/program-1"), json::parse(large));
  auto exchange = client.takeExchange();

  ASSERT_EQ(exchange.size(), 4u);
  const auto &cut = exchange[3];
  EXPECT_EQ(cut["truncated"], true);
  const auto body = cut["body"].get<std::string>();
  const std::string suffix = "\xE2\x80\xA6[truncated, " +
                             std::to_string(large.size()) + " bytes]";
  ASSERT_GT(body.size(), suffix.size());
  EXPECT_EQ(body.substr(body.size() - suffix.size()), suffix);
  EXPECT_EQ(body.size() - suffix.size(), VtnClient::maxExchangeBody - 1);
  EXPECT_EQ(body.substr(0, 5), "[\"a\xC3\xA9");
  EXPECT_NO_THROW(exchange.dump());
  EXPECT_FALSE(exchange[2].contains("truncated"));

  // Of 60 messages, the first and last 20 are kept.
  rest->on("GET /openadr3/3.0.1/vens/ven-1", R"({"id": "ven-1"})");
  for (int i = 0; i < 30; ++i) {
    client.get("/vens/ven-1", {{"n", std::to_string(i)}});
  }
  exchange = client.takeExchange();

  ASSERT_EQ(exchange.size(), 40u);
  EXPECT_EQ(exchange[0]["url"],
            "https://vtn.example.com/openadr3/3.0.1/vens/ven-1?n=0");
  EXPECT_FALSE(exchange[19].contains("omitted_before"));
  EXPECT_EQ(exchange[19]["direction"], "from_program");
  EXPECT_EQ(exchange[20]["omitted_before"], 20);
  EXPECT_EQ(exchange[20]["url"],
            "https://vtn.example.com/openadr3/3.0.1/vens/ven-1?n=20");
  EXPECT_EQ(exchange[39]["direction"], "from_program");
  for (const auto &entry : exchange) {
    const auto direction = entry["direction"].get<std::string>();
    EXPECT_TRUE(direction == "to_program" || direction == "from_program");
  }
}

TEST(VtnClient, RefusesUrlsThatAreNotAbsoluteHttp) {
  const auto make = [](const std::string &base, const std::string &tokenUrl) {
    VtnClient client(base, {tokenUrl, "c", "s", std::nullopt},
                     std::make_unique<ScriptedRest>(
                         std::make_shared<RestScript>()));
  };
  EXPECT_NO_THROW(make("https://vtn.example.com/oadr3/",
                       "HTTP://auth.example.com/token"));
  for (const auto &[base, tokenUrl] :
       std::vector<std::pair<std::string, std::string>>{
           {"vtn.example.com/openadr3", "https://vtn.example.com/auth/token"},
           {"https://vtn.example.com", "/auth/token"},
           {"ftp://vtn.example.com", "https://vtn.example.com/auth/token"},
           {"https:///openadr3", "https://vtn.example.com/auth/token"},
           {"https://", "https://vtn.example.com/auth/token"}}) {
    try {
      make(base, tokenUrl);
      ADD_FAILURE() << base << " " << tokenUrl;
    } catch (const AdapterError &error) {
      EXPECT_EQ(error.kind(), AdapterError::Kind::Permanent);
    }
  }
}
