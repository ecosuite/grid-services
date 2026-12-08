#include "protocols/openadr3/vtn_client.hpp"

#include <algorithm>
#include <cctype>
#include <set>

namespace grid_services::openadr3 {

namespace {

using json = nlohmann::json;

constexpr std::size_t longestProblem = 200;

bool isAbsoluteHttpUrl(const std::string &url) {
  for (const std::string scheme : {"http://", "https://"}) {
    if (url.size() <= scheme.size()) {
      continue;
    }
    std::string prefix = url.substr(0, scheme.size());
    std::transform(prefix.begin(), prefix.end(), prefix.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    if (prefix == scheme && url[scheme.size()] != '/') {
      return true;
    }
  }
  return false;
}

std::string withoutTrailingSlashes(std::string url) {
  while (!url.empty() && url.back() == '/') {
    url.pop_back();
  }
  return url;
}

// The string member, or empty.
std::string text(const json &object, const char *name) {
  const auto found = object.find(name);
  return found != object.end() && found->is_string() ? found->get<std::string>()
                                                     : "";
}

std::string joined(const std::string &first, const std::string &second) {
  auto text = first.empty() || second.empty() ? first + second
                                              : first + ": " + second;
  // A NUL cannot be stored in the error and activity text.
  std::replace(text.begin(), text.end(), '\0', '?');
  if (text.size() > longestProblem) {
    text.resize(longestProblem);
    text += "...";
  }
  return text;
}

// Whether an error status says to try again later: a request timeout (408),
// too early (425), too many requests (429), or a server error.
bool retryable(long status) {
  return status == 408 || status == 425 || status == 429 || status >= 500;
}

// What a problem body (RFC 7807) says: its title and detail.
std::string problemText(const std::string &body) {
  const auto problem = json::parse(body, nullptr, false);
  if (!problem.is_object()) {
    return "";
  }
  return joined(text(problem, "title"), text(problem, "detail"));
}

// What an OAuth error body (RFC 6749 section 5.2) says: its error and
// error_description.
std::string authErrorText(const std::string &body) {
  const auto error = json::parse(body, nullptr, false);
  if (!error.is_object()) {
    return "";
  }
  return joined(text(error, "error"), text(error, "error_description"));
}

// `text` with every byte that is not part of a valid UTF-8 sequence
// replaced by U+FFFD, as a JSON string must be UTF-8, and every NUL too, as
// PostgreSQL cannot store one in jsonb.
std::string validUtf8(const std::string &text) {
  static const std::string replacement = "\xEF\xBF\xBD";
  std::string valid;
  valid.reserve(text.size());
  std::size_t at = 0;
  while (at < text.size()) {
    const auto lead = static_cast<unsigned char>(text[at]);
    std::size_t length = 0;
    unsigned min = 0;
    if (lead > 0 && lead < 0x80) {
      length = 1;
    } else if (lead >= 0xC2 && lead <= 0xDF) {
      length = 2;
      min = 0x80;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
      length = 3;
      min = 0x800;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
      length = 4;
      min = 0x10000;
    }
    bool ok = length > 0 && at + length <= text.size();
    unsigned codePoint = length == 1   ? lead
                         : length == 2 ? lead & 0x1Fu
                         : length == 3 ? lead & 0x0Fu
                                       : lead & 0x07u;
    for (std::size_t i = 1; ok && i < length; ++i) {
      const auto next = static_cast<unsigned char>(text[at + i]);
      ok = (next & 0xC0) == 0x80;
      codePoint = (codePoint << 6) | (next & 0x3Fu);
    }
    ok = ok && codePoint >= min && codePoint <= 0x10FFFF &&
         !(codePoint >= 0xD800 && codePoint <= 0xDFFF);
    if (ok) {
      valid.append(text, at, length);
      at += length;
    } else {
      valid += replacement;
      ++at;
    }
  }
  return valid;
}

// The length of the longest prefix of valid UTF-8 `text` that has at most
// `size` bytes and does not split a character.
std::size_t utf8Cut(const std::string &text, std::size_t size) {
  if (size >= text.size()) {
    return text.size();
  }
  auto cut = size;
  while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
    --cut;
  }
  return cut;
}

} // namespace

VtnClient::VtnClient(std::string baseUrl, ClientCredentials credentials,
                     std::unique_ptr<http::HttpClient> http,
                     std::function<Timestamp()> clock)
    : baseUrl_(withoutTrailingSlashes(std::move(baseUrl))),
      credentials_(std::move(credentials)), http_(std::move(http)),
      clock_(clock ? std::move(clock)
                   : std::function<Timestamp()>(
                         [] { return grid_services::now(); })) {
  if (!isAbsoluteHttpUrl(baseUrl_)) {
    throw AdapterError::permanent("the VTN URL \"" + baseUrl_ +
                                  "\" is not an absolute http or https URL");
  }
  if (!isAbsoluteHttpUrl(credentials_.tokenUrl)) {
    throw AdapterError::permanent("the token URL \"" + credentials_.tokenUrl +
                                  "\" is not an absolute http or https URL");
  }
}

json VtnClient::get(const std::string &path, const Query &query) {
  return call(http::Method::Get, path, query, nullptr);
}

Listing VtnClient::list(const std::string &path, Query query) {
  query.emplace_back("skip", "0");
  query.emplace_back("limit", std::to_string(pageLimit));
  const auto skip = query.size() - 2;

  Listing listing;
  std::set<std::string> seen;
  std::size_t received = 0;
  for (int page = 0; page < maxPages; ++page) {
    query[skip].second = std::to_string(received);
    const auto items = call(http::Method::Get, path, query, nullptr);
    if (!items.is_array()) {
      throw AdapterError::transient("the VTN's answer to GET " + path +
                                    " is not a list");
    }
    if (items.empty()) {
      return listing;
    }
    received += items.size();
    bool anyNew = false;
    for (const auto &item : items) {
      const auto id = item.is_object() ? item.find("id") : item.end();
      if (id == item.end() || !id->is_string()) {
        listing.items.push_back(item);
      } else if (seen.insert(id->get<std::string>()).second) {
        listing.items.push_back(item);
        anyNew = true;
      }
    }
    if (!anyNew) {
      listing.complete = false;
      listing.incompleteBecause = "the VTN repeated a page";
      return listing;
    }
  }
  listing.complete = false;
  listing.incompleteBecause =
      "more than " + std::to_string(pageLimit * maxPages) + " objects";
  return listing;
}

json VtnClient::post(const std::string &path, const json &body) {
  const auto text = body.dump();
  return call(http::Method::Post, path, {}, &text);
}

void VtnClient::refreshToken() {
  token_.reset();
  http::Request request;
  request.method = http::Method::Post;
  request.url = credentials_.tokenUrl;
  request.body = tokenRequestBody(credentials_);
  request.headers = {"Content-Type: application/x-www-form-urlencoded",
                     "Accept: application/json"};
  const auto issuedAt = clock_();
  const auto response =
      transfer(request, redactedTokenRequestBody(credentials_), true);

  const auto status = response.status;
  if (status == 200) {
    token_ = parseTokenResponse(response.body, issuedAt);
    return;
  }
  if (status == 400 || status == 401 || status == 403) {
    const auto why = authErrorText(response.body);
    throw AdapterError::permanent(
        "the VTN refused the connection's client credentials (" +
        (why.empty() ? "the token endpoint gave " + std::to_string(status)
                     : why) +
        ")");
  }
  if (status == 404 || status == 405) {
    throw AdapterError::permanent("no token endpoint at " +
                                  credentials_.tokenUrl);
  }
  auto message = "the token endpoint at " + credentials_.tokenUrl + " gave " +
                 std::to_string(status);
  if (const auto problem = problemText(response.body); !problem.empty()) {
    message += ": " + problem;
  }
  if (retryable(status)) {
    throw AdapterError::transient(message);
  }
  throw AdapterError::permanent(message);
}

void VtnClient::dropToken() { token_.reset(); }

void VtnClient::ensureToken() {
  if (!token_ || clock_() >= token_->refreshAt) {
    refreshToken();
  }
}

http::Request VtnClient::apiRequest(http::Method method,
                                    const std::string &path,
                                    const Query &query,
                                    const std::string *body) const {
  http::Request request;
  request.method = method;
  request.url =
      baseUrl_ + path + (query.empty() ? "" : "?" + formEncode(query));
  request.headers = {"Authorization: Bearer " + token_->value,
                     "Accept: application/json"};
  if (body != nullptr) {
    request.headers.push_back("Content-Type: application/json");
    request.body = *body;
  }
  return request;
}

json VtnClient::call(http::Method method, const std::string &path,
                     const Query &query, const std::string *body) {
  ensureToken();
  auto request = apiRequest(method, path, query, body);
  auto response = transfer(request, request.body, false);
  if (response.status == 401 || response.status == 403) {
    // The token may have expired early or been revoked: one more try with a
    // fresh one.
    refreshToken();
    request = apiRequest(method, path, query, body);
    response = transfer(request, request.body, false);
  }

  const auto what = http::toString(method) + " " + path;
  if (response.ok()) {
    auto answer = json::parse(response.body, nullptr, false);
    if (answer.is_discarded()) {
      throw AdapterError::transient("the VTN's answer to " + what +
                                    " is not JSON");
    }
    return answer;
  }

  const auto status = response.status;
  auto message = what + " gave " + std::to_string(status);
  if (const auto problem = problemText(response.body); !problem.empty()) {
    message += ": " + problem;
  }
  switch (status) {
  case 400:
    throw BadRequest(message);
  case 401:
    dropToken();
    throw AdapterError::permanent(
        "the VTN does not accept the connection's token: " + message);
  case 403:
    throw Forbidden(message);
  case 404:
    throw NotFound(message);
  case 409:
    throw Conflict(message);
  default:
    break;
  }
  if (retryable(status)) {
    throw AdapterError::transient(message);
  }
  throw AdapterError::permanent(message);
}

http::Response VtnClient::transfer(const http::Request &request,
                                   const std::string &shownBody,
                                   bool tokenEndpoint) {
  record({{"direction", "to_program"},
          {"at", toIso8601(clock_())},
          {"format", "json"},
          {"method", http::toString(request.method)},
          {"url", request.url}},
         shownBody);
  auto response = http_->send(request);
  record({{"direction", "from_program"},
          {"at", toIso8601(clock_())},
          {"format", "json"},
          {"status", response.status}},
         tokenEndpoint ? redactTokenResponse(response.body) : response.body);
  return response;
}

void VtnClient::record(json entry, const std::string &body) {
  auto shown = validUtf8(body);
  if (shown.size() > maxExchangeBody) {
    shown.resize(utf8Cut(shown, maxExchangeBody));
    shown += "\xE2\x80\xA6[truncated, " + std::to_string(body.size()) +
             " bytes]";
    entry["truncated"] = true;
  }
  entry["body"] = std::move(shown);
  exchange_.push_back(std::move(entry));
}

json VtnClient::takeExchange() {
  if (exchange_.empty()) {
    return nullptr;
  }
  auto taken = std::move(exchange_);
  exchange_ = json::array();
  if (taken.size() <= 2 * exchangeKeepEachEnd) {
    return taken;
  }
  auto bounded = json::array();
  const auto omitted = taken.size() - 2 * exchangeKeepEachEnd;
  for (std::size_t i = 0; i < taken.size(); ++i) {
    if (i < exchangeKeepEachEnd) {
      bounded.push_back(std::move(taken[i]));
    } else if (i >= exchangeKeepEachEnd + omitted) {
      if (i == exchangeKeepEachEnd + omitted) {
        taken[i]["omitted_before"] = omitted;
      }
      bounded.push_back(std::move(taken[i]));
    }
  }
  return bounded;
}

} // namespace grid_services::openadr3
