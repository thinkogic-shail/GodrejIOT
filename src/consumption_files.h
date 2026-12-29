#pragma once
#include "consumption_queue.h"
#include <LittleFS.h>
#include <algorithm>
#include <stdio.h>
#include <unistd.h>
#include <esp_partition.h>
#include <esp_task_wdt.h>

namespace Consumption {
// Mount the existing filesystem partition. Format only a verified erased partition;
// never format an unreadable/populated partition and silently discard its records.
inline bool mountQueueFilesystem() {
  if (LittleFS.begin(false, "/littlefs", 4, "spiffs")) return true;
  const esp_partition_t* partition = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "spiffs");
  if (!partition) return false;
  uint8_t data[256];
  for (size_t offset = 0; offset < partition->size; offset += sizeof(data)) {
    size_t length = std::min(sizeof(data), partition->size - offset);
    if (esp_partition_read(partition, offset, data, length) != ESP_OK) return false;
    for (size_t i = 0; i < length; ++i) if (data[i] != 0xFF) return false;
    if ((offset & 0xFFFF) == 0) taskYIELD();
  }
  return LittleFS.format() && LittleFS.begin(false, "/littlefs", 4, "spiffs");
}

class LittleFiles : public Files {
 public:
  bool exists(const char* path) override { return LittleFS.exists(path); }
  size_t size(const char* path) override {
    File file = LittleFS.open(path, FILE_READ);
    return file ? file.size() : static_cast<size_t>(-1);
  }
  bool read(const char* path, size_t offset, uint8_t* data, size_t length) override {
    File file = LittleFS.open(path, FILE_READ);
    return file && file.seek(offset) && file.read(data, length) == length;
  }
  bool startWrite(const char* path, bool append) override {
    const std::string absolute = std::string("/littlefs") + path;
    output_ = fopen(absolute.c_str(), append ? "ab" : "wb");
    return output_ != nullptr;
  }
  bool write(const uint8_t* data, size_t length) override {
    return output_ && fwrite(data, 1, length, output_) == length;
  }
  bool finishWrite() override {
    if (!output_) return false;
    bool ok = fflush(output_) == 0;
    if (fsync(fileno(output_)) != 0) ok = false;
    if (fclose(output_) != 0) ok = false;
    output_ = nullptr;
    return ok;
  }
  bool replace(const char* source, const char* destination) override {
    // LittleFS rename atomically replaces an existing destination.
    return LittleFS.rename(source, destination);
  }
  bool remove(const char* path) override { return LittleFS.remove(path); }
  void service() override {
    const uint32_t now = millis();
    if (now - lastService_ < 20) return;
    if (esp_task_wdt_status(nullptr) == ESP_OK) esp_task_wdt_reset();
    vTaskDelay(1); // Let lower-priority tasks and the idle watchdog run as well.
    lastService_ = millis();
  }
 private:
  FILE* output_ = nullptr;
  uint32_t lastService_ = 0;
};
}
