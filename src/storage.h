#pragma once
#include <Arduino.h>
#include "machine_info.h"

namespace Storage {
  String deviceProfile();
  bool saveDeviceProfile(const String& value);
  bool lcdAutoRinse();
  bool saveLcdAutoRinse(bool enabled);
  uint32_t lcdPollInterval();
  bool saveLcdPollInterval(uint32_t value);
  bool begin(const char* ns = "godrej");

  bool saveUniqueCode(const String& uniqueCode);
  bool loadUniqueCode(String& outUniqueCode);

  bool saveMachineInfo(const MachineInfo& info);
  bool loadMachineInfo(MachineInfo& outInfo);
  // Removes only provisioning data, preserving identity and connection settings.
  bool clearMachineInfo();

  bool saveConfiguration(const String& json);
  bool loadConfiguration(String& json);

  bool clearAll();

  bool isProvisioned(); // machineInfo.valid == true AND machineId > 0
  void factoryReset(bool reboot = true);

  bool saveWiFi(const String& ssid, const String& pass);
  bool loadWiFi(String& outSsid, String& outPass);

  bool saveTimezone(int minutes);
  int loadTimezone();

  bool saveNetworkMode(const String& mode);
  bool loadNetworkMode(String& outMode);

  bool saveMqttSettings(const String& host, uint16_t port, const String& user, const String& pass);
  bool loadMqttSettings(String& outHost, uint16_t& outPort, String& outUser, String& outPass);
  bool saveSimSettings(const String& apn, const String& user, const String& pass, const String& pin);
  bool loadSimSettings(String& apn, String& user, String& pass, String& pin);
}
