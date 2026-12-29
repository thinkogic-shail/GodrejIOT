#include "lcd_flow.h"
#include "lcd_policy.h"
#include "storage.h"
#include "time_sync.h"
#include "mqtt_manager.h"
#include "config.h"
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
Preferences db;
JsonDocument records;
bool enabled = false, healthy = false, waiting = false, overflow = false;
bool suppressProcessing = false, rinsing = false, rinseLatched = false, hasRinsed = false;
bool sent = false, attempted = false, wasConnected = false;
uint32_t pollMs = 1000, lastPoll = 0, sentAt = 0, retryMs = 10000, lastRinse = 0;
String raw;
int pending = -1, inFlight = -1;
constexpr size_t CAPACITY = 32;

bool persist() {
  if (records.overflowed()) return false;
  String json;
  serializeJson(records, json);
  if (json.length() != measureJson(records)) return false;
  // NVS strings have a one-page size limit; blobs span pages atomically.
  return db.putBytes("records", json.c_str(), json.length()) == json.length();
}
void commit(const String& before) {
  if (!persist()) {
    deserializeJson(records, before);
    healthy = false; // Stop rather than silently lose or delete records.
  }
}
String snapshot() { String s; serializeJson(records, s); return s; }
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
  if (!processing && suppressProcessing) {
    if (db.putBool("suppress", false) != 1) { healthy = false; return; }
    suppressProcessing = false;
  }
  const auto action = LcdPolicy::transition(true, processing, pending >= 0, suppressProcessing);
  if (action == LcdPolicy::Action::Complete) {
    String before = snapshot();
    records[pending]["PushState"] = 1;
    commit(before);
    if (!healthy) return;
    pending = -1;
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
        if (records.size() >= CAPACITY) {
          overflow = true; suppressProcessing = true;
          if (db.putBool("suppress", true) != 1) healthy = false;
          return;
        }
        String before = snapshot();
        JsonObject event = records.as<JsonArray>().add<JsonObject>();
        MachineInfo info; Storage::loadMachineInfo(info);
        String unique; Storage::loadUniqueCode(unique);
        event["MachineId"] = info.MachineId; event["UniqueCode"] = unique;
        event["ButtonNo"] = String(button); event["PushState"] = 0;
        event["epoch"] = static_cast<int64_t>(TimeSync::now());
        event["uptime"] = millis(); event["recoverable"] = true;
        commit(before);
        if (healthy) pending = records.size() - 1;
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
  healthy = db.begin("machine_status", false);
  if (!healthy) return;
  const size_t length = db.isKey("records") ? db.getBytesLength("records") : 0;
  if ((db.isKey("records") && !length) || length > 24000) { healthy = false; return; }
  std::vector<char> saved(length + 1, 0);
  if (length && db.getBytes("records", saved.data(), length) != length) { healthy = false; return; }
  if (deserializeJson(records, length ? saved.data() : "[]") || !records.is<JsonArray>() || records.size() > CAPACITY) {
    healthy = false; return; // Preserve unreadable storage for inspection.
  }
  suppressProcessing = db.getBool("suppress", false);
  for (JsonObject event : records.as<JsonArray>()) {
    if (event["PushState"].as<int>() == 0) {
      if (db.putBool("suppress", true) != 1) { healthy = false; return; }
      event["PushState"] = 1; suppressProcessing = true;
    }
    // Unknown timestamps from a previous boot cannot be recovered honestly.
    event["recoverable"] = false;
  }
  healthy = persist();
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
  bool needsTime = false;
  for (JsonObject event : records.as<JsonArray>())
    needsTime |= !event["epoch"].as<int64_t>() && event["recoverable"].as<bool>();
  if (needsTime && TimeSync::now()) {
    bool changed = false; String before = snapshot();
    for (JsonObject event : records.as<JsonArray>()) {
      if (!event["epoch"].as<int64_t>() && event["recoverable"].as<bool>()) {
        event["epoch"] = static_cast<int64_t>(TimeSync::now()) - (now - event["uptime"].as<uint32_t>()) / 1000;
        changed = true;
      }
    }
    if (changed) commit(before);
    if (!healthy) return;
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
  if (!connected) { wasConnected = false; sent = false; attempted = false; inFlight = -1; retryMs = 10000; return; }
  if (!wasConnected) { sent = false; attempted = false; inFlight = -1; retryMs = 10000; wasConnected = true; }
  if (!TimeSync::now()) return;
  if (!sent) {
    inFlight = -1;
    for (size_t i = 0; i < records.size(); ++i) {
      if (records[i]["PushState"].as<int>() == 1 && records[i]["epoch"].as<int64_t>()) {
        inFlight = i; break;
      }
    }
  }
  if (inFlight < 0) return;
  JsonObject event = records[inFlight];
  if (attempted && millis() - sentAt < retryMs) return;
  if (!event["payload"].is<const char*>()) {
    MachineInfo info; if (!Storage::loadMachineInfo(info)) return;
    String unique; if (!Storage::loadUniqueCode(unique)) return;
    String identity = event["UniqueCode"].as<String>();
    if (!identity.isEmpty() && identity != unique) return; // Never reattribute queued events.
    JsonDocument payload;
    payload["MachineId"] = event["MachineId"].as<int>() > 0 ? event["MachineId"].as<int>() : info.MachineId;
    payload["UniqueCode"] = unique; payload["ErrorLevel"] = "0"; payload["ErrorNo"] = "1";
    payload["ErrorName"] = "Employee Beverage Info"; payload["RequestType"] = "Status";
    payload["StatusDateTime"] = TimeSync::format(event["epoch"].as<int64_t>(), "%Y-%m-%d %I:%M:%S %p");
    payload["ButtonNo"] = event["ButtonNo"].as<String>();
    for (const char* key : {"EmployeeCode", "EmployeeName", "CardNo", "FacilityCode", "IssueType"}) payload[key] = "";
    String body; serializeJson(payload, body);
    String before = snapshot(); event["payload"] = body; event["UniqueCode"] = unique; commit(before);
    if (!healthy) return;
  }
  String topic = "godrej/sendstatus/" + records[inFlight]["UniqueCode"].as<String>();
  String body = records[inFlight]["payload"].as<String>();
  lock.unlock(); // A slow socket must not hold up the UART worker.
  const bool published = MqttManager::publishJson(topic, body);
  lock.lock();
  if (attempted) retryMs = LcdPolicy::nextRetry(retryMs);
  attempted = true;
  sent = sent || published;
  sentAt = millis();
}
bool acknowledge(const String& json) {
  std::lock_guard<std::recursive_mutex> lock(stateMutex);
  if (!enabled) return false;
  JsonDocument doc; if (deserializeJson(doc, json)) return false;
  JsonVariantConst ack = doc.is<JsonArray>() ? doc[0].as<JsonVariantConst>() : doc.as<JsonVariantConst>();
  if (ack["RequestType"].as<String>() != "Status") return false;
  if (healthy && sent && inFlight >= 0 && ack["ErrorCode"].as<String>() == "00") {
    String before = snapshot(); records.as<JsonArray>().remove(inFlight); commit(before);
    if (healthy) {
      if (pending > inFlight) --pending;
      sent = false; attempted = false; inFlight = -1; retryMs = 10000; overflow = false;
    }
  }
  return true;
}
String statusJson() {
  std::lock_guard<std::recursive_mutex> lock(stateMutex);
  JsonDocument doc;
  doc["storageHealthy"] = healthy; doc["queuedRecords"] = records.size();
  doc["queueFull"] = overflow || records.size() >= CAPACITY; doc["capacity"] = CAPACITY;
  doc["awaitingAcknowledgement"] = sent;
  size_t blocked = 0;
  for (JsonObject event : records.as<JsonArray>()) if (!event["epoch"].as<int64_t>()) ++blocked;
  doc["timestampBlockedRecords"] = blocked;
  doc["autoRinse"] = rinsing; doc["pollIntervalMs"] = pollMs;
  String json; serializeJson(doc, json); return json;
}
}
