#include "protocols/openadr3/reporter.hpp"

#include <algorithm>
#include <utility>

#include "core/errors.hpp"
#include "protocols/openadr3/openadr3_adapter.hpp"

namespace grid_services::openadr3 {

namespace {

using json = nlohmann::json;

// The status of the last answer in an exchange, if one came.
std::optional<std::string> lastStatus(const json &exchange) {
  if (!exchange.is_array()) {
    return std::nullopt;
  }
  for (auto entry = exchange.rbegin(); entry != exchange.rend(); ++entry) {
    if (!entry->is_object()) {
      continue;
    }
    const auto status = entry->find("status");
    if (entry->value("direction", "") == "from_program" &&
        status != entry->end() && status->is_number_integer()) {
      return std::to_string(status->get<long>());
    }
  }
  return std::nullopt;
}

std::optional<std::string> objectId(const json &object) {
  if (!object.is_object()) {
    return std::nullopt;
  }
  const auto id = object.find("id");
  if (id == object.end() || !id->is_string() ||
      !isObjectId(id->get<std::string>())) {
    return std::nullopt;
  }
  return id->get<std::string>();
}

} // namespace

Reporter::Reporter(VtnClient &client, Openadr3Store &store,
                   const ReportSetup &setup,
                   const std::function<Timestamp()> &wallClock,
                   const Openadr3Options &options)
    : client_(client), store_(store), setup_(setup), wallClock_(wallClock),
      options_(options) {}

std::chrono::seconds Reporter::retryDelay(int attempts) const {
  auto delay = options_.reportRetry;
  for (int i = 1; i < attempts && delay < options_.reportRetryMax; ++i) {
    delay *= 2;
  }
  return std::min(delay, options_.reportRetryMax);
}

void Reporter::sendDue(const Program &program, const std::string &venName,
                       ProgramEventSink &sink,
                       std::vector<std::string> &failures) {
  const auto rows = store_.dueReports(wallClock_(), batch);
  for (std::size_t i = 0; i < rows.size(); ++i) {
    const auto &row = rows[i];
    // Each report's delivery carries only its own exchange.
    client_.takeExchange();
    bool posting = false;
    bool transient = false;
    std::string why;
    try {
      // The clock is read again for each row, as each may take a while.
      send(row, program, venName, wallClock_(), posting, sink);
      continue;
    } catch (const AdapterError &error) {
      if (error.kind() == AdapterError::Kind::Stopped) {
        throw;
      }
      why = error.what();
      transient = error.kind() == AdapterError::Kind::Transient;
    } catch (const std::exception &error) {
      why = error.what();
    }
    // Tried again later; once posted, only after the VTN is checked.
    const auto attempts = row.attempts + 1;
    const auto failedAt = wallClock_();
    update(row, ReportStatus::Pending, attempts,
           posting || row.outcomeUnknown, failedAt + retryDelay(attempts),
           row.vtnReportId, "retrying: " + why);
    failures.push_back("report " + row.reportName + ": " + why);
    if (transient) {
      // The VTN or SolarNetwork is failing: the rest are not tried now, each
      // waiting on it in turn, but after the shortest retry delay, so that a
      // report that fails alone does not hold them back for longer.
      for (auto held = rows.begin() + static_cast<std::ptrdiff_t>(i) + 1;
           held != rows.end(); ++held) {
        update(*held, ReportStatus::Pending, held->attempts,
               held->outcomeUnknown, failedAt + retryDelay(1),
               held->vtnReportId,
               "held back, as report " + row.reportName +
                   " could not be sent: " + why);
      }
      return;
    }
  }
}

void Reporter::send(const ReportRow &row, const Program &program,
                    const std::string &venName, Timestamp now, bool &posting,
                    ProgramEventSink &sink) {
  const auto *point =
      findPoint(setup_.points, row.payloadType, row.readingType);
  if (point == nullptr || !setup_.reader) {
    // Skipped, not failed, so that adding the point back plans it again.
    update(row, ReportStatus::Skipped, row.attempts, row.outcomeUnknown,
           std::nullopt, row.vtnReportId,
           "report point " + row.payloadType + "/" + row.readingType +
               " is no longer configured");
    return;
  }
  if (row.programId != program.id) {
    update(row, ReportStatus::Cancelled, row.attempts, row.outcomeUnknown,
           std::nullopt, row.vtnReportId,
           "the connection now follows program " + program.id);
    return;
  }
  const auto readyAt = row.readyAt.value_or(row.dueAt.value_or(now));
  if (now > readyAt + options_.reportGiveUp) {
    update(row, ReportStatus::Failed, row.attempts, row.outcomeUnknown,
           std::nullopt, row.vtnReportId,
           "gave up: not sent within " +
               std::to_string(options_.reportGiveUp.count()) +
               " h of the data being ready");
    return;
  }
  if (row.intervals.empty()) {
    update(row, ReportStatus::Failed, row.attempts, row.outcomeUnknown,
           std::nullopt, row.vtnReportId, "the report covers no intervals");
    return;
  }
  if (row.outcomeUnknown) {
    if (const auto found = findOnVtn(row, venName)) {
      update(row, ReportStatus::Sent, row.attempts, false, std::nullopt,
             objectId(*found), "found on the VTN");
      return;
    }
  }

  auto &reader = *setup_.reader;
  const auto &source = point->point.source;
  const auto &first = row.intervals.front();
  const auto &last = row.intervals.back();
  const auto from = first.start;
  const auto to = last.start + std::chrono::seconds(last.durationSeconds);

  ReportDelivery delivery;
  delivery.report = row.reportName;
  delivery.intervalStart = from;
  delivery.intervalEnd = to;

  // The stream's datums are all in once SolarNetwork has one at or after
  // the end, as SolarNode uploads them in order.
  bool arrived = false;
  const auto recent = reader.describeMostRecent(source.nodeId,
                                                source.sourceId);
  try {
    const auto latest = reader.mostRecent(source.nodeId, source.sourceId);
    arrived = latest && latest->at >= to;
    delivery.reads.push_back(readRecord(source.nodeId, source.sourceId,
                                        "most_recent", recent,
                                        latest ? 1u : 0u, std::nullopt));
  } catch (const datum::DatumError &error) {
    delivery.reads.push_back(readRecord(source.nodeId, source.sourceId,
                                        "most_recent", recent, std::nullopt,
                                        std::string(error.what())));
  }
  if (!arrived && now < readyAt + options_.reportDatumWait) {
    update(row, ReportStatus::Pending, row.attempts, row.outcomeUnknown,
           now + options_.reportRecheck, row.vtnReportId,
           "waiting for datums");
    return;
  }

  // Reaching back an interval lets a difference find the reading before
  // the first.
  const auto readFrom = from - std::chrono::seconds(first.durationSeconds);
  const auto readTo = to + std::chrono::seconds(1);
  std::vector<datum::Datum> datums;
  const auto listed =
      reader.describeList(source.nodeId, source.sourceId, readFrom, readTo);
  try {
    datums = reader.list(source.nodeId, source.sourceId, readFrom, readTo);
    delivery.reads.push_back(readRecord(source.nodeId, source.sourceId,
                                        "list", listed, datums.size(),
                                        std::nullopt,
                                        std::make_pair(from, to)));
  } catch (const datum::DatumError &error) {
    // Tried again later, as the datums may well be there: a report once
    // sent is final, so it is not sent without them.
    throw AdapterError::transient("SolarNetwork could not be read: " +
                                  std::string(error.what()));
  }

  const auto resource =
      row.aggregate ? std::string("AGGREGATED_REPORT") : point->resourceName;
  std::vector<std::pair<ReportInterval, datum::Sample>> values;
  for (const auto &interval : row.intervals) {
    const auto start = interval.start;
    const auto end = start + std::chrono::seconds(interval.durationSeconds);
    auto sample = datum::reduceWindow(datums, source, start, end);
    if (sample.value) {
      *sample.value *= point->factor;
    }
    const bool good =
        sample.value.has_value() && sample.quality == datum::Quality::Good;
    delivery.payload.push_back(
        {{"rid", resource + "/" + row.payloadType},
         {"point_id", point->point.pointId},
         {"interval_id", interval.id},
         {"dtstart", isoTime(start)},
         {"duration_seconds", interval.durationSeconds},
         {"value", good ? json(*sample.value) : json(nullptr)},
         {"units", point->units},
         {"quality", toString(sample.quality)},
         {"source", sourceRecord(source)}});
    values.emplace_back(interval, sample);
  }
  const auto body = reportBody(row, venName, values, *point);

  // Marked first, so that a post whose answer is lost is looked for on the
  // VTN before it is made again.
  const auto attempts = row.attempts + 1;
  update(row, ReportStatus::Pending, attempts, true,
         now + retryDelay(attempts), row.vtnReportId, "sending");
  posting = true;

  // The response code is the post's, taken with its exchange before the
  // VTN's reports are looked up after a 409.
  const auto takeExchange = [&] {
    auto taken = client_.takeExchange();
    if (!delivery.responseCode) {
      delivery.responseCode = lastStatus(taken);
    }
    if (!delivery.exchange.is_array()) {
      delivery.exchange = std::move(taken);
    } else if (taken.is_array()) {
      for (auto &entry : taken) {
        delivery.exchange.push_back(std::move(entry));
      }
    }
  };
  const auto deliver = [&](bool ok, const std::string &message) {
    delivery.ok = ok;
    delivery.message = message;
    takeExchange();
    sink.reportDelivered(delivery);
  };
  const auto failed = [&](const AdapterError &error) {
    deliver(false, error.what());
    update(row, ReportStatus::Failed, attempts, false, std::nullopt,
           row.vtnReportId, std::string(error.what()));
  };
  json answer;
  std::optional<std::string> conflict;
  try {
    answer = client_.post("/reports", body);
  } catch (const Conflict &error) {
    conflict = error.what();
  } catch (const BadRequest &error) {
    failed(error);
    return;
  } catch (const NotFound &error) {
    failed(error);
    return;
  } catch (const Forbidden &error) {
    failed(error);
    return;
  } catch (const AdapterError &error) {
    if (error.kind() != AdapterError::Kind::Stopped) {
      deliver(false, error.what());
    }
    throw;
  } catch (const std::exception &error) {
    deliver(false, error.what());
    throw;
  }
  if (conflict) {
    // The VTN may keep report names unique among all its VENs, so a 409
    // means it has this report only if it lists it as this VEN's.
    takeExchange();
    std::optional<json> found;
    try {
      found = findOnVtn(row, venName);
    } catch (const AdapterError &error) {
      if (error.kind() != AdapterError::Kind::Stopped) {
        deliver(false, *conflict + "; looking for the report failed: " +
                           error.what());
      }
      throw;
    } catch (const std::exception &error) {
      deliver(false,
              *conflict + "; looking for the report failed: " + error.what());
      throw;
    }
    if (found) {
      const std::string already = "the VTN already has this report";
      deliver(true, already);
      update(row, ReportStatus::Sent, attempts, false, std::nullopt,
             objectId(*found), already);
    } else {
      const auto why = *conflict +
                       "; the VTN has a report of this name, but does not "
                       "list it as this VEN's";
      deliver(false, why);
      update(row, ReportStatus::Failed, attempts, false, std::nullopt,
             row.vtnReportId, why);
    }
    return;
  }
  deliver(true, "");
  update(row, ReportStatus::Sent, attempts, false, std::nullopt,
         objectId(answer), std::nullopt);
}

std::optional<json> Reporter::findOnVtn(const ReportRow &row,
                                        const std::string &venName) {
  const auto listing = client_.list(
      "/reports", {{"eventID", row.programEventId}, {"clientName", venName}});
  // Every VEN of the event uses the same names, and the VTN may not filter
  // by client, so the report must also be this VEN's, for this event.
  const auto is = [](const json &item, const char *name,
                     const std::string &expected) {
    const auto found = item.find(name);
    return found != item.end() && found->is_string() &&
           found->get<std::string>() == expected;
  };
  for (const auto &item : listing.items) {
    if (item.is_object() && is(item, "reportName", row.reportName) &&
        is(item, "clientName", venName) &&
        is(item, "eventID", row.programEventId)) {
      return std::optional<json>(std::in_place, item);
    }
  }
  return std::nullopt;
}

void Reporter::update(const ReportRow &row, ReportStatus status, int attempts,
                      bool outcomeUnknown, std::optional<Timestamp> dueAt,
                      std::optional<std::string> vtnReportId,
                      std::optional<std::string> message) {
  store_.updateReport(row.id, {status, attempts, outcomeUnknown, dueAt,
                               std::move(vtnReportId), std::move(message)});
}

} // namespace grid_services::openadr3
