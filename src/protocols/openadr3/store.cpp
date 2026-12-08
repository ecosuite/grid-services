#include "protocols/openadr3/store.hpp"

#include <stdexcept>

#include "core/errors.hpp"

namespace grid_services::openadr3 {

std::vector<Target> parseTargets(const nlohmann::json &targets) {
  if (!targets.is_array()) {
    throw std::invalid_argument("targets is not an array");
  }
  std::vector<Target> parsed;
  for (std::size_t i = 0; i < targets.size(); ++i) {
    const auto &entry = targets[i];
    const std::string where = "targets entry " + std::to_string(i);
    if (!entry.is_object()) {
      throw std::invalid_argument(where + " is not an object");
    }
    const auto type = entry.find("type");
    if (type == entry.end() || !type->is_string() ||
        type->get<std::string>().empty()) {
      throw std::invalid_argument(where + " has no type");
    }
    const auto values = entry.find("values");
    if (values == entry.end() || !values->is_array()) {
      throw std::invalid_argument(where + " has no values array");
    }
    Target target{type->get<std::string>(), {}};
    for (const auto &value : *values) {
      if (!value.is_string()) {
        throw std::invalid_argument(where +
                                    " has a value that is not a string");
      }
      target.values.push_back(value.get<std::string>());
    }
    parsed.push_back(std::move(target));
  }
  return parsed;
}

std::string toString(ReportStatus status) {
  switch (status) {
  case ReportStatus::Sent:
    return "sent";
  case ReportStatus::Failed:
    return "failed";
  case ReportStatus::Skipped:
    return "skipped";
  case ReportStatus::Cancelled:
    return "cancelled";
  default:
    return "pending";
  }
}

ReportStatus parseReportStatus(const std::string &value) {
  if (value == "pending") {
    return ReportStatus::Pending;
  }
  if (value == "sent") {
    return ReportStatus::Sent;
  }
  if (value == "failed") {
    return ReportStatus::Failed;
  }
  if (value == "skipped") {
    return ReportStatus::Skipped;
  }
  if (value == "cancelled") {
    return ReportStatus::Cancelled;
  }
  throw std::invalid_argument("unknown report status " + value);
}

Openadr3Store &openadr3Store(RunnerStore &store) {
  auto *openadr3 = dynamic_cast<Openadr3Store *>(&store);
  if (openadr3 == nullptr) {
    throw AdapterError::permanent(
        "the worker's store has no OpenADR 3 settings");
  }
  return *openadr3;
}

} // namespace grid_services::openadr3
