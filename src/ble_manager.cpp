#include "ble_manager.h"
#include "lcd_flow.h"
#include "config.h"
#include "storage.h"
#include "machine_info.h"
#include "vending_serial.h"
#include "counter_protocol.h"
#include "cellular_manager.h"
#include "time_sync.h"
#include "wifi_manager.h"
#include "telemetry_settings.h"
#include "configuration_manager.h"
#include <atomic>
#include <ArduinoJson.h>
#include "ble_text_framing.h"
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <new>

#include <NimBLEDevice.h>
#include "esp_system.h"
#include "esp_bt.h"

static std::atomic<bool> g_runtimeSim{false}, g_networkConnected{false}, g_mqttConnected{false};
static std::atomic<uint32_t> g_networkCheckedAt{0};
static std::atomic<int> g_lastInternetState{0}; // unknown, disconnected, unverified, available
static portMUX_TYPE g_networkSnapshotLock = portMUX_INITIALIZER_UNLOCKED;
static char g_ipAddress[16] = {};

static NimBLECharacteristic* g_tx = nullptr;
static NimBLECharacteristic* g_counterResult = nullptr;
static NimBLECharacteristic* g_counterRaw = nullptr;
static NimBLEServer* g_server = nullptr;
static std::atomic<bool> g_connected{false};
static std::atomic<bool> g_bleEnabled{false};
static std::atomic<bool> g_notificationsEnabled{false};
static std::atomic<bool> g_commandSeen{false};
static std::atomic<uint32_t> g_connectedAt{0};
static uint32_t g_lastRecoveryAt = 0;
static constexpr uint32_t BLE_SETUP_TIMEOUT_MS = 30000;
static constexpr uint32_t BLE_RECOVERY_INTERVAL_MS = 2000;
static constexpr bool bleTimeoutExpired(uint32_t now, uint32_t since, uint32_t timeout) {
  return static_cast<int32_t>(now - since) >= static_cast<int32_t>(timeout);
}
static_assert(!bleTimeoutExpired(29999, 0, BLE_SETUP_TIMEOUT_MS), "Setup before boundary");
static_assert(bleTimeoutExpired(30000, 0, BLE_SETUP_TIMEOUT_MS), "Setup boundary");
static_assert(!bleTimeoutExpired(100, 101, BLE_SETUP_TIMEOUT_MS), "Concurrent newer timestamp");
static_assert(bleTimeoutExpired(29999, UINT32_MAX, BLE_SETUP_TIMEOUT_MS), "Millis rollover");
static std::atomic<bool> g_maintenanceMode{false};
static constexpr uint16_t INVALID_CONN_HANDLE = 0xFFFF;
static std::atomic<uint16_t> g_connHandle{INVALID_CONN_HANDLE};
static std::atomic<uint32_t> g_sessionGeneration{0};
enum class ReplyKind : uint8_t { Text, Status, Settings, AutoRinse, DeviceProfile, PendingCount };
static String buildStatusJson();
static String buildSettingsJson();
static String buildControlJson(ReplyKind kind);
static void enqueueNotification(const String& msg, ReplyKind kind);

struct PendingNotification {
  String text;
  uint16_t handle;
  uint32_t generation;
  ReplyKind kind;
};
static QueueHandle_t g_notificationQueue = nullptr;
static std::atomic<bool> g_reconnectRestartPending{false};
static std::atomic<uint32_t> g_reconnectRequestedAt{0};

static void notificationTask(void*) {
  for (;;) {
    PendingNotification* message = nullptr;
    if (xQueueReceive(g_notificationQueue, &message, portMAX_DELAY) != pdTRUE) continue;
    NimBLECharacteristic* const tx = g_tx;
    const auto currentSession = [message, tx]() {
      return g_bleEnabled.load() && g_connected.load() &&
          g_notificationsEnabled.load() && tx && g_server &&
          g_connHandle.load() == message->handle &&
          g_sessionGeneration.load() == message->generation;
    };
    if (!currentSession()) { delete message; continue; }
    if (message->kind != ReplyKind::Text) {
      const uint32_t startedAt = millis();
      Serial.println("BLE GET: worker building response");
      message->text = message->kind == ReplyKind::Status ? buildStatusJson() :
          message->kind == ReplyKind::Settings ? buildSettingsJson() : buildControlJson(message->kind);
      Serial.printf("BLE GET: serialized bytes=%u buildMs=%lu stackFree=%u\n",
          static_cast<unsigned>(message->text.length()),
          static_cast<unsigned long>(millis() - startedAt),
          static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    }
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(message->text.c_str());
    size_t offset = 0;
    while (offset < message->text.length() && currentSession()) {
      const size_t capacity = BleTextFraming::payloadSize(g_server->getPeerMTU(message->handle));
      const size_t length = BleTextFraming::chunkSize(message->text.c_str(), message->text.length(), offset, capacity);
      if (!length) break;
      bool sent = false;
      // Serialized frames and bounded retries prevent interleaving and queue floods.
      for (int retry = 0; retry < 3 && currentSession(); ++retry) {
        if (tx->notify(bytes + offset, length, message->handle)) { sent = true; break; }
        vTaskDelay(pdMS_TO_TICKS(20));
      }
      if (message->kind == ReplyKind::Status && offset == 0) {
        Serial.printf("BLE GET: first notification bytes=%u sent=%s\n",
            static_cast<unsigned>(length), sent ? "true" : "false");
      }
      if (!sent) {
        // A failed fragment leaves an incomplete JSON frame. End the link so
        // Android clears its assembler instead of combining later responses.
        if (currentSession()) g_server->disconnect(message->handle);
        break;
      }
      offset += length;
      vTaskDelay(pdMS_TO_TICKS(20));
    }
    delete message;
  }
}

static String loadNetworkModeOrDefault() {
  String mode;
  if (!Storage::loadNetworkMode(mode) || mode.length() == 0) {
    mode = DEFAULT_NETWORK_MODE;
  }
  return mode;
}

static String loadUniqueCodeOrDefault() {
  String uniqueCode;
  if (!Storage::loadUniqueCode(uniqueCode)) {
    uniqueCode = "";
  }
  return uniqueCode;
}

static void loadWiFiOrDefault(String& ssid, String& pass) {
  if (!Storage::loadWiFi(ssid, pass)) {
    ssid = WIFI_SSID;
    pass = WIFI_PASS;
  }
}

static void loadMqttOrDefault(String& host, uint16_t& port, String& user, String& pass) {
  if (!Storage::loadMqttSettings(host, port, user, pass)) {
    host = MQTT_HOST;
    port = MQTT_PORT;
    user = MQTT_USER;
    pass = MQTT_PASS;
  }
}

static String buildControlJson(ReplyKind kind) {
  JsonDocument reply;
  const bool lcdActive = LcdFlow::active();
  if (kind == ReplyKind::DeviceProfile) {
    reply["deviceProfile"] = Storage::deviceProfile();
  } else if (kind == ReplyKind::AutoRinse) {
    reply["lcdAutoRinse"] = Storage::lcdAutoRinse();
  } else {
    // Keep the count contract identical for READ_ALL and its dedicated getter.
    reply["readyToPushCount"] = nullptr;
    if (lcdActive) {
      JsonDocument snapshot;
      const bool valid = !deserializeJson(snapshot, LcdFlow::statusJson());
      if (valid && snapshot["storageHealthy"].as<bool>())
        reply["readyToPushCount"] = snapshot["readyRecords"].as<size_t>();
    }
  }
  String json;
  serializeJson(reply, json);
  return json;
}

static String buildStatusJson() {
  MachineInfo info;
  const bool hasInfo = Storage::loadMachineInfo(info);
  Serial.println("BLE GET: machine info loaded; reading configuration");
  const auto configuration = ConfigurationManager::get();
  const bool maintenance = g_maintenanceMode.load();
  const bool simMode = g_runtimeSim.load();
  const bool networkConnected = g_networkConnected.load() && !maintenance;
  const bool mqttConnected = g_mqttConnected.load() && networkConnected;
  JsonDocument doc;
  JsonObject network = doc["network"].to<JsonObject>();
  network["activeMode"] = simMode ? "SIM" : "WIFI";
  network["state"] = maintenance ? "paused_for_maintenance" : networkConnected ? "connected" : "connecting";
  if (maintenance) network["connected"] = nullptr;
  else network["connected"] = networkConnected;
  // A broker connection verifies reachability; failure alone is inconclusive.
  network["internetStatus"] = maintenance ? "not_checked_during_maintenance" : mqttConnected ? "available" : networkConnected ? "not_verified" : "network_disconnected";
  if (maintenance) {
    network["mqttConnected"] = nullptr;
    const int lastState = g_lastInternetState.load();
    network["lastKnownInternetStatus"] = lastState == 3 ? "available" : lastState == 2 ? "not_verified" : lastState == 1 ? "network_disconnected" : "not_checked";
    if (lastState) network["lastCheckedAtUptimeMs"] = g_networkCheckedAt.load();
    else network["lastCheckedAtUptimeMs"] = nullptr;
  } else {
    network["mqttConnected"] = mqttConnected;
  }
  Serial.println("BLE GET: configuration loaded; reading network snapshot");
  if (!simMode) {
    char ipAddress[sizeof(g_ipAddress)];
    portENTER_CRITICAL(&g_networkSnapshotLock);
    memcpy(ipAddress, g_ipAddress, sizeof(ipAddress));
    portEXIT_CRITICAL(&g_networkSnapshotLock);
    if (networkConnected) network["ipAddress"] = ipAddress;
  } else {
    JsonObject cellular = network["cellular"].to<JsonObject>();
    cellular["state"] = CellularManager::status();
    const int sim = CellularManager::simStatus();
    const int registration = CellularManager::registrationStatus();
    cellular["simState"] = sim == 1 ? "ready" : sim == 2 ? "pin_locked" : sim == 3 ? "anti_theft_locked" : sim == 0 ? "missing_or_error" : "not_checked";
    cellular["registrationState"] = registration == 1 ? "registered_home" : registration == 5 ? "registered_roaming" : registration == 2 ? "searching" : registration == 3 ? "denied" : registration == 0 ? "not_registered" : "unknown";
    cellular["signalQuality"] = CellularManager::signal();
  }
  Serial.println("BLE GET: network ready; reading clock");
  JsonObject clock = doc["time"].to<JsonObject>();
  const time_t epoch = TimeSync::now();
  clock["synced"] = epoch != 0;
  clock["timezone"] = TimeSync::timezone();
  if (epoch) {
    clock["dateTime"] = TimeSync::format(epoch, "%Y-%m-%dT%H:%M:%S") + TimeSync::timezone();
  } else {
    clock["dateTime"] = nullptr;
  }
  JsonObject device = doc["device"].to<JsonObject>();
  device["maintenanceMode"] = maintenance;
  device["provisioned"] = Storage::isProvisioned();
  JsonObject telemetry = doc["telemetry"].to<JsonObject>();
  telemetry["publishingState"] = maintenance ? "paused_for_maintenance" : mqttConnected ? "active" : "waiting_for_mqtt";
  if (LcdFlow::active()) {
    device["deviceProfile"] = "godrej_lcd";
    JsonDocument lcd; deserializeJson(lcd, LcdFlow::statusJson());
    telemetry["lcd"] = lcd.as<JsonObject>();
    telemetry["counters"]["enabled"] = false;
    telemetry["heartbeat"]["enabled"] = true;
    telemetry["heartbeat"]["intervalMs"] = configuration.MQTTPushInterval;
    telemetry["heartbeat"]["pausedForConsumption"] = !LcdFlow::heartbeatAllowed();
    telemetry["diagnostics"]["enabled"] = false;
  } else {
    telemetry["diagnostics"]["enabled"] = TelemetrySettings::diagnosticsEnabled.load();
    telemetry["diagnostics"]["intervalMs"] = TelemetrySettings::diagnosticIntervalMs.load();
    telemetry["counters"]["intervalMs"] = configuration.MQTTPushCounterInterval;
    telemetry["heartbeat"]["intervalMs"] = configuration.MQTTPushInterval;
  }
  if (hasInfo) {
    JsonObject machine = doc["machine"].to<JsonObject>();
    machine["MachineId"] = info.MachineId;
    machine["MachineName"] = info.MachineName;
    machine["CompanyName"] = info.CompanyName;
    machine["LocationName"] = info.LocationName;
  }
  String json;
  serializeJson(doc, json);
  return json;
}

static String buildSettingsJson() {
  String uniqueCode = loadUniqueCodeOrDefault();
  String mode = loadNetworkModeOrDefault();
  String wifiSsid;
  String wifiPass;
  String mqttHost;
  String mqttUser;
  String mqttPass;
  uint16_t mqttPort = 0;

  loadWiFiOrDefault(wifiSsid, wifiPass);
  loadMqttOrDefault(mqttHost, mqttPort, mqttUser, mqttPass);

  String json = "{";
  json += "\"uniqueCode\":\"" + uniqueCode + "\"";
  json += ",\"maintenanceMode\":";
  json += (g_maintenanceMode ? "true" : "false");
  json += ",\"mode\":\"" + mode + "\"";
  json += ",\"wifiSsid\":\"" + wifiSsid + "\"";
  json += ",\"wifiPassword\":\"" + wifiPass + "\"";
  json += ",\"mqttHost\":\"" + mqttHost + "\"";
  json += ",\"mqttPort\":\"" + String(mqttPort) + "\"";
  json += ",\"mqttUsername\":\"" + mqttUser + "\"";
  json += ",\"mqttPassword\":\"" + mqttPass + "\"";
  String apn = SIM_APN, user = SIM_APN_USER, password = SIM_APN_PASS, pin = SIM_PIN;
  Storage::loadSimSettings(apn, user, password, pin);
  json += ",\"simApn\":\"" + apn + "\"";
  json += ",\"simCredentialsConfigured\":" + String(user.length() ? "true" : "false");
  json += ",\"simPinConfigured\":" + String(pin.length() ? "true" : "false");
  json += ",\"diagnosticsEnabled\":" + String(TelemetrySettings::diagnosticsEnabled.load() ? "true" : "false");
  json += ",\"deviceProfile\":\"" + Storage::deviceProfile() + "\"";
  json += ",\"lcdAutoRinse\":" + String(Storage::lcdAutoRinse() ? "true" : "false");
  JsonDocument count;
  deserializeJson(count, buildControlJson(ReplyKind::PendingCount));
  json += ",\"readyToPushCount\":";
  json += count["readyToPushCount"].isNull() ? "null" : String(count["readyToPushCount"].as<size_t>());
  json += ",\"lcdPollIntervalMs\":" + String(Storage::lcdPollInterval());
  const time_t epoch = TimeSync::now();
  json += ",\"timezone\":\"" + TimeSync::timezone() + "\"";
  json += ",\"utcOffsetMinutes\":" + String(TimeSync::offsetMinutes());
  json += ",\"timeSynced\":" + String(epoch ? "true" : "false");
  if (epoch) {
    json += ",\"epoch\":" + String(static_cast<unsigned long>(epoch));
    json += ",\"dateTime\":\"" + TimeSync::format(epoch, "%Y-%m-%dT%H:%M:%S") + TimeSync::timezone() + "\"";
  } else {
    json += ",\"epoch\":null,\"dateTime\":null";
  }
  json += "}";
  return json;
}

static void startAdvertisingWithLog(const char* reason) {
  Serial.print("BLE advertising start: ");
  Serial.println(reason);
  NimBLEDevice::startAdvertising();
}

static bool ensureMaintenanceMode(const char* commandName) {
  if (g_maintenanceMode) {
    return true;
  }

  String msg = String("{\"ok\":false,\"msg\":\"") + commandName +
               " requires MAINTENANCE_ON\"}";
  Serial.print("BLE TX: ");
  Serial.println(msg);
  BLEManager::notifyText(msg);
  return false;
}

static bool parseModeValue(const String& inputMode, String& outMode) {
  outMode = inputMode;
  outMode.trim();
  outMode.toUpperCase();
  return outMode == "WIFI" || outMode == "SIM";
}

static bool saveUniqueCodeValue(const String& uniqueCode) {
  if (uniqueCode.length() == 0) {
    BLEManager::notifyText("{\"ok\":false,\"msg\":\"UniqueCode empty\"}");
    return false;
  }

  if (!Storage::saveUniqueCode(uniqueCode)) {
    BLEManager::notifyText("{\"ok\":false,\"msg\":\"UniqueCode save failed\"}");
    return false;
  }

  return true;
}

static bool saveModeValue(const String& mode) {
  if (!Storage::saveNetworkMode(mode)) {
    BLEManager::notifyText("{\"ok\":false,\"msg\":\"Mode save failed\"}");
    return false;
  }

  return true;
}

static bool saveWiFiValue(const String& ssid, const String& pass) {
  if (ssid.length() == 0 || ssid.length() > 32 || pass.length() > 64) {
    BLEManager::notifyText("{\"ok\":false,\"msg\":\"SSID/password length invalid\"}");
    return false;
  }

  if (!Storage::saveWiFi(ssid, pass)) {
    BLEManager::notifyText("{\"ok\":false,\"msg\":\"WiFi save failed\"}");
    return false;
  }

  return true;
}

static bool saveMqttValue(const String& host, uint16_t port, const String& user, const String& pass) {
  if (host.length() == 0 || port == 0) {
    BLEManager::notifyText("{\"ok\":false,\"msg\":\"MQTT host/port invalid\"}");
    return false;
  }

  if (!Storage::saveMqttSettings(host, port, user, pass)) {
    BLEManager::notifyText("{\"ok\":false,\"msg\":\"MQTT save failed\"}");
    return false;
  }

  return true;
}

static void releaseBleStack() {
  // Keep pre-restart teardown lightweight. Full NimBLE deinit from a BLE
  // callback can block before ESP.restart() gets a chance to run.
  Serial.println("BLE advertising stop: release before restart");
  g_bleEnabled = false;
  NimBLEDevice::stopAdvertising();

  // Objects remain alive until ESP.restart(); the notification worker observes
  // g_bleEnabled=false and stops without racing a characteristic teardown.
  g_connected = false;
  g_connHandle = INVALID_CONN_HANDLE;
}

static void handleSetUniqueCode(const String& cmd) {
  if (!ensureMaintenanceMode("SET_UNIQUE_CODE")) {
    return;
  }

  int colon = cmd.indexOf(':');
  if (colon < 0) {
    Serial.println("BLE TX: {\"ok\":false,\"msg\":\"Invalid SET_UNIQUE_CODE format\"}");
    BLEManager::notifyText("{\"ok\":false,\"msg\":\"Invalid SET_UNIQUE_CODE format\"}");
    return;
  }

  String uniqueCode = cmd.substring(colon + 1);
  uniqueCode.trim();
  Serial.print("BLE SET_UNIQUE_CODE: ");
  Serial.println(uniqueCode);

  if (!saveUniqueCodeValue(uniqueCode)) {
    return;
  }

  BLEManager::notifyText("{\"ok\":true,\"msg\":\"UniqueCode saved. Reboot required\"}");
}

static void handleSetMode(const String& cmd) {
  if (!ensureMaintenanceMode("SET_MODE")) {
    return;
  }

  int colon = cmd.indexOf(':');
  if (colon < 0) {
    BLEManager::notifyText("{\"ok\":false,\"msg\":\"Invalid SET_MODE format\"}");
    return;
  }

  String mode;
  if (!parseModeValue(cmd.substring(colon + 1), mode)) {
    BLEManager::notifyText("{\"ok\":false,\"msg\":\"Mode must be WIFI or SIM\"}");
    return;
  }

  if (!saveModeValue(mode)) {
    return;
  }

  BLEManager::notifyText("{\"ok\":true,\"msg\":\"Mode saved. Reboot required\"}");
}

static void handleSetWiFi(const String& cmd) {
  if (!ensureMaintenanceMode("SET_WIFI")) {
    return;
  }

  int colon = cmd.indexOf(':');
  int pipe = cmd.indexOf('|');

  if (colon < 0 || pipe < 0 || pipe <= colon) {
    BLEManager::notifyText("{\"ok\":false,\"msg\":\"Invalid SET_WIFI format\"}");
    return;
  }

  String ssid = cmd.substring(colon + 1, pipe);
  String pass = cmd.substring(pipe + 1);

  Serial.print("BLE SET_WIFI SSID: ");
  Serial.println(ssid);

  if (!saveWiFiValue(ssid, pass)) {
    return;
  }

  BLEManager::notifyText("{\"ok\":true,\"msg\":\"WiFi saved. Reboot required\"}");
}

static void handleSetMqtt(const String& cmd) {
  if (!ensureMaintenanceMode("SET_MQTT")) {
    return;
  }

  int colon = cmd.indexOf(':');
  if (colon < 0) {
    BLEManager::notifyText("{\"ok\":false,\"msg\":\"Invalid SET_MQTT format\"}");
    return;
  }

  String payload = cmd.substring(colon + 1);
  int p1 = payload.indexOf('|');
  int p2 = (p1 >= 0) ? payload.indexOf('|', p1 + 1) : -1;
  int p3 = (p2 >= 0) ? payload.indexOf('|', p2 + 1) : -1;
  if (p1 < 0 || p2 < 0 || p3 < 0) {
    BLEManager::notifyText("{\"ok\":false,\"msg\":\"Invalid SET_MQTT format\"}");
    return;
  }

  String host = payload.substring(0, p1);
  String portText = payload.substring(p1 + 1, p2);
  String user = payload.substring(p2 + 1, p3);
  String pass = payload.substring(p3 + 1);
  host.trim();
  portText.trim();
  user.trim();
  pass.trim();

  uint16_t port = (uint16_t)portText.toInt();
  if (!saveMqttValue(host, port, user, pass)) {
    return;
  }

  BLEManager::notifyText("{\"ok\":true,\"msg\":\"MQTT saved. Reboot required\"}");
}

static void handleUpdateAll(const String& cmd) {
  if (!ensureMaintenanceMode("UPDATE_ALL")) {
    return;
  }

  int colon = cmd.indexOf(':');
  if (colon < 0) {
    BLEManager::notifyText("{\"ok\":false,\"msg\":\"Invalid UPDATE_ALL format\"}");
    return;
  }

  String payload = cmd.substring(colon + 1);
  int p1 = payload.indexOf('|');
  int p2 = (p1 >= 0) ? payload.indexOf('|', p1 + 1) : -1;
  int p3 = (p2 >= 0) ? payload.indexOf('|', p2 + 1) : -1;
  int p4 = (p3 >= 0) ? payload.indexOf('|', p3 + 1) : -1;
  int p5 = (p4 >= 0) ? payload.indexOf('|', p4 + 1) : -1;
  int p6 = (p5 >= 0) ? payload.indexOf('|', p5 + 1) : -1;
  int p7 = (p6 >= 0) ? payload.indexOf('|', p6 + 1) : -1;

  if (p1 < 0 || p2 < 0 || p3 < 0 || p4 < 0 || p5 < 0 || p6 < 0 || p7 < 0) {
    BLEManager::notifyText("{\"ok\":false,\"msg\":\"Invalid UPDATE_ALL format\"}");
    return;
  }

  String uniqueCode = payload.substring(0, p1);
  String modeText = payload.substring(p1 + 1, p2);
  String wifiSsid = payload.substring(p2 + 1, p3);
  String wifiPass = payload.substring(p3 + 1, p4);
  String mqttHost = payload.substring(p4 + 1, p5);
  String mqttPortText = payload.substring(p5 + 1, p6);
  String mqttUser = payload.substring(p6 + 1, p7);
  String mqttPass = payload.substring(p7 + 1);

  uniqueCode.trim();
  modeText.trim();
  mqttHost.trim();
  mqttPortText.trim();
  mqttUser.trim();
  mqttPass.trim();

  String mode;
  if (!parseModeValue(modeText, mode)) {
    BLEManager::notifyText("{\"ok\":false,\"msg\":\"Mode must be WIFI or SIM\"}");
    return;
  }

  uint16_t mqttPort = (uint16_t)mqttPortText.toInt();

  if (!saveUniqueCodeValue(uniqueCode)) return;
  if (!saveModeValue(mode)) return;
  if (!saveWiFiValue(wifiSsid, wifiPass)) return;
  if (!saveMqttValue(mqttHost, mqttPort, mqttUser, mqttPass)) return;

  BLEManager::notifyText("{\"ok\":true,\"msg\":\"All settings saved. Reboot required\"}");
}

static void handleSetSim(const String& cmd) {
  if (!ensureMaintenanceMode("SET_SIM")) return;
  String fields[4];
  int start = 8; // SET_SIM:
  for (int i = 0; i < 4; ++i) {
    int delimiter = cmd.indexOf('|', start);
    if ((i < 3 && delimiter < 0) || (i == 3 && delimiter >= 0)) {
      BLEManager::notifyText("{\"ok\":false,\"msg\":\"Use SET_SIM:apn|user|password|pin\"}");
      return;
    }
    fields[i] = i < 3 ? cmd.substring(start, delimiter) : cmd.substring(start);
    if (fields[i].length() > (i == 0 ? 100 : 64)) {
      BLEManager::notifyText("{\"ok\":false,\"msg\":\"SIM field too long\"}");
      return;
    }
    for (size_t n = 0; n < fields[i].length(); ++n) {
      char c = fields[i][n];
      if (c < 32 || c > 126 || c == '"' || c == '\\') {
        BLEManager::notifyText("{\"ok\":false,\"msg\":\"SIM field contains invalid characters\"}");
        return;
      }
    }
    start = delimiter + 1;
  }
  if (fields[3].length()) {
    if (fields[3].length() < 4 || fields[3].length() > 8) {
      BLEManager::notifyText("{\"ok\":false,\"msg\":\"SIM PIN must be 4-8 digits\"}");
      return;
    }
    for (char c : fields[3]) {
      if (c < '0' || c > '9') {
        BLEManager::notifyText("{\"ok\":false,\"msg\":\"SIM PIN must contain digits\"}");
        return;
      }
    }
  }
  bool ok = Storage::saveSimSettings(fields[0], fields[1], fields[2], fields[3]);
  BLEManager::notifyText(ok ? "{\"ok\":true,\"msg\":\"SIM settings saved. Reboot required\"}"
                           : "{\"ok\":false,\"msg\":\"SIM settings save failed\"}");
}

static void handleDisconnect() {
  BLEManager::notifyText("{\"status\":\"disconnecting\"}");

  if (!g_server || g_connHandle == INVALID_CONN_HANDLE) {
    startAdvertisingWithLog("disconnect requested without active connection");
    return;
  }

  delay(100);
  if (!g_server->disconnect(g_connHandle)) {
    Serial.println("BLE disconnect request failed");
    startAdvertisingWithLog("disconnect failed, resuming advertising");
  }
}

class ServerCB : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer* server, NimBLEConnInfo& connInfo) override {
    // One technician owns the command/response session at a time.
    if (g_connected.load()) {
      server->disconnect(connInfo.getConnHandle());
      return;
    }
    g_connectedAt = millis();
    ++g_sessionGeneration;
    g_notificationsEnabled = false;
    g_commandSeen = false;
    g_connected = true;
    g_server = server;
    g_connHandle = connInfo.getConnHandle();
    Serial.print("BLE connected handle=");
    Serial.println(g_connHandle);
  }

  void onDisconnect(NimBLEServer* server, NimBLEConnInfo& connInfo, int reason) override {
    (void)reason;
    if (g_connHandle.load() != connInfo.getConnHandle()) return;
    ++g_sessionGeneration;
    g_notificationsEnabled = false;
    g_commandSeen = false;
    g_connected = false;
    g_connHandle = INVALID_CONN_HANDLE;
    g_maintenanceMode = false;
    Serial.println("BLE disconnected; maintenance ended");
    Serial.println("BLE advertising start: client disconnected");
    if (g_bleEnabled.load()) server->startAdvertising();
  }
};

class TxCB : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic*, NimBLEConnInfo& info, uint16_t value) override {
    if (info.getConnHandle() != g_connHandle.load()) return;
    g_notificationsEnabled = (value & 1) != 0;
  }
};

class RxCB : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* c, NimBLEConnInfo& connInfo) override {
    if (connInfo.getConnHandle() != g_connHandle.load()) return;
    std::string value = c->getValue();
    String cmd = String(value.c_str());
    // Preserve credential spaces; strip only transport newlines.
    while (cmd.endsWith("\r") || cmd.endsWith("\n")) cmd.remove(cmd.length() - 1);
    // Do not mutate settings or enter maintenance before acknowledgements can
    // be received. Android must finish enabling TX notifications first.
    if (cmd.isEmpty() || !g_notificationsEnabled.load()) return;
    if (g_reconnectRestartPending.load()) return;
    g_commandSeen = true;

    if (cmd.equalsIgnoreCase("DIAGNOSTICS_ON") || cmd.equalsIgnoreCase("DIAGNOSTICS_OFF")) {
      const bool enabled = cmd.equalsIgnoreCase("DIAGNOSTICS_ON");
      TelemetrySettings::diagnosticsEnabled.store(enabled);
      JsonDocument reply;
      reply["ok"] = true;
      reply["msg"] = enabled ? "Diagnostics enabled" : "Diagnostics disabled";
      reply["intervalMs"] = TelemetrySettings::diagnosticIntervalMs.load();
      String payload;
      serializeJson(reply, payload);
      BLEManager::notifyText(payload);
      return;
    }

    if (cmd.equalsIgnoreCase("GET_LCD_AUTO_RINSE") || cmd.equalsIgnoreCase("GET_DEVICE_PROFILE") ||
        cmd.equalsIgnoreCase("GET_PENDING_IOT_COUNT")) {
      const ReplyKind kind = cmd.equalsIgnoreCase("GET_LCD_AUTO_RINSE") ? ReplyKind::AutoRinse :
          cmd.equalsIgnoreCase("GET_DEVICE_PROFILE") ? ReplyKind::DeviceProfile : ReplyKind::PendingCount;
      // Storage/queue snapshots are built on the notification worker, never the
      // NimBLE callback; compaction must not block the Bluetooth host thread.
      enqueueNotification("", kind);
      return;
    }

    if (cmd.startsWith("SET_DEVICE_PROFILE:") || cmd.startsWith("SET_LCD_AUTO_RINSE:") ||
        cmd.startsWith("SET_LCD_POLL_INTERVAL:")) {
      if (!ensureMaintenanceMode("LCD configuration")) return;
      const int separator = cmd.indexOf(':');
      const String value = cmd.substring(separator + 1);
      bool ok = false;
      if (cmd.startsWith("SET_DEVICE_PROFILE:")) ok = Storage::saveDeviceProfile(value);
      else if (cmd.startsWith("SET_LCD_AUTO_RINSE:")) {
        if (value == "0" || value == "1") ok = Storage::saveLcdAutoRinse(value == "1");
      } else {
        bool digits = !value.isEmpty() && value.length() <= 7;
        for (size_t i = 0; i < value.length(); ++i) digits &= isDigit(value[i]);
        if (digits) ok = Storage::saveLcdPollInterval(value.toInt());
      }
      BLEManager::notifyText(ok
          ? "{\"ok\":true,\"msg\":\"Saved; reboot to apply\"}"
          : "{\"ok\":false,\"msg\":\"Invalid value or storage failure\"}");
      return;
    }
    if (cmd.equalsIgnoreCase("READ_COUNTER_ONCE")) {
      if (LcdFlow::active()) {
        BLEManager::notifyText("{\"ok\":false,\"msg\":\"Counter reads disabled in LCD profile\"}");
        return;
      }
      bool queued = VendingSerial::requestCounterRead();
      BLEManager::notifyText(queued
          ? "{\"ok\":true,\"msg\":\"Counter read queued\"}"
          : "{\"ok\":false,\"msg\":\"Counter read busy\"}");
      return;
    }

    Serial.print("BLE RX: ");
    Serial.println(cmd.substring(0, cmd.indexOf(':') >= 0 ? cmd.indexOf(':') : cmd.length()));

    if (cmd.equalsIgnoreCase("GET_TIME") || cmd.equalsIgnoreCase("GET_TIMEZONE")) {
      JsonDocument reply;
      reply["ok"] = true;
      reply["timezone"] = TimeSync::timezone();
      reply["utcOffsetMinutes"] = TimeSync::offsetMinutes();
      if (cmd.equalsIgnoreCase("GET_TIME")) {
        const time_t epoch = TimeSync::now();
        reply["timeSynced"] = epoch != 0;
        if (epoch) {
          reply["epoch"] = static_cast<int64_t>(epoch);
          reply["dateTime"] = TimeSync::format(epoch, "%Y-%m-%dT%H:%M:%S") + TimeSync::timezone();
        } else {
          reply["epoch"] = nullptr;
          reply["dateTime"] = nullptr;
        }
      }
      String payload;
      serializeJson(reply, payload);
      BLEManager::notifyText(payload);
      return;
    }
    if (cmd.startsWith("SET_TIMEZONE:")) {
      if (!ensureMaintenanceMode("SET_TIMEZONE")) return;
      const bool ok = TimeSync::setTimezone(cmd.substring(13));
      BLEManager::notifyText(ok
          ? "{\"ok\":true,\"msg\":\"Timezone saved and applied\"}"
          : "{\"ok\":false,\"msg\":\"Use signed HH:MM offset (-12:00 to +14:00); save must succeed\"}");
      return;
    }

    if (cmd.equalsIgnoreCase("GET")) {
      Serial.println("BLE GET: received; queueing response build");
      enqueueNotification("", ReplyKind::Status);
      return;
    }

    if (cmd.equalsIgnoreCase("READ_ALL")) {
      enqueueNotification("", ReplyKind::Settings);
      return;
    }

    if (cmd.equalsIgnoreCase("MAINTENANCE_ON")) {
      g_maintenanceMode = true;
      VendingSerial::setPollingEnabled(false);
      if (LcdFlow::active()) LcdFlow::loop(true);
      Serial.println("BLE maintenance mode: ON");
      BLEManager::notifyText("{\"ok\":true,\"msg\":\"Maintenance mode enabled\"}");
      return;
    }

    if (cmd.equalsIgnoreCase("DISCONNECT")) {
      handleDisconnect();
      return;
    }

    if (cmd.startsWith("SET_UNIQUE_CODE:")) {
      handleSetUniqueCode(cmd);
      return;
    }

    if (cmd.startsWith("UPDATE_ALL:")) {
      handleUpdateAll(cmd);
      return;
    }

    if (cmd.equalsIgnoreCase("RECONNECT_IOT")) {
      if (!ensureMaintenanceMode("RECONNECT_IOT")) return;
      if (loadUniqueCodeOrDefault().isEmpty()) {
        BLEManager::notifyText("{\"ok\":false,\"msg\":\"UniqueCode required for IoT reconnect\"}");
        return;
      }
      if (!Storage::clearMachineInfo()) {
        BLEManager::notifyText("{\"ok\":false,\"msg\":\"Machine information clear failed\"}");
        return;
      }
      MachineInfoStore::clear();
      BLEManager::notifyText("{\"ok\":true,\"msg\":\"IoT reconnect scheduled. Rebooting\"}");
      // Return from the GATT write callback before restarting. Allow the queued
      // acknowledgement to be transmitted while maintenance keeps MQTT paused.
      g_reconnectRequestedAt = millis();
      g_reconnectRestartPending = true;
      return;
    }

    if (cmd.equalsIgnoreCase("REBOOT")) {
      BLEManager::notifyText("{\"ok\":true,\"msg\":\"Rebooting\"}");
      delay(200);
      BLEManager::release();
      ESP.restart();
      return;
    }

    if (cmd.equalsIgnoreCase("RESET")) {
      if (!ensureMaintenanceMode("RESET")) return;
      BLEManager::notifyText("{\"ok\":true,\"msg\":\"Factory reset\"}");
      delay(200);
      BLEManager::release();
      Storage::factoryReset(true);
      return;
    }

    if (cmd.startsWith("SET_MODE:")) {
      handleSetMode(cmd);
      return;
    }

    if (cmd.startsWith("SET_SIM:")) {
      handleSetSim(cmd);
      return;
    }

    if (cmd.startsWith("SET_WIFI:")) {
      handleSetWiFi(cmd);
      return;
    }

    if (cmd.startsWith("SET_MQTT:")) {
      handleSetMqtt(cmd);
      return;
    }

    BLEManager::notifyText("{\"ok\":false,\"msg\":\"Unknown cmd\"}");
  }
};

namespace BLEManager {

void updateNetworkStatus(bool simMode, bool networkConnected, bool mqttConnected) {
  // This runs on the main task; GET never calls into Wi-Fi/esp-netif.
  const String ip = !simMode && networkConnected ? WiFiManager::ipString() : String();
  portENTER_CRITICAL(&g_networkSnapshotLock);
  strncpy(g_ipAddress, ip.c_str(), sizeof(g_ipAddress) - 1);
  g_ipAddress[sizeof(g_ipAddress) - 1] = '\0';
  portEXIT_CRITICAL(&g_networkSnapshotLock);
  g_runtimeSim = simMode;
  g_networkConnected = networkConnected;
  g_mqttConnected = mqttConnected;
  // Keep the last live observation when maintenance deliberately tears down
  // networking. A paused sample is not evidence of an internet outage.
  if (!g_maintenanceMode.load()) {
    g_lastInternetState = mqttConnected && networkConnected ? 3 : networkConnected ? 2 : 1;
    g_networkCheckedAt = millis();
  }
}

void begin(const String& deviceName) {
  Serial.println("BLE init: releasing classic BT memory");
  esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);

  delay(100);
  Serial.println("BLE init: NimBLEDevice::init");
  NimBLEDevice::init(deviceName.c_str());
  NimBLEDevice::setPower(ESP_PWR_LVL_N12);

  Serial.println("BLE init: creating server");
  NimBLEServer* server = NimBLEDevice::createServer();
  g_server = server;
  server->setCallbacks(new ServerCB());

  NimBLEService* svc = server->createService("6E400001-B5A3-F393-E0A9-E50E24DCCA9E");

  NimBLECharacteristic* rx = svc->createCharacteristic(
    "6E400002-B5A3-F393-E0A9-E50E24DCCA9E",
    NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR
  );
  rx->setCallbacks(new RxCB());

  g_tx = svc->createCharacteristic(
    "6E400003-B5A3-F393-E0A9-E50E24DCCA9E",
    NIMBLE_PROPERTY::NOTIFY
  );

  g_tx->setCallbacks(new TxCB());
  g_notificationQueue = xQueueCreate(8, sizeof(PendingNotification*));
  if (!g_notificationQueue ||
      xTaskCreate(notificationTask, "ble_notify", 8192, nullptr, 1, nullptr) != pdPASS) {
    if (g_notificationQueue) vQueueDelete(g_notificationQueue);
    g_notificationQueue = nullptr;
    return;
  }

  // READ supports a long GATT read, avoiding notification MTU truncation.
  g_counterResult = svc->createCharacteristic(
    "6E400004-B5A3-F393-E0A9-E50E24DCCA9E", NIMBLE_PROPERTY::READ
  );
  g_counterResult->setValue("{\"status\":\"idle\",\"bytes\":0}");
  g_counterRaw = svc->createCharacteristic(
    "6E400005-B5A3-F393-E0A9-E50E24DCCA9E", NIMBLE_PROPERTY::READ
  );
  g_counterRaw->setValue("");
  svc->start();

  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  NimBLEAdvertisementData advData;
  advData.setName(deviceName.c_str());
  advData.addServiceUUID(svc->getUUID());

  NimBLEAdvertisementData scanResp;
  scanResp.setName(deviceName.c_str());

  adv->setAdvertisementData(advData);
  adv->setScanResponseData(scanResp);

  Serial.println("BLE init: starting advertising");
  g_bleEnabled = true;
  adv->start();
  Serial.println("BLE advertising started (adv + scan response)");
}

void loop() {
  if (g_reconnectRestartPending.load() &&
      bleTimeoutExpired(millis(), g_reconnectRequestedAt.load(), 500)) {
    release();
    ESP.restart();
    return;
  }
  if (g_bleEnabled.load() && g_server) {
    const uint32_t now = millis();
    if (now - g_lastRecoveryAt >= BLE_RECOVERY_INTERVAL_MS) {
      g_lastRecoveryAt = now;
      if (g_server->getConnectedCount() == 0) {
        // Reconcile a missed disconnect callback and retry failed advertising.
        g_connected = false;
        g_connHandle = INVALID_CONN_HANDLE;
        g_notificationsEnabled = false;
        g_commandSeen = false;
        g_maintenanceMode = false;
        if (!NimBLEDevice::getAdvertising()->isAdvertising())
          startAdvertisingWithLog("disconnected recovery");
      } else if (g_connected.load()) {
        const bool ready = g_commandSeen.load();
        const bool setupExpired = !ready && bleTimeoutExpired(now, g_connectedAt.load(), BLE_SETUP_TIMEOUT_MS);
        if (setupExpired) {
          // Retry if disconnect fails; advertise after the link actually closes.
          const uint16_t handle = g_connHandle.load();
          if (handle != INVALID_CONN_HANDLE) g_server->disconnect(handle);
        }
      }
    }
  }
  String status;
  String raw;
  if (VendingSerial::takeResult(status, raw) && g_counterResult) {
    JsonDocument doc;
    doc["status"] = status;
    doc["bytes"] = raw.length();
    if (status == "complete") {
      CounterProtocol::Reading reading;
      const char* error = CounterProtocol::parse(raw.c_str(), raw.length(), reading);
      doc["valid"] = error == nullptr;
      if (error) {
        doc["error"] = error;
      } else {
        doc["omittedSlot13"] = reading.omittedSlot13;
        JsonArray temporary = doc["temporary"].to<JsonArray>();
        JsonArray permanent = doc["permanent"].to<JsonArray>();
        for (size_t i = 0; i < 15; ++i) {
          temporary.add(reading.temporary[i]);
          permanent.add(reading.permanent[i]);
        }
      }
    } else {
      doc["valid"] = false;
    }
    String json;
    serializeJson(doc, json);
    // Keep raw bytes separate so a maximum-size capture fits GATT's 512-byte
    // attribute limit without JSON escaping expanding it.
    g_counterRaw->setValue(reinterpret_cast<const uint8_t*>(raw.c_str()), raw.length());
    g_counterResult->setValue(json.c_str());
    notifyText("{\"event\":\"counter_read_finished\"}");
  }
}

bool isConnected() {
  return g_connected;
}

bool isMaintenanceMode() {
  return g_maintenanceMode;
}

static void enqueueNotificationImpl(const String& msg, ReplyKind kind) {
  if (!g_tx || !g_notificationQueue || !g_bleEnabled.load() ||
      !g_connected.load() || !g_notificationsEnabled.load()) return;
  auto* message = new (std::nothrow) PendingNotification{
      msg, g_connHandle.load(), g_sessionGeneration.load(), kind};
  if (!message || xQueueSend(g_notificationQueue, &message, 0) != pdTRUE) {
    delete message;
    if (kind != ReplyKind::Text) Serial.println("BLE GET: queue failed; disconnecting");
    // Force a clean retry if a full response cannot be queued.
    if (g_server && g_connected.load()) g_server->disconnect(g_connHandle.load());
  }
}

void notifyText(const String& msg) {
  enqueueNotificationImpl(msg, ReplyKind::Text);
}

void release() {
  if (!g_server && !g_tx && g_connHandle == INVALID_CONN_HANDLE) {
    return;
  }

  Serial.println("BLE release: stopping BLE before restart");
  releaseBleStack();
}

} // namespace

// Queue status requests without storage, Wi-Fi or JSON work on the NimBLE host task.
static void enqueueNotification(const String& msg, ReplyKind kind) {
  BLEManager::enqueueNotificationImpl(msg, kind);
}
