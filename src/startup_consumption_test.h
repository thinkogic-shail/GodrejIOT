#pragma once
#include "consumption_queue.h"

namespace StartupConsumptionTest {
class MarkerStore {
 public:
  virtual ~MarkerStore() {}
  virtual bool read(uint64_t& value) = 0;
  virtual bool write(uint64_t value) = 0;
};

// A test-only fixture. The pending marker is durable before records are created,
// and the completed marker is durable before any of them may be published.
class Seeder {
 public:
  enum class State { Disabled, Waiting, Completed, Full, Error };
  bool begin(MarkerStore& store, bool enabled, uint32_t batch, size_t count) {
    store_ = &store; batch_ = batch; count_ = count;
    deferred_.clear();
    if (!batch || !count || count > 14) return fail();
    uint64_t value;
    if (!store.read(value) || (value & 0xFFFFFFFFu) > 1) return fail();
    uint32_t previous = static_cast<uint32_t>(value >> 32);
    if (!enabled || previous > batch) {
      // Disabling an interrupted test cancels remaining creation, never existing
      // queued data. This also prevents re-enabling that batch from duplicating it.
      if (previous && !(value & 1) && !store.write(value | 1)) return fail();
      state_ = enabled ? State::Completed : State::Disabled;
      return true;
    }
    if (previous == batch && (value & 1)) { state_ = State::Completed; return true; }
    if (previous != batch && !store.write(uint64_t(batch) << 32)) return fail();
    state_ = State::Waiting;
    return true;
  }

  bool run(Consumption::Queue& queue, int64_t epoch, int32_t machineId,
           const std::string& uniqueCode, uint32_t captureUptimeMs = 0) {
    if (state_ != State::Waiting) return state_ != State::Error;
    // Saved registration is required, but an offline boot can queue records with
    // unknown timestamps. They remain unsendable until this boot synchronizes.
    if (machineId <= 0 || uniqueCode.empty()) return true;
    bool found[14] = {};
    const uint64_t tag = 0x5445535400000000ULL | batch_; // TEST + monotonic batch ID.
    for (uint64_t id : queue.ids()) {
      Consumption::Record record;
      if (!queue.get(id, record)) return fail();
      if (record.boot != tag || !record.uptime || record.uptime > count_) continue;
      if (record.machineId != machineId || record.uniqueCode != uniqueCode) return fail();
      found[record.uptime - 1] = true;
    }
    size_t missing = 0;
    for (size_t i = 0; i < count_; ++i) if (!found[i]) ++missing;
    const size_t free = queue.size() < queue.capacity() ? queue.capacity() - queue.size() : 0;
    if (missing > free) {
      // Do not evict real data, overfill the queue, or deadlock its publisher.
      if (!complete()) return false;
      state_ = State::Full;
      return true;
    }
    for (size_t i = 0; i < count_; ++i) {
      if (found[i]) continue;
      Consumption::Record record;
      const uint32_t offsetSeconds = count_ - 1 - i;
      record.epoch = epoch ? epoch - offsetSeconds : 0;
      record.boot = tag;
      record.uptime = i + 1; // Stable fixture slot for power-cut recovery; epoch is known.
      record.machineId = machineId;
      record.button = i + 1;
      record.uniqueCode = uniqueCode;
      record.ready = true;
      if (!queue.create(record)) return fail();
      if (!epoch) deferred_.push_back({record.id, captureUptimeMs, offsetSeconds});
    }
    return complete();
  }

  bool resolveTimestamps(Consumption::Queue& queue, int64_t epoch, uint32_t nowMs) {
    if (!epoch) return true;
    // Resolve only records created in this uninterrupted boot. After power loss
    // the original wall time is unknowable; persisted records stay blocked.
    for (unsigned count = 0; count < 4 && !deferred_.empty(); ++count) {
      const Deferred& deferred = deferred_.back();
      Consumption::Record record;
      if (!queue.get(deferred.id, record)) return fail();
      if (!record.epoch) {
        record.epoch = epoch - static_cast<int64_t>((nowMs - deferred.capturedAt) / 1000)
            - deferred.offsetSeconds;
        if (!queue.put(record)) return fail();
      }
      deferred_.pop_back();
    }
    return true;
  }

  bool blocksPublishing() const { return state_ == State::Waiting || state_ == State::Error; }
  State state() const { return state_; }
  const char* status() const {
    switch (state_) {
      case State::Disabled: return "disabled";
      case State::Waiting: return "waiting_for_provisioning";
      case State::Completed: return "completed";
      case State::Full: return "skipped_queue_full";
      default: return "storage_error";
    }
  }
 private:
  struct Deferred { uint64_t id; uint32_t capturedAt; uint32_t offsetSeconds; };
  std::vector<Deferred> deferred_;
  MarkerStore* store_ = nullptr;
  uint32_t batch_ = 0;
  size_t count_ = 0;
  State state_ = State::Disabled;
  bool fail() { state_ = State::Error; return false; }
  bool complete() {
    if (!store_->write((uint64_t(batch_) << 32) | 1)) return fail();
    state_ = State::Completed;
    return true;
  }
};
}
