#include "lcd_flow.h"
#include "lcd_policy.h"
#include "status_ack_policy.h"
#include "startup_consumption_test.h"
#include "storage.h"
#include "time_sync.h"
#include "mqtt_manager.h"
#include "config.h"
#include "consumption_files.h"
#include <Preferences.h>
#include <ArduinoJson.h>
#include <mutex>
#include <atomic>
#include <vector>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace {
std::recursive_mutex stateMutex;
std::atomic<bool> paused{false};
HardwareSerial uart(1);
Consumption::LittleFiles files;
Consumption::Queue queue;
class StartupMarker : public StartupConsumptionTest::MarkerStore {
 public:
  bool open() { return prefs_.begin("lcd_test", false); }
  bool read(uint64_t& value) override {
    value = prefs_.isKey("state") ? prefs_.getULong64("state", UINT64_MAX) : 0;
    return value != UINT64_MAX;
  }
  bool write(uint64_t value) override { return prefs_.putULong64("state", value) == sizeof(value); }
 private:
  Preferences prefs_;
};
StartupMarker startupMarker;
StartupConsumptionTest::Seeder startupSeeder;
std::vector<uint64_t> currentBootUnknown;
bool enabled = false, healthy = false, waiting = false, overflow = false;
bool rinsing = false, rinseLatched = false, hasRinsed = false;
bool sent = false, attempted = false, wasConnected = false;
uint32_t pollMs = 1000, lastPoll = 0, sentAt = 0, retryMs = 10000, lastRinse = 0;
uint32_t lastStartupTestCheck = 0;
uint64_t pending = 0, inFlight = 0, boot = 0;
std::string expectedRequestId;
String raw;

bool migrateLegacyQueue() {
  Preferences legacy;
  if (!legacy.begin("machine_status", false)) return false;
  if (!legacy.getBool("fs_migrated", false)) {
    if (legacy.isKey("records")) {
      size_t length = legacy.getBytesLength("records");
      if (!length || length > 24000) return false;
      std::vector<char> saved(length + 1, 0);
      if (legacy.getBytes("records", saved.data(), length) != length) return false;
      JsonDocument old;
      if (deserializeJson(old, saved.data()) || !old.is<JsonArray>() || old.size() > 32) return false;
      for (size_t i = 0; i < old.size(); ++i) {
        // Stable IDs make migration resumable after a power cut. No native LCD
        // collection starts until the migration marker is durably committed.
        if (queue.contains(i + 1)) continue;
        JsonObject source = old[i];
        Consumption::Record event;
        event.id = i + 1;
        event.epoch = source["epoch"].as<int64_t>();
        event.uptime = source["uptime"].as<uint32_t>();
        event.machineId = source["MachineId"].as<int>();
        event.button = source["ButtonNo"].as<String>().toInt();
        event.ready = source["PushState"].as<int>() == 1;
        event.uniqueCode = source["UniqueCode"].as<String>().c_str();
        if (source["payload"].is<const char*>()) event.payload = source["payload"].as<const char*>();
        if (!queue.put(event)) return false;
        files.service();
      }
    }
    if (legacy.getBool("suppress", false) && !queue.setSuppressed(true)) return false;
    if (legacy.putBool("fs_migrated", true) != 1) return false;
  }
  // Only discard the legacy blob after every record and the migration marker
  // have been persisted. Failed cleanup is harmless and retried next boot.
  if (legacy.isKey("records")) legacy.remove("records");
  if (legacy.isKey("suppress")) legacy.remove("suppress");
  return true;
}
String command(const char* body) {
  char suffix[8];
  snprintf(suffix, sizeof(suffix), "%X\r", LcdPolicy::commandChecksum(body));
  return String(body) + suffix;
}
bool lcdText(const String& frame, String& text) {
  if (!frame.startsWith("*1R,2,")) return false;
  const int end = frame.lastIndexOf(',');
  if (end < 6) return false;
  String hex = frame.substring(end + 1); hex.trim();
  if (hex.length() < 1 || hex.length() > 3) return false;
  unsigned expected = 0;
  for (size_t i = 0; i < hex.length(); ++i) {
    char c = hex[i];
    int digit = c >= '0' && c <= '9' ? c - '0' :
        c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    if (digit < 0) return false;
    expected = expected * 16 + digit;
  }
  uint8_t checksum = 0;
  for (int i = 0; i <= end; ++i) checksum ^= static_cast<uint8_t>(frame[i]);
  if (expected != static_cast<unsigned>(checksum) + 90) return false;
  text = frame.substring(6, end); text.toUpperCase();
  return text.indexOf(',') >= 0; // Require both LCD fields.
}
void receive(const String& frame) {
  String text;
  if (!lcdText(frame, text)) return;
  const bool processing = text.indexOf("PROCESSING") >= 0;
  if (!processing && queue.suppressed() && !queue.setSuppressed(false)) { healthy = false; return; }
  const auto action = LcdPolicy::transition(true, processing, pending != 0, queue.suppressed());
  if (action == LcdPolicy::Action::Complete) {
    Consumption::Record event;
    if (!queue.get(pending, event)) { healthy = false; return; }
    event.ready = true;
    if (!queue.put(event)) { healthy = false; return; }
    pending = 0;
  }
  if (action == LcdPolicy::Action::Start) {
    int flavour = text.indexOf("FLAVOUR "); int prefix = 8;
    if (flavour < 0) { flavour = text.indexOf("FLAVOR "); prefix = 7; }
    if (flavour >= 0) {
      int start = flavour + prefix;
      while (start < static_cast<int>(text.length()) && text[start] == ' ') ++start;
      int finish = start;
      while (finish < static_cast<int>(text.length()) && isDigit(text[finish])) ++finish;
      int button = text.substring(start, finish).toInt();
      if (button > 0 && (finish == static_cast<int>(text.length()) || text[finish] == ' ' || text[finish] == ',')) {
        if (queue.full()) {
          overflow = true;
          if (!queue.setSuppressed(true)) healthy = false;
          return;
        }
        Consumption::Record event;
        MachineInfo info; Storage::loadMachineInfo(info);
        String unique; Storage::loadUniqueCode(unique);
        event.machineId = info.MachineId; event.uniqueCode = unique.c_str();
        event.button = button; event.epoch = TimeSync::now();
        event.uptime = millis(); event.boot = boot;
        if (!queue.create(event)) { healthy = false; return; }
        pending = event.id;
        if (!event.epoch) currentBootUnknown.push_back(event.id);
      }
    }
  }
  const bool rinseRequired = text.indexOf("PRESS RINSE KEY") >= 0 || text.indexOf("RINSE REQUIRED") >= 0;
  if (!rinseRequired) rinseLatched = false;
  if (LcdPolicy::rinse(rinseRequired, rinsing, rinseLatched, hasRinsed, millis() - lastRinse)) {
    rinseLatched = true; hasRinsed = true; lastRinse = millis();
    uart.print(command("*1,D,w,1,100,"));
  }
}
}
namespace LcdFlow {
bool active() { return enabled; }
static void tick();
void begin() {
  enabled = Storage::deviceProfile() != "godrej_counters";
  if (!enabled) return;
  rinsing = Storage::lcdAutoRinse(); pollMs = Storage::lcdPollInterval();
  boot = (uint64_t(esp_random()) << 32) | esp_random();
  if (!boot) boot = 1;
  healthy = Consumption::mountQueueFilesystem();
  if (!healthy) return;
  // Keep room for the old journal and its compacted replacement simultaneously.
  size_t total = LittleFS.totalBytes();
  if (total <= 128 * 1024) { healthy = false; return; }
  healthy = queue.begin(files, MAX_CONSUMPTION_RECORDS, (total - 128 * 1024) / 2);
  if (!healthy || !migrateLegacyQueue()) { healthy = false; return; }
  for (uint64_t id : queue.ids()) {
    Consumption::Record event;
    if (!queue.get(id, event)) { healthy = false; return; }
    if (!event.ready) {
      if (!queue.setSuppressed(true)) { healthy = false; return; }
      event.ready = true;
      if (!queue.put(event)) { healthy = false; return; }
    }
    files.service();
  }
  if (!startupMarker.open() || !startupSeeder.begin(startupMarker, ENABLE_STARTUP_CONSUMPTION_TEST,
          STARTUP_CONSUMPTION_TEST_BATCH_ID, STARTUP_CONSUMPTION_TEST_COUNT)) {
    healthy = false; return;
  }
  uart.setRxBufferSize(1024);
  uart.begin(VENDING_BAUD_RATE, SERIAL_8N1, VENDING_RX_PIN, VENDING_TX_PIN);
  if (xTaskCreatePinnedToCore([](void*) {
        for (;;) { tick(); vTaskDelay(pdMS_TO_TICKS(10)); }
      }, "lcd", 8192, nullptr, 2, nullptr, 1) != pdPASS) healthy = false;
}
void loop(bool maintenance) {
  std::lock_guard<std::recursive_mutex> lock(stateMutex);
  paused.store(maintenance);
}
static void tick() {
  std::lock_guard<std::recursive_mutex> lock(stateMutex);
  const bool maintenance = paused.load();
  if (!enabled || !healthy) return;
  const uint32_t now = millis();
  const time_t epoch = TimeSync::now();
  if (!startupSeeder.resolveTimestamps(queue, epoch, now)) { healthy = false; return; }
  if (epoch && !currentBootUnknown.empty()) {
    // Bound recovery work per tick so a large offline backlog cannot block
    // main-loop liveness, UART polling or BLE behind the queue mutex.
    for (unsigned count = 0; count < 4 && !currentBootUnknown.empty(); ++count) {
      const uint64_t id = currentBootUnknown.back();
      Consumption::Record event;
      if (!queue.get(id, event)) { healthy = false; return; }
      if (!event.epoch && event.boot == boot) {
        event.epoch = static_cast<int64_t>(epoch) - (now - event.uptime) / 1000;
        if (!queue.put(event)) { healthy = false; return; }
      }
      currentBootUnknown.pop_back();
      files.service();
    }
  }
  if (startupSeeder.blocksPublishing()) {
    if (now - lastStartupTestCheck < 1000) return;
    lastStartupTestCheck = now;
    MachineInfo info; Storage::loadMachineInfo(info);
    String unique; Storage::loadUniqueCode(unique);
    if (!startupSeeder.run(queue, epoch, info.MachineId, unique.c_str(), now)) { healthy = false; return; }
    if (startupSeeder.blocksPublishing()) return;
  }
  if (maintenance) { waiting = false; raw = ""; return; }
  if (waiting) {
    for (int count = 0; count < 128 && uart.available(); ++count) {
      char c = uart.read();
      if (c == '\r' || c == '\n') {
        if (!raw.isEmpty()) {
          String text;
          if (lcdText(raw, text)) { receive(raw); waiting = false; }
          raw = "";
          if (!waiting) break;
        }
      } else if (raw.length() < 512) raw += c;
      else { raw = ""; waiting = false; break; }
    }
    if (now - lastPoll >= 5000) { waiting = false; raw = ""; }
  }
  if (!waiting && now - lastPoll >= pollMs && (!hasRinsed || now - lastRinse >= 3000)) {
    int stale = uart.available(); while (stale-- > 0) uart.read();
    raw = ""; uart.print(command("*1,R,r,1,1,")); lastPoll = now; waiting = true;
  }
}
void publish(bool connected) {
  std::unique_lock<std::recursive_mutex> lock(stateMutex);
  if (!enabled || !healthy) return;
  if (!connected) {
    wasConnected = false; sent = false; attempted = false; inFlight = 0;
    expectedRequestId.clear();
    retryMs = 10000; return;
  }
  if (!wasConnected) {
    sent = false; attempted = false; inFlight = 0;
    expectedRequestId.clear();
    retryMs = 10000; wasConnected = true;
  }
  if (startupSeeder.blocksPublishing()) return;
  if (!TimeSync::now()) return;
  if (!sent) inFlight = queue.firstReady();
  if (!inFlight || (attempted && millis() - sentAt < retryMs)) return;
  Consumption::Record event;
  if (!queue.get(inFlight, event)) { healthy = false; return; }
  const std::string requestId = StatusAckPolicy::consumptionId(event.boot, event.id, event.epoch);
  if (event.payload.empty()) {
    MachineInfo info; if (!Storage::loadMachineInfo(info)) return;
    String unique; if (!Storage::loadUniqueCode(unique)) return;
    if (!event.uniqueCode.empty() && event.uniqueCode != unique.c_str()) return;
    if (event.machineId <= 0) event.machineId = info.MachineId;
    event.uniqueCode = unique.c_str();
    JsonDocument payload;
    payload["MachineId"] = event.machineId;
    payload["UniqueCode"] = unique; payload["ErrorLevel"] = "0"; payload["ErrorNo"] = "1";
    payload["ErrorName"] = "Employee Beverage Info"; payload["RequestType"] = "Status";
    payload["StatusDateTime"] = TimeSync::format(event.epoch, "%Y-%m-%d %I:%M:%S %p");
    payload["ButtonNo"] = String(event.button);
    for (const char* key : {"EmployeeCode", "EmployeeName", "CardNo", "FacilityCode", "IssueType"}) payload[key] = "";
    payload["RequestId"] = requestId.c_str();
    String body; serializeJson(payload, body);
    if (payload.overflowed() || body.length() != measureJson(payload)) { healthy = false; return; }
    event.payload = body.c_str();
    if (!queue.put(event)) { healthy = false; return; }
  } else {
    JsonDocument frozen;
    if (deserializeJson(frozen, event.payload.c_str()) || !frozen.is<JsonObject>()) {
      healthy = false; return;
    }
    if (frozen["RequestId"].isNull() || frozen["RequestId"].as<std::string>().empty()) {
      // Upgrade previously queued payloads once. Keep their original timestamp
      // and business data; persist the stable ID before the first resend.
      frozen["RequestId"] = requestId.c_str();
      String body; serializeJson(frozen, body);
      if (frozen.overflowed() || body.length() != measureJson(frozen)) { healthy = false; return; }
      event.payload = body.c_str();
      if (!queue.put(event)) { healthy = false; return; }
    } else if (frozen["RequestId"].as<std::string>() != requestId) {
      healthy = false; return; // Preserve a conflicting frozen identity for inspection.
    }
  }
  expectedRequestId = requestId;
  String topic = "godrej/sendstatus/" + String(event.uniqueCode.c_str());
  String body(event.payload.c_str());
  lock.unlock(); // A slow socket must not hold up the UART worker.
  const bool published = MqttManager::publishJson(topic, body);
  lock.lock();
  if (attempted) retryMs = LcdPolicy::nextRetry(retryMs);
  attempted = true;
  sent = sent || published;
  sentAt = millis();
}
bool heartbeatAllowed() {
  std::lock_guard<std::recursive_mutex> lock(stateMutex);
  return StatusAckPolicy::heartbeatAllowed(attempted, inFlight);
}
bool acknowledge(const String& json) {
  std::lock_guard<std::recursive_mutex> lock(stateMutex);
  JsonDocument doc; if (deserializeJson(doc, json)) return false;
  JsonVariantConst ack = doc.is<JsonArray>() ? doc[0].as<JsonVariantConst>() : doc.as<JsonVariantConst>();
  const std::string type = ack["RequestType"].as<std::string>();
  const std::string code = ack["ErrorCode"].as<std::string>();
  const std::string message = ack["ErrorMessage"].as<std::string>();
  // Recognize HB in either profile before it can reach the provisioning parser.
  if (StatusAckPolicy::classify(type, code, message) == StatusAckPolicy::Acknowledgement::Heartbeat)
    return true;
  if (!enabled || type != "Status") return false;
  if (healthy && StatusAckPolicy::consumptionAcknowledged(sent, inFlight, expectedRequestId,
          ack["RequestId"].as<std::string>(), type, code, message)) {
    if (!queue.erase(inFlight)) { healthy = false; return true; }
    expectedRequestId.clear();
    sent = false; attempted = false; inFlight = 0; retryMs = 10000; overflow = false;
  }
  return true;
}
String statusJson() {
  std::lock_guard<std::recursive_mutex> lock(stateMutex);
  JsonDocument doc;
  doc["storageHealthy"] = healthy; doc["queuedRecords"] = queue.size();
  doc["readyRecords"] = queue.ready();
  doc["processingRecords"] = queue.size() - queue.ready();
  doc["queueFull"] = overflow || queue.full(); doc["capacity"] = MAX_CONSUMPTION_RECORDS;
  doc["awaitingAcknowledgement"] = sent;
  doc["timestampBlockedRecords"] = queue.blocked();
  doc["journalBytes"] = queue.bytes();
  if (ENABLE_STARTUP_CONSUMPTION_TEST) {
    doc["startupTestBatch"] = STARTUP_CONSUMPTION_TEST_BATCH_ID;
    doc["startupTestState"] = startupSeeder.status();
  }
  doc["autoRinse"] = rinsing; doc["pollIntervalMs"] = pollMs;
  String json; serializeJson(doc, json); return json;
}
}
