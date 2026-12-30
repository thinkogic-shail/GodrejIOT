#include "../src/status_ack_policy.h"
#include "../src/lcd_policy.h"
#include "support/memory_files.h"
#include <assert.h>
#include <stdio.h>

struct Delivery {
  Consumption::Queue& queue;
  bool sent = false, attempted = false;
  uint64_t inFlight = 0;
  std::string expectedId;
  explicit Delivery(Consumption::Queue& q) : queue(q) {}
  void publish(uint64_t id, bool successful = true) {
    Consumption::Record record; assert(queue.get(id, record));
    inFlight = id; attempted = true; sent = sent || successful;
    expectedId = StatusAckPolicy::consumptionId(record.boot, record.id, record.epoch);
  }
  bool heartbeatAllowed() const { return StatusAckPolicy::heartbeatAllowed(attempted, inFlight); }
  bool ack(const std::string& code, const std::string& receivedId,
           const std::string& message = "Successfully Inserted Record.",
           const std::string& type = "Status") {
    if (!StatusAckPolicy::consumptionAcknowledged(sent, inFlight, expectedId, receivedId,
                                                type, code, message)) return false;
    assert(queue.erase(inFlight));
    sent = attempted = false; inFlight = 0; expectedId.clear(); return true;
  }

};

Consumption::Record beverage(Consumption::Queue& queue) {
  Consumption::Record r;
  r.ready = true; r.boot = 0x1234; r.epoch = 1798556643;
  r.machineId = 355; r.button = 2; r.uniqueCode = "PH1-5C-02";
  assert(queue.create(r));
  const std::string id = StatusAckPolicy::consumptionId(r.boot, r.id, r.epoch);
  r.payload = "{\"RequestType\":\"Status\",\"StatusDateTime\":\"2026-12-29 08:34:03 PM\",\"ButtonNo\":\"2\",\"RequestId\":\"" + id + "\"}";
  assert(queue.put(r)); return r;
}

int main() {
  using StatusAckPolicy::Acknowledgement;
  const std::string hb = "Heartbeat processed.|20|2|25A033900101|1";
  const std::string success = "Successfully Inserted Record.|20|2|25A033900101|1";
  assert(StatusAckPolicy::classify("Status", "HB", hb) == Acknowledgement::Heartbeat);
  assert(StatusAckPolicy::classify("Status", "HB", success) == Acknowledgement::Heartbeat);
  assert(StatusAckPolicy::classify("Status", "00", success) == Acknowledgement::ConsumptionSuccess);
  assert(StatusAckPolicy::classify("Info-IOT", "00", success) == Acknowledgement::Ignore);
  MemoryFiles files; Consumption::Queue queue;
  assert(queue.begin(files, 2000, 640 * 1024));
  Delivery delivery(queue);
  assert(delivery.heartbeatAllowed());
  auto first = beverage(queue);
  const std::string firstId = StatusAckPolicy::consumptionId(first.boot, first.id, first.epoch);
  assert(firstId.size() <= 100);
  assert(firstId == StatusAckPolicy::consumptionId(first.boot, first.id, first.epoch));
  assert(firstId != StatusAckPolicy::consumptionId(first.boot + 1, first.id, first.epoch));
  assert(firstId != StatusAckPolicy::consumptionId(first.boot, first.id + 1, first.epoch));
  assert(firstId != StatusAckPolicy::consumptionId(first.boot, first.id, first.epoch + 1));
  assert(!delivery.ack("HB", "", hb) && !delivery.ack("00", firstId, success));
  delivery.publish(first.id, false);
  assert(!delivery.heartbeatAllowed());
  assert(!delivery.ack("HB", "", hb) && !delivery.ack("00", firstId, success));
  delivery.publish(first.id);
  assert(!delivery.heartbeatAllowed());
  for (unsigned i = 0; i < 5; ++i) {
    assert(!delivery.ack("HB", "", hb));
    assert(!delivery.ack("HB", firstId, hb));
  }
  assert(queue.size() == 1);
  assert(!delivery.ack("00", "", success)); // Missing/null ID never deletes new-device data.
  assert(!delivery.ack("00", "another-record", success));
  assert(!delivery.ack("01", firstId, "Machine status processing busy."));
  assert(!delivery.ack("", firstId, ""));
  assert(!delivery.ack("00", firstId, success, "Info-IOT"));
  assert(!delivery.ack("00", firstId, "Invalid ErrorLevel or ErrorNo."));
  assert(!delivery.ack("00", firstId, "Skipped Record. No insertion required.|20|2|serial|1"));
  assert(!delivery.ack("00", firstId, "Heartbeat processed.|20|2|serial|1"));
  assert(!delivery.ack("00", firstId, "Skip Error, Successfully Inserted Record."));
  assert(queue.size() == 1 && !delivery.heartbeatAllowed());
  uint32_t retry = 10000;
  for (unsigned i = 0; i < 8; ++i) {
    delivery.publish(first.id);
    assert(delivery.expectedId == firstId && !delivery.heartbeatAllowed());
    assert(!delivery.ack("HB", "", hb));
    Consumption::Record unchanged; assert(queue.get(first.id, unchanged));
    assert(unchanged.payload == first.payload && unchanged.epoch == first.epoch);
    retry = LcdPolicy::nextRetry(retry);
  }
  assert(retry == 60000 && queue.size() == 1);
  assert(delivery.ack("00", firstId, success));
  assert(queue.size() == 0 && delivery.heartbeatAllowed());
  assert(!delivery.ack("00", firstId, success));
  auto second = beverage(queue);
  delivery.publish(second.id);
  assert(delivery.expectedId != firstId);
  assert(!delivery.ack("HB", "", hb));
  assert(!delivery.ack("00", firstId, success)); // Delayed A ACK cannot delete B.
  assert(queue.size() == 1);
  Consumption::Queue reboot;
  assert(reboot.begin(files, 2000, 640 * 1024));
  Consumption::Record restored; assert(reboot.get(second.id, restored));
  assert(restored.payload == second.payload && restored.epoch == second.epoch);
  Delivery reconnect(reboot);
  const std::string secondId = delivery.expectedId;
  assert(!reconnect.ack("00", secondId, success));
  reconnect.publish(restored.id);
  assert(reconnect.expectedId == secondId);
  assert(!reconnect.ack("HB", "", hb));
  assert(!reconnect.ack("00", firstId, success));
  assert(reconnect.ack("00", secondId, "Duplicate Record. Skipped.|20|2|serial|1"));
  assert(reboot.size() == 0 && reconnect.heartbeatAllowed());
  for (const char* message : {"Successfully Inserted Record.", "Duplicate Record. Skipped.",
                            "Skip Duplicate, Successfully Inserted Record."}) {
    auto next = beverage(reboot); reconnect.publish(next.id);
    const std::string id = reconnect.expectedId;
    assert(reconnect.ack("00", id, message));
  }
  Consumption::Queue empty; assert(empty.begin(files, 2000, 640 * 1024) && empty.size() == 0);
  puts("Stable RequestId, delayed/duplicate ACK isolation, HB handling and persistent retry tests passed");
}
