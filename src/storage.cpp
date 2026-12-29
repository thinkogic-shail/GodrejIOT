#include "storage.h"
#include "config.h"
#include "configuration_manager.h"
#include <Preferences.h>

static Preferences prefs;
static constexpr uint16_t STORAGE_SCHEMA_VERSION = 1;
static constexpr const char* KEY_SCHEMA = "schema";

static bool writeString(const char* key, const String& value) {
  return prefs.putString(key, value) == value.length();
}

namespace Storage {

bool begin(const char* ns) {
  if (!prefs.begin(ns, false)) {
    Serial.println("Storage begin failed");
    return false;
  }

  uint16_t storedVersion = prefs.getUShort(KEY_SCHEMA, 0);
  if (storedVersion == 0) {
    if (prefs.putUShort(KEY_SCHEMA, STORAGE_SCHEMA_VERSION) != sizeof(uint16_t)) {
      Serial.println("Storage schema initialization failed");
      return false;
    }
    return true;
  }

  if (storedVersion != STORAGE_SCHEMA_VERSION) {
    Serial.print("Storage schema mismatch. Stored=");
    Serial.print(storedVersion);
    Serial.print(" Current=");
    Serial.println(STORAGE_SCHEMA_VERSION);

    bool cleared = prefs.clear();
    bool versionWritten = prefs.putUShort(KEY_SCHEMA, STORAGE_SCHEMA_VERSION) == sizeof(uint16_t);
    if (!cleared || !versionWritten) {
      Serial.println("Storage schema reset failed");
      return false;
    }
  }

  return true;
}

String deviceProfile() { return prefs.getString("profile", DEFAULT_DEVICE_PROFILE); }
bool saveDeviceProfile(const String& value) {
  return (value == "godrej_lcd" || value == "godrej_counters") && writeString("profile", value);
}
bool lcdAutoRinse() { return prefs.getBool("lcd_rinse", DEFAULT_LCD_AUTO_RINSE); }
bool saveLcdAutoRinse(bool enabled) { return prefs.putBool("lcd_rinse", enabled) == 1; }
uint32_t lcdPollInterval() { return prefs.getUInt("lcd_poll", DEFAULT_LCD_POLL_INTERVAL_MS); }
bool saveLcdPollInterval(uint32_t value) {
  return value >= 100 && value <= 3600000 && prefs.putUInt("lcd_poll", value) == sizeof(uint32_t);
}

bool saveUniqueCode(const String& uniqueCode) {
  return writeString("unique", uniqueCode);
}

bool loadUniqueCode(String& outUniqueCode) {
  if (!prefs.isKey("unique")) {
    outUniqueCode = "";
    return false;
  }

  outUniqueCode = prefs.getString("unique", "");
  return outUniqueCode.length() > 0;
}

bool saveMachineInfo(const MachineInfo& info) {
  bool ok = true;
  ok &= prefs.putBool("valid", info.valid) == 1;
  ok &= prefs.putInt("mid", info.MachineId) == sizeof(int);
  ok &= prefs.putInt("cid", info.CompanyId) == sizeof(int);
  ok &= prefs.putInt("lid", info.LocationId) == sizeof(int);
  ok &= prefs.putInt("ssid", info.ScreenSaverId) == sizeof(int);
  ok &= prefs.putInt("msi", info.MachineStatusInterval) == sizeof(int);
  ok &= prefs.putInt("mri", info.MachineReadCounterInterval) == sizeof(int);

  ok &= writeString("ecode", info.ErrorCode);
  ok &= writeString("emsg", info.ErrorMessage);
  ok &= writeString("rtype", info.RequestType);
  ok &= writeString("mname", info.MachineName);
  ok &= writeString("cname", info.CompanyName);
  ok &= writeString("lname", info.LocationName);
  ok &= writeString("model", info.ModelNo);
  ok &= writeString("serial", info.SerialNo);
  ok &= writeString("asset", info.AssetNo);
  ok &= writeString("sw", info.SoftwareVersion);
  ok &= writeString("inst", info.InstallationDate);
  ok &= writeString("video", info.VideoURL);

  if (!ok) {
    Serial.println("Storage saveMachineInfo failed");
  }
  return ok;
}

bool clearMachineInfo() {
  // Invalidate first so interrupted cleanup cannot reuse partially cleared data.
  if (prefs.putBool("valid", false) != 1) return false;
  static const char* const keys[] = {
      "mid", "cid", "lid", "ssid", "msi", "mri", "ecode", "emsg", "rtype",
      "mname", "cname", "lname", "model", "serial", "asset", "sw", "inst", "video"};
  bool ok = true;
  for (const char* key : keys) {
    if (prefs.isKey(key) && !prefs.remove(key)) ok = false;
  }
  return ok;
}

bool loadMachineInfo(MachineInfo& outInfo) {
  bool valid = prefs.getBool("valid", false);
  int mid = prefs.getInt("mid", 0);

  if (!valid || mid <= 0) return false;

  outInfo.valid = valid;
  outInfo.MachineId = mid;
  outInfo.CompanyId = prefs.getInt("cid", 0);
  outInfo.LocationId = prefs.getInt("lid", 0);
  outInfo.ScreenSaverId = prefs.getInt("ssid", 0);
  outInfo.MachineStatusInterval = prefs.getInt("msi", 0);
  outInfo.MachineReadCounterInterval = prefs.getInt("mri", 0);

  outInfo.ErrorCode = prefs.getString("ecode", "");
  outInfo.ErrorMessage = prefs.getString("emsg", "");
  outInfo.RequestType = prefs.getString("rtype", "");
  outInfo.MachineName = prefs.getString("mname", "");
  outInfo.CompanyName = prefs.getString("cname", "");
  outInfo.LocationName = prefs.getString("lname", "");
  outInfo.ModelNo = prefs.getString("model", "");
  outInfo.SerialNo = prefs.getString("serial", "");
  outInfo.AssetNo = prefs.getString("asset", "");
  outInfo.SoftwareVersion = prefs.getString("sw", "");
  outInfo.InstallationDate = prefs.getString("inst", "");
  outInfo.VideoURL = prefs.getString("video", "");

  return true;
}

bool clearAll() {
  bool cleared = prefs.clear();
  if (cleared) ConfigurationManager::reset();
  bool versionWritten = prefs.putUShort(KEY_SCHEMA, STORAGE_SCHEMA_VERSION) == sizeof(uint16_t);
  return cleared && versionWritten;
}

bool saveConfiguration(const String& json) {
  // Avoid rewriting flash when the server returns the same configuration.
  if (prefs.getString("configuration", "") == json) return true;
  return writeString("configuration", json);
}

bool loadConfiguration(String& json) {
  json = prefs.getString("configuration", "");
  return !json.isEmpty();
}

bool isProvisioned() {
  bool valid = prefs.getBool("valid", false);
  int mid = prefs.getInt("mid", 0);
  return valid && mid > 0;
}

void factoryReset(bool reboot) {
  Serial.println("FACTORY RESET STARTED");
  Serial.println("Clearing NVS storage...");
  bool ok = clearAll();
  Serial.println(ok ? "NVS cleared successfully" : "NVS clear failed");

  if (reboot) {
    Serial.println("Rebooting device...");
    delay(500);
    ESP.restart();
  }
}

bool saveWiFi(const String& ssid, const String& pass) {
  bool ok = writeString("wifi_ssid", ssid);
  ok &= writeString("wifi_pass", pass);
  if (!ok) {
    Serial.println("Storage saveWiFi failed");
  }
  return ok;
}

bool loadWiFi(String& outSsid, String& outPass) {
  if (!prefs.isKey("wifi_ssid")) {
    outSsid = "";
    outPass = "";
    return false;
  }

  outSsid = prefs.getString("wifi_ssid", "");
  outPass = prefs.getString("wifi_pass", "");
  return true;
}

bool saveTimezone(int minutes) {
  return prefs.putInt("tz_minutes", minutes) == sizeof(int);
}
int loadTimezone() { return prefs.getInt("tz_minutes", 330); }

bool saveNetworkMode(const String& mode) {
  return writeString("net_mode", mode);
}

bool loadNetworkMode(String& outMode) {
  if (!prefs.isKey("net_mode")) {
    outMode = "";
    return false;
  }

  outMode = prefs.getString("net_mode", "");
  return outMode.length() > 0;
}

bool saveMqttSettings(const String& host, uint16_t port, const String& user, const String& pass) {
  bool ok = writeString("mqtt_host", host);
  ok &= prefs.putUShort("mqtt_port", port) == sizeof(uint16_t);
  ok &= writeString("mqtt_user", user);
  ok &= writeString("mqtt_pass", pass);
  if (!ok) {
    Serial.println("Storage saveMqttSettings failed");
  }
  return ok;
}

bool loadMqttSettings(String& outHost, uint16_t& outPort, String& outUser, String& outPass) {
  if (!prefs.isKey("mqtt_host")) {
    outHost = "";
    outPort = 0;
    outUser = "";
    outPass = "";
    return false;
  }

  outHost = prefs.getString("mqtt_host", "");
  outPort = prefs.getUShort("mqtt_port", 0);
  outUser = prefs.getString("mqtt_user", "");
  outPass = prefs.getString("mqtt_pass", "");
  return outHost.length() > 0 && outPort > 0;
}

bool saveSimSettings(const String& apn, const String& user, const String& pass, const String& pin) {
  bool ok = writeString("sim_apn", apn);
  ok &= writeString("sim_user", user);
  ok &= writeString("sim_pass", pass);
  ok &= writeString("sim_pin", pin);
  return ok;
}

bool loadSimSettings(String& apn, String& user, String& pass, String& pin) {
  if (!prefs.isKey("sim_apn")) return false;
  apn = prefs.getString("sim_apn", "");
  user = prefs.getString("sim_user", "");
  pass = prefs.getString("sim_pass", "");
  pin = prefs.getString("sim_pin", "");
  return true;
}
} // namespace
