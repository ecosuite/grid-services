#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/types.hpp"

namespace grid_services::openadr3 {

// What the VEN gets a token with: OAuth 2.0 client credentials (RFC 6749
// section 4.4), sent in the body of a POST to the token endpoint.
struct ClientCredentials {
  std::string tokenUrl;
  std::string clientId;
  std::string clientSecret;
  std::optional<std::string> scope;
};

struct AccessToken {
  std::string value;
  Timestamp expiresAt{};
  // When to fetch another: a little before it expires.
  Timestamp refreshAt{};
};

// How long a token lives when the token endpoint does not say.
inline constexpr std::chrono::seconds defaultTokenLifetime{300};
// How long before a token expires it is replaced, at most; a token that
// lives less than ten times this is replaced when nine tenths of its life
// have passed.
inline constexpr std::chrono::seconds tokenRefreshMargin{30};

// RFC 3986 percent-encoding: everything but the unreserved characters
// (letters, digits, '-', '.', '_' and '~') becomes %XX.
std::string percentEncode(std::string_view text);

// "name=value&..." with both percent-encoded, for a form body or a query.
std::string
formEncode(const std::vector<std::pair<std::string, std::string>> &fields);

// The form body that asks for a token.
std::string tokenRequestBody(const ClientCredentials &credentials);
// The same with the secret replaced by "[redacted]", for the exchange
// record.
std::string redactedTokenRequestBody(const ClientCredentials &credentials);

// Reads the token endpoint's 200 answer. Throws AdapterError: transient
// when it is not JSON or has no access_token, as a broken answer may be
// passing; permanent when its token_type is not Bearer (in any case). An
// expires_in that is not a positive integer gives defaultTokenLifetime.
AccessToken parseTokenResponse(const std::string &body, Timestamp now);

// The token endpoint's answer with its access_token, refresh_token and
// id_token members, at any depth, replaced by "[redacted]", for the exchange
// record. A body that is not JSON is returned as it is, unless it names one
// of those members, when only its size is given.
std::string redactTokenResponse(const std::string &body);

} // namespace grid_services::openadr3
