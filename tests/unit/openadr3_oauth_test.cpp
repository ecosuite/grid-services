#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include "http/curl_http_client.hpp"
#include "protocols/openadr3/oauth.hpp"
#include "protocols/openadr3/vtn_client.hpp"
#include "support/loopback_server.hpp"
#include "support/scripted_rest.hpp"

using namespace std::chrono_literals;
using namespace grid_services;
using namespace grid_services::openadr3;
using namespace grid_services::testing;
using nlohmann::json;

namespace {

const Timestamp start{std::chrono::sys_days{std::chrono::year{2026} /
                                            std::chrono::December / 8} +
                      10h};

ClientCredentials credentials() {
  return {"https://vtn.example.com/openadr3/3.0.1/auth/token", "ven client",
          "s3cr3t&=+ /%~", std::nullopt};
}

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

TEST(Openadr3OAuth, PercentEncodesReservedCharacters) {
  EXPECT_EQ(percentEncode("AZaz09-._~"), "AZaz09-._~");
  EXPECT_EQ(percentEncode("a b+c&d=e/f?g#h%i:j@k"),
            "a%20b%2Bc%26d%3De%2Ff%3Fg%23h%25i%3Aj%40k");
  EXPECT_EQ(percentEncode("\xC3\xA9"), "%C3%A9");
  EXPECT_EQ(percentEncode(std::string_view("\0\x7f", 2)), "%00%7F");
  EXPECT_EQ(percentEncode(""), "");
  EXPECT_EQ(formEncode({{"a b", "c&d"}, {"e", ""}}), "a%20b=c%26d&e=");
  EXPECT_EQ(formEncode({}), "");
}

TEST(Openadr3OAuth, TokenRequestIsFormEncoded) {
  EXPECT_EQ(tokenRequestBody(credentials()),
            "grant_type=client_credentials&client_id=ven%20client"
            "&client_secret=s3cr3t%26%3D%2B%20%2F%25~");

  auto scoped = credentials();
  scoped.scope = "read_all write_reports";
  EXPECT_EQ(tokenRequestBody(scoped),
            "grant_type=client_credentials&client_id=ven%20client"
            "&client_secret=s3cr3t%26%3D%2B%20%2F%25~"
            "&scope=read_all%20write_reports");
}

TEST(Openadr3OAuth, RedactsSecretAndToken) {
  auto scoped = credentials();
  scoped.scope = "read_all";
  EXPECT_EQ(redactedTokenRequestBody(scoped),
            "grant_type=client_credentials&client_id=ven%20client"
            "&client_secret=[redacted]&scope=read_all");

  const auto redacted = redactTokenResponse(
      R"({"access_token": "tok-123", "refresh_token": "ref-456",
          "token_type": "Bearer", "expires_in": 3600})");
  EXPECT_EQ(json::parse(redacted),
            json::parse(R"({"access_token": "[redacted]",
                            "refresh_token": "[redacted]",
                            "token_type": "Bearer", "expires_in": 3600})"));
  EXPECT_EQ(redacted.find("tok-123"), std::string::npos);
  EXPECT_EQ(redacted.find("ref-456"), std::string::npos);

  // An error answer has nothing to hide, and one that is not JSON cannot be
  // read for a token either.
  EXPECT_EQ(json::parse(redactTokenResponse(R"({"error": "invalid_client"})")),
            json::parse(R"({"error": "invalid_client"})"));
  EXPECT_EQ(redactTokenResponse("<html>busy</html>"), "<html>busy</html>");

  // Tokens in other shapes are redacted too.
  const auto nested = redactTokenResponse(
      R"({"data": {"access_token": "tok-123"}, "id_token": "id-789",
          "list": [{"refresh_token": "ref-456"}]})");
  EXPECT_EQ(json::parse(nested),
            json::parse(R"({"data": {"access_token": "[redacted]"},
                            "id_token": "[redacted]",
                            "list": [{"refresh_token": "[redacted]"}]})"));
  EXPECT_EQ(redactTokenResponse(R"([{"access_token": "tok-123"}])"),
            R"([{"access_token":"[redacted]"}])");
  const std::string trailing =
      R"({"access_token": "tok-123", "token_type": "Bearer"}<!-- proxy -->)";
  EXPECT_EQ(redactTokenResponse(trailing),
            "[" + std::to_string(trailing.size()) +
                " bytes that are not JSON, withheld]");
}

TEST(Openadr3OAuth, ParsesTokenWithAndWithoutExpiry) {
  const auto token = parseTokenResponse(
      R"({"access_token": "tok-1", "token_type": "Bearer", "expires_in": 3600,
          "scope": "read_all"})",
      start);
  EXPECT_EQ(token.value, "tok-1");
  EXPECT_EQ(token.expiresAt, start + 1h);

  for (const char *body :
       {R"({"access_token": "tok-2", "token_type": "bearer"})",
        R"({"access_token": "tok-2", "token_type": "BEARER", "expires_in": 0})",
        R"({"access_token": "tok-2", "token_type": "Bearer",
            "expires_in": -5})",
        R"({"access_token": "tok-2", "token_type": "Bearer",
            "expires_in": "3600"})",
        R"({"access_token": "tok-2", "token_type": "Bearer",
            "expires_in": 3600.5})"}) {
    const auto lasting = parseTokenResponse(body, start);
    EXPECT_EQ(lasting.value, "tok-2") << body;
    EXPECT_EQ(lasting.expiresAt, start + defaultTokenLifetime) << body;
  }

  for (const char *body :
       {"", "not json", "[]", R"({"token_type": "Bearer"})",
        R"({"access_token": "", "token_type": "Bearer"})",
        R"({"access_token": 12, "token_type": "Bearer"})"}) {
    EXPECT_EQ(failure([&] { parseTokenResponse(body, start); }).kind(),
              AdapterError::Kind::Transient)
        << body;
  }
}

TEST(Openadr3OAuth, RejectsNonBearerToken) {
  for (const char *body :
       {R"({"access_token": "tok", "token_type": "mac"})",
        R"({"access_token": "tok", "token_type": "DPoP"})",
        R"({"access_token": "tok"})",
        R"({"access_token": "tok", "token_type": null})"}) {
    EXPECT_EQ(failure([&] { parseTokenResponse(body, start); }).kind(),
              AdapterError::Kind::Permanent)
        << body;
  }
  EXPECT_STREQ(failure([] {
                 parseTokenResponse(
                     R"({"access_token": "tok", "token_type": "mac"})", start);
               }).what(),
               "the token endpoint issued a token of type \"mac\"; only "
               "Bearer tokens are supported");
}

TEST(Openadr3OAuth, RefreshesBeforeExpiry) {
  // A long-lived token is replaced 30 s before it expires, and a short-lived
  // one when nine tenths of its life have passed.
  EXPECT_EQ(parseTokenResponse(
                R"({"access_token": "t", "token_type": "Bearer",
                    "expires_in": 3600})",
                start)
                .refreshAt,
            start + 3570s);
  EXPECT_EQ(parseTokenResponse(
                R"({"access_token": "t", "token_type": "Bearer",
                    "expires_in": 60})",
                start)
                .refreshAt,
            start + 54s);
  EXPECT_EQ(parseTokenResponse(
                R"({"access_token": "t", "token_type": "Bearer"})", start)
                .refreshAt,
            start + 270s);

  // The client fetches again only when the refresh time has come.
  auto rest = std::make_shared<RestScript>();
  rest->queue("POST /openadr3/3.0.1/auth/token",
              {200,
               R"({"access_token": "first", "token_type": "Bearer",
                   "expires_in": 3600})",
               {},
               std::nullopt});
  rest->queue("POST /openadr3/3.0.1/auth/token",
              {200,
               R"({"access_token": "second", "token_type": "Bearer",
                   "expires_in": 3600})",
               {},
               std::nullopt});
  rest->on("GET /openadr3/3.0.1/programs/p", R"({"id": "p"})");
  auto at = start;
  VtnClient client("https://vtn.example.com/openadr3/3.0.1/", credentials(),
                   std::make_unique<ScriptedRest>(rest), [&] { return at; });

  client.get("/programs/p");
  at = start + 3569s;
  client.get("/programs/p");
  EXPECT_EQ(rest->count("POST /openadr3/3.0.1/auth/token"), 1u);
  at = start + 3570s;
  client.get("/programs/p");
  EXPECT_EQ(rest->count("POST /openadr3/3.0.1/auth/token"), 2u);

  const auto gets = rest->requestsTo("GET /openadr3/3.0.1/programs/p");
  ASSERT_EQ(gets.size(), 3u);
  const auto bearer = [](const RestScript::Request &request) {
    for (const auto &header : request.headers) {
      if (header.rfind("Authorization: ", 0) == 0) {
        return header;
      }
    }
    return std::string();
  };
  EXPECT_EQ(bearer(gets[1]), "Authorization: Bearer first");
  EXPECT_EQ(bearer(gets[2]), "Authorization: Bearer second");
}

TEST(Openadr3OAuth, TokenRequestIsFormEncodedOverRealHttp) {
  LoopbackServer server("200 OK\r\nContent-Type: application/json\r\n"
                        "Cache-Control: no-store\r\n",
                        R"({"access_token": "tok", "token_type": "Bearer",
                            "expires_in": 3600})");
  auto scoped = credentials();
  scoped.tokenUrl = server.url("/openadr3/3.0.1/auth/token");
  scoped.scope = "read_all";
  VtnClient client(server.url("/openadr3/3.0.1"), scoped,
                   std::make_unique<http::CurlHttpClient>(
                       http::TlsSettings{}, 5s, 5s, nullptr));

  client.refreshToken();

  const auto &received = server.received();
  EXPECT_EQ(received.method, "POST");
  EXPECT_EQ(received.target, "/openadr3/3.0.1/auth/token");
  ASSERT_EQ(received.headers.count("content-type"), 1u);
  EXPECT_EQ(received.headers.find("content-type")->second,
            "application/x-www-form-urlencoded");
  ASSERT_EQ(received.headers.count("accept"), 1u);
  EXPECT_EQ(received.headers.find("accept")->second, "application/json");
  EXPECT_EQ(received.headers.count("authorization"), 0u);
  EXPECT_EQ(received.body,
            "grant_type=client_credentials&client_id=ven%20client"
            "&client_secret=s3cr3t%26%3D%2B%20%2F%25~&scope=read_all");
}
