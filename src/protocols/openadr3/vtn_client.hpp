#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/errors.hpp"
#include "core/types.hpp"
#include "http/http_client.hpp"
#include "protocols/openadr3/oauth.hpp"

namespace grid_services::openadr3 {

// The VTN has no such object, or does not show it to this client (404).
// Transient, as for a page of a listing; callers that expect it catch it.
class NotFound : public AdapterError {
public:
  explicit NotFound(const std::string &message)
      : AdapterError(Kind::Transient, message) {}
};

// The VTN already has the object (409).
class Conflict : public AdapterError {
public:
  explicit Conflict(const std::string &message)
      : AdapterError(Kind::Permanent, message) {}
};

// The VTN does not let this client do it, even with a fresh token (403).
class Forbidden : public AdapterError {
public:
  explicit Forbidden(const std::string &message)
      : AdapterError(Kind::Permanent, message) {}
};

// The VTN refused the request as invalid (400).
class BadRequest : public AdapterError {
public:
  explicit BadRequest(const std::string &message)
      : AdapterError(Kind::Permanent, message) {}
};

// Query parameters, in order; values are percent-encoded when sent.
using Query = std::vector<std::pair<std::string, std::string>>;

// The objects of a listing, read a page at a time.
struct Listing {
  // Deduplicated by id, the first kept. Items without a string id are kept
  // as they came.
  std::vector<nlohmann::json> items;
  // Whether it ended on an empty page, so nothing was missed.
  bool complete = true;
  // Why it is not complete.
  std::optional<std::string> incompleteBecause;
};

// The client side of OpenADR 3's REST interface. Requests carry a Bearer
// token from the token endpoint, fetched with the client credentials when
// there is none or it is about to expire, and once more when the VTN
// answers 401 or 403. Every message, without headers, is recorded for
// takeExchange; neither the secret nor a token is ever recorded.
//
// Errors are AdapterErrors: NotFound, Conflict, Forbidden and BadRequest
// for those statuses, transient for 408, 425, 429, 5xx and an answer that
// is not JSON, and permanent for refused credentials and other 4xx. Each message
// reads "<METHOD> <path> gave <status>", with what the problem body says.
class VtnClient {
public:
  static constexpr int pageLimit = 50;
  static constexpr int maxPages = 100;
  static constexpr std::size_t maxExchangeBody = 64 * 1024;
  static constexpr std::size_t exchangeKeepEachEnd = 20;

  // `baseUrl` is the VTN's versioned base; paths are appended to it. Throws
  // AdapterError::permanent when it or the token URL is not an absolute
  // http or https URL. `clock` defaults to the system's.
  VtnClient(std::string baseUrl, ClientCredentials credentials,
            std::unique_ptr<http::HttpClient> http,
            std::function<Timestamp()> clock = nullptr);

  // The JSON answer to GET `path`, relative to the base.
  nlohmann::json get(const std::string &path, const Query &query = {});
  // Every object GET `path` lists, read pageLimit at a time with skip and
  // limit until a page is empty. A short page does not end it. It also ends,
  // incomplete, when a page has no object it has not seen, or after
  // maxPages.
  Listing list(const std::string &path, Query query);
  // The JSON answer to POST `path` with `body`.
  nlohmann::json post(const std::string &path, const nlohmann::json &body);

  // Fetches a token now, whatever the cache holds.
  void refreshToken();
  void dropToken();

  // The messages exchanged since the last call, and clears them. Null when
  // there were none. Each is
  //
  //   {"direction": "to_program", "at", "format": "json", "method", "url",
  //    "body"} or
  //   {"direction": "from_program", "at", "format": "json", "status", "body"}
  //
  // A body over maxExchangeBody bytes is cut, ends "…[truncated, N bytes]"
  // and its entry has "truncated": true. Of more than twice
  // exchangeKeepEachEnd messages, the first and last exchangeKeepEachEnd
  // are kept, and the first kept after the gap has "omitted_before": the
  // number left out.
  nlohmann::json takeExchange();

private:
  // Sends a request to the VTN with the current token, fetching one first
  // if needed, and again once on a 401 or 403. Returns the JSON answer to
  // a 2xx and throws for anything else.
  nlohmann::json call(http::Method method, const std::string &path,
                      const Query &query, const std::string *body);
  http::Request apiRequest(http::Method method, const std::string &path,
                           const Query &query, const std::string *body) const;
  void ensureToken();
  // Sends `request` and records it, with `shownBody` as its body, and the
  // response, redacted when it is the token endpoint's.
  http::Response transfer(const http::Request &request,
                          const std::string &shownBody, bool tokenEndpoint);
  void record(nlohmann::json entry, const std::string &body);

  std::string baseUrl_;
  ClientCredentials credentials_;
  std::unique_ptr<http::HttpClient> http_;
  std::function<Timestamp()> clock_;
  std::optional<AccessToken> token_;
  nlohmann::json exchange_ = nlohmann::json::array();
};

} // namespace grid_services::openadr3
