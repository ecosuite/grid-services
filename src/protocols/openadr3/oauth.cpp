#include "protocols/openadr3/oauth.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <iterator>
#include <string>

#include <nlohmann/json.hpp>

#include "core/errors.hpp"

namespace grid_services::openadr3 {

namespace {

constexpr const char *redacted = "[redacted]";

bool isUnreserved(unsigned char c) {
  return std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~';
}

std::vector<std::pair<std::string, std::string>>
tokenRequestFields(const ClientCredentials &credentials) {
  std::vector<std::pair<std::string, std::string>> fields{
      {"grant_type", "client_credentials"},
      {"client_id", credentials.clientId},
      {"client_secret", credentials.clientSecret}};
  if (credentials.scope) {
    fields.emplace_back("scope", *credentials.scope);
  }
  return fields;
}

constexpr const char *tokenMembers[] = {"access_token", "refresh_token",
                                        "id_token"};

// Redacts the token members of `value` and of everything within it.
void redactTokens(nlohmann::json &value) {
  if (value.is_object()) {
    for (auto &[name, member] : value.items()) {
      if (std::find(std::begin(tokenMembers), std::end(tokenMembers), name) !=
          std::end(tokenMembers)) {
        member = redacted;
      } else {
        redactTokens(member);
      }
    }
  } else if (value.is_array()) {
    for (auto &element : value) {
      redactTokens(element);
    }
  }
}

} // namespace

std::string percentEncode(std::string_view text) {
  static constexpr char hex[] = "0123456789ABCDEF";
  std::string encoded;
  encoded.reserve(text.size());
  for (const char c : text) {
    const auto byte = static_cast<unsigned char>(c);
    if (isUnreserved(byte)) {
      encoded += c;
    } else {
      encoded += '%';
      encoded += hex[byte >> 4];
      encoded += hex[byte & 0x0f];
    }
  }
  return encoded;
}

std::string
formEncode(const std::vector<std::pair<std::string, std::string>> &fields) {
  std::string encoded;
  for (const auto &[name, value] : fields) {
    if (!encoded.empty()) {
      encoded += '&';
    }
    encoded += percentEncode(name) + "=" + percentEncode(value);
  }
  return encoded;
}

std::string tokenRequestBody(const ClientCredentials &credentials) {
  return formEncode(tokenRequestFields(credentials));
}

std::string redactedTokenRequestBody(const ClientCredentials &credentials) {
  std::string body;
  for (const auto &[name, value] : tokenRequestFields(credentials)) {
    if (!body.empty()) {
      body += '&';
    }
    body += percentEncode(name) + "=" +
            (name == "client_secret" ? std::string(redacted)
                                     : percentEncode(value));
  }
  return body;
}

AccessToken parseTokenResponse(const std::string &body, Timestamp now) {
  const auto response = nlohmann::json::parse(body, nullptr, false);
  if (!response.is_object()) {
    throw AdapterError::transient(
        "the token endpoint's answer is not a JSON object");
  }
  const auto token = response.find("access_token");
  if (token == response.end() || !token->is_string() ||
      token->get<std::string>().empty()) {
    throw AdapterError::transient(
        "the token endpoint's answer has no access_token");
  }
  const auto type = response.find("token_type");
  const std::string typeName =
      type != response.end() && type->is_string() ? type->get<std::string>()
                                                  : "";
  std::string lower = typeName;
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  if (lower != "bearer") {
    throw AdapterError::permanent(
        "the token endpoint issued a token of type \"" +
        typeName.substr(0, 64) + "\"; only Bearer tokens are supported");
  }

  auto lifetime = defaultTokenLifetime;
  const auto expiresIn = response.find("expires_in");
  // JSON reads a positive integer as unsigned. Capped at ten years, so the
  // times cannot overflow.
  if (expiresIn != response.end() && expiresIn->is_number_unsigned() &&
      expiresIn->get<std::uint64_t>() > 0) {
    constexpr std::uint64_t longest = 3650ULL * 86400;
    lifetime = std::chrono::seconds(static_cast<std::int64_t>(
        std::min(expiresIn->get<std::uint64_t>(), longest)));
  }
  const auto margin = std::min(tokenRefreshMargin, lifetime / 10);
  return {token->get<std::string>(), now + lifetime, now + lifetime - margin};
}

std::string redactTokenResponse(const std::string &body) {
  auto response = nlohmann::json::parse(body, nullptr, false);
  if (response.is_discarded()) {
    // Not JSON, such as an error page, unless it mentions a token.
    for (const char *secret : tokenMembers) {
      if (body.find(secret) != std::string::npos) {
        return "[" + std::to_string(body.size()) +
               " bytes that are not JSON, withheld]";
      }
    }
    return body;
  }
  redactTokens(response);
  return response.dump();
}

} // namespace grid_services::openadr3
