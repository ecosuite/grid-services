#include "support/openadr3_fixtures.hpp"

namespace grid_services::testing::openadr3_fixtures {

using json = nlohmann::json;

namespace {

const char *const created = "2026-12-01T09:00:00.000Z";
const char *const modified = "2026-12-01T09:30:00.000Z";

} // namespace

json program(const std::string &id, const std::string &name,
             const std::vector<json> &payloadDescriptors) {
  json object = {{"id", id},
                 {"createdDateTime", created},
                 {"modificationDateTime", modified},
                 {"objectType", "PROGRAM"},
                 {"programName", name}};
  if (!payloadDescriptors.empty()) {
    object["payloadDescriptors"] = payloadDescriptors;
  }
  return object;
}

json payloadDescriptor(const std::string &payloadType,
                       const std::string &units, const std::string &currency) {
  json descriptor = {{"objectType", "EVENT_PAYLOAD_DESCRIPTOR"},
                     {"payloadType", payloadType}};
  if (!units.empty()) {
    descriptor["units"] = units;
  }
  if (!currency.empty()) {
    descriptor["currency"] = currency;
  }
  return descriptor;
}

json payload(const std::string &type, json values) {
  return {{"type", type}, {"values", std::move(values)}};
}

json interval(int id, const std::vector<json> &payloads) {
  return {{"id", id}, {"payloads", payloads}};
}

json interval(int id, const std::string &start, const std::string &duration,
              const std::vector<json> &payloads) {
  return {{"id", id},
          {"intervalPeriod", {{"start", start}, {"duration", duration}}},
          {"payloads", payloads}};
}

json event(const std::string &id, const std::string &start,
           const std::string &duration, const std::vector<json> &intervals,
           const std::string &programId) {
  return {{"id", id},
          {"createdDateTime", created},
          {"modificationDateTime", modified},
          {"objectType", "EVENT"},
          {"programID", programId},
          {"eventName", "Event " + id},
          {"intervalPeriod", {{"start", start}, {"duration", duration}}},
          {"intervals", intervals}};
}

json simpleEvent(const std::string &id, const std::string &start,
                 const std::string &duration, const std::vector<int> &levels,
                 const std::string &programId) {
  std::vector<json> intervals;
  for (std::size_t i = 0; i < levels.size(); ++i) {
    intervals.push_back(interval(
        static_cast<int>(i), {payload("SIMPLE", json::array({levels[i]}))}));
  }
  return event(id, start, duration, intervals, programId);
}

json ven(const std::string &id, const std::string &name,
         const std::vector<json> &targets) {
  return {{"id", id},
          {"createdDateTime", created},
          {"modificationDateTime", modified},
          {"objectType", "VEN"},
          {"venName", name},
          {"targets", targets}};
}

json target(const std::string &type, json values) {
  return {{"type", type}, {"values", std::move(values)}};
}

json report(const std::string &id, const std::string &reportName,
            const std::string &eventId, const std::string &clientName,
            const std::string &programId) {
  return {{"id", id},
          {"createdDateTime", created},
          {"modificationDateTime", modified},
          {"objectType", "REPORT"},
          {"programID", programId},
          {"eventID", eventId},
          {"clientName", clientName},
          {"reportName", reportName},
          {"resources", json::array()}};
}

std::string tokenResponse(const std::string &token, int expiresIn) {
  return json{{"access_token", token},
              {"token_type", "Bearer"},
              {"expires_in", expiresIn}}
      .dump();
}

std::string problem(int status, const std::string &title,
                    const std::string &detail) {
  json body = {{"type", "about:blank"}, {"title", title}, {"status", status}};
  if (!detail.empty()) {
    body["detail"] = detail;
  }
  return body.dump();
}

} // namespace grid_services::testing::openadr3_fixtures
