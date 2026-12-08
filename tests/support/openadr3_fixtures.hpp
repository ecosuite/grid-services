#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

// OpenADR 3.0.1 test data: objects as a VTN sends them, written against the
// OpenAPI spec.
namespace grid_services::testing::openadr3_fixtures {

// The test VTN's versioned base URL, and its path, which ScriptedRest keys
// requests by.
inline const std::string base = "https://vtn.example.com/openadr3/3.0.1";
inline const std::string basePath = "/openadr3/3.0.1";

// A program, with payload descriptors when any are given.
nlohmann::json program(const std::string &id = "program-1",
                       const std::string &name = "site-program",
                       const std::vector<nlohmann::json> &payloadDescriptors =
                           {});

// A payload descriptor of an event or program, with units and currency
// unless they are empty.
nlohmann::json payloadDescriptor(const std::string &payloadType,
                                 const std::string &units = "",
                                 const std::string &currency = "");

// {"type": type, "values": values}
nlohmann::json payload(const std::string &type, nlohmann::json values);

// An interval without its own intervalPeriod.
nlohmann::json interval(int id, const std::vector<nlohmann::json> &payloads);
// An interval with its own intervalPeriod.
nlohmann::json interval(int id, const std::string &start,
                        const std::string &duration,
                        const std::vector<nlohmann::json> &payloads);

// An event of `programId` whose intervals each last `duration` from `start`,
// with the VTN's timestamps.
nlohmann::json event(const std::string &id, const std::string &start,
                     const std::string &duration,
                     const std::vector<nlohmann::json> &intervals,
                     const std::string &programId = "program-1");

// An event with SIMPLE `levels`, one interval each, every one `duration`
// long from `start`.
nlohmann::json simpleEvent(const std::string &id, const std::string &start,
                           const std::string &duration,
                           const std::vector<int> &levels,
                           const std::string &programId = "program-1");

nlohmann::json ven(const std::string &id = "ven-1",
                   const std::string &name = "site-ven",
                   const std::vector<nlohmann::json> &targets = {});

// {"type": type, "values": values}, as in targets.
nlohmann::json target(const std::string &type, nlohmann::json values);

// A report as the VTN lists it.
nlohmann::json report(const std::string &id, const std::string &reportName,
                      const std::string &eventId,
                      const std::string &clientName = "site-ven",
                      const std::string &programId = "program-1");

// The token endpoint's answer.
std::string tokenResponse(const std::string &token = "token-1",
                          int expiresIn = 3600);

// A problem body (RFC 7807).
std::string problem(int status, const std::string &title,
                    const std::string &detail = "");

} // namespace grid_services::testing::openadr3_fixtures
