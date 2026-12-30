#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string>

namespace StatusAckPolicy {
inline std::string consumptionId(uint64_t boot, uint64_t record, int64_t epoch) {
  char value[80];
  snprintf(value, sizeof(value), "lcd-consumption:%016llX:%016llX:%016llX",
      static_cast<unsigned long long>(boot), static_cast<unsigned long long>(record),
      static_cast<unsigned long long>(epoch));
  return value;
}
enum class Acknowledgement { Ignore, Heartbeat, ConsumptionSuccess, Failure };
inline Acknowledgement classify(const std::string& requestType,
                               const std::string& errorCode,
                               const std::string& errorMessage) {
  if (requestType != "Status") return Acknowledgement::Ignore;
  if (errorCode == "HB") return Acknowledgement::Heartbeat;
  if (errorCode != "00") return Acknowledgement::Failure;
  // The supplied procedure still returns 00 for invalid numeric codes. Older
  // procedures also returned 00 for skipped heartbeat updates. Neither confirms
  // insertion of a beverage; keep its queued record rather than deleting it.
  std::string message = errorMessage.substr(0, errorMessage.find('|'));
  for (char& c : message) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
  const size_t first = message.find_first_not_of(" \t\r\n");
  if (first != std::string::npos) message.erase(0, first);
  if (message.compare(0, 7, "invalid") == 0 ||
      message.compare(0, 9, "heartbeat") == 0 ||
      message.find("no insertion required") != std::string::npos ||
      message.find("skip error") != std::string::npos) return Acknowledgement::Ignore;
  return Acknowledgement::ConsumptionSuccess;
}
inline bool consumptionAcknowledged(bool sent, uint64_t inFlight,
                                    const std::string& expectedId,
                                    const std::string& receivedId,
                                    const std::string& requestType,
                                    const std::string& errorCode,
                                    const std::string& errorMessage) {
  return sent && inFlight && expectedId.compare(0, 16, "lcd-consumption:") == 0 &&
      expectedId == receivedId && classify(requestType, errorCode, errorMessage) ==
      Acknowledgement::ConsumptionSuccess;
}
constexpr bool heartbeatAllowed(bool consumptionAttempted, uint64_t inFlight) {
  return !consumptionAttempted || !inFlight;
}
}
