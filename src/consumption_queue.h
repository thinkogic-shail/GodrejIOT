#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string>
#include <vector>

namespace Consumption {
struct Record {
  uint64_t id = 0;
  int64_t epoch = 0;
  uint64_t boot = 0;
  uint32_t uptime = 0;
  int32_t machineId = 0;
  uint32_t button = 0;
  bool ready = false;
  std::string uniqueCode;
  // Only frozen/in-flight or migrated records need the exact JSON wire payload.
  std::string payload;
};

// Kept independent of Arduino so the actual journal can be fault-tested on a host.
class Files {
 public:
  virtual ~Files() {}
  virtual bool exists(const char* path) = 0;
  virtual size_t size(const char* path) = 0;
  virtual bool read(const char* path, size_t offset, uint8_t* data, size_t length) = 0;
  virtual bool startWrite(const char* path, bool append) = 0;
  virtual bool write(const uint8_t* data, size_t length) = 0;
  virtual bool finishWrite() = 0; // Must flush durable storage before returning.
  virtual bool replace(const char* source, const char* destination) = 0;
  virtual bool remove(const char* path) = 0;
  virtual void service() {}
};

class Queue {
 public:
  bool begin(Files& files, size_t capacity, size_t journalBudget);
  bool create(Record& record);
  bool put(const Record& record); // Also used for idempotent legacy migration.
  bool get(uint64_t id, Record& record);
  bool erase(uint64_t id); // Caller must have received the server acknowledgement.
  bool setSuppressed(bool value);
  bool suppressed() const { return suppressed_; }
  bool healthy() const { return healthy_; }
  size_t size() const { return index_.size(); }
  bool full() const { return size() >= capacity_; }
  size_t capacity() const { return capacity_; }
  size_t bytes() const { return bytes_; }
  size_t blocked() const;
  size_t ready() const;
  uint64_t firstReady() const;
  std::vector<uint64_t> ids() const;
  bool contains(uint64_t id) const;
  static const char* logPath();
  static const char* temporaryPath();

 private:
  struct Entry { uint64_t id; uint32_t offset; uint32_t flags; };
  Files* files_ = nullptr;
  std::vector<Entry> index_;
  size_t capacity_ = 0, budget_ = 0, bytes_ = 0;
  uint64_t nextId_ = 1;
  bool healthy_ = false, suppressed_ = false;
  bool fail();
  bool compact();
  bool append(uint16_t type, uint64_t id, const std::vector<uint8_t>& body, size_t& offset);
  bool readFrame(const char* path, size_t offset, uint16_t& type, uint64_t& id,
                 std::vector<uint8_t>& body, size_t& length);
  bool apply(uint16_t type, uint64_t id, const std::vector<uint8_t>& body, size_t offset);
};
}
