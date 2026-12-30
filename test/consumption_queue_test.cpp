// Host test: compile this file with src/consumption_queue.cpp using C++11 or newer.
#include "../src/consumption_queue.h"
#include "../src/lcd_policy.h"
#include <assert.h>
#include <algorithm>
#include <iostream>
#include <map>
#include <string>
#include <vector>

struct MemoryFiles : Consumption::Files {
  std::map<std::string, std::vector<uint8_t>> disk;
  std::string writing;
  long long remaining = -1;
  bool renameFailure = false, failureAfterRename = false, finishFailure = false, sizeFailure = false;
  unsigned compactions = 0;
  bool exists(const char* path) override { return disk.count(path) != 0; }
  size_t size(const char* path) override {
    return sizeFailure ? static_cast<size_t>(-1) : exists(path) ? disk[path].size() : 0;
  }
  bool read(const char* path, size_t offset, uint8_t* out, size_t length) override {
    if (!exists(path) || offset > size(path) || length > size(path) - offset) return false;
    std::copy(disk[path].begin() + offset, disk[path].begin() + offset + length, out);
    return true;
  }
  bool startWrite(const char* path, bool append) override {
    writing = path;
    if (!append) disk[writing].clear();
    return true;
  }
  bool write(const uint8_t* data, size_t length) override {
    size_t actual = remaining < 0 ? length : std::min(length, static_cast<size_t>(remaining));
    disk[writing].insert(disk[writing].end(), data, data + actual);
    if (remaining >= 0) remaining -= actual;
    return actual == length;
  }
  bool finishWrite() override { writing.clear(); return !finishFailure; }
  bool replace(const char* from, const char* to) override {
    if (renameFailure) return false;
    disk[to] = disk[from]; disk.erase(from); ++compactions;
    return !failureAfterRename;
  }
  bool remove(const char* path) override { return disk.erase(path) != 0; }
};

Consumption::Record event(unsigned button = 2) {
  Consumption::Record r;
  r.epoch = 1798556643; r.boot = 123456789012345ull; r.uptime = 1000;
  r.machineId = 355; r.button = button; r.uniqueCode = "PH1-5C-02";
  return r;
}
void requireEvent(Consumption::Queue& queue, uint64_t id, bool ready, const std::string& payload = "") {
  Consumption::Record got;
  assert(queue.get(id, got));
  assert(got.ready == ready && got.payload == payload);
  assert(got.epoch == 1798556643 && got.button == 2 && got.machineId == 355);
}

void consumptionSequence() {
  MemoryFiles files; Consumption::Queue queue;
  assert(queue.begin(files, 2000, 640 * 1024));
  auto r = event(); uint64_t pending = 0;
  for (int i = 0; i < 6; ++i) {
    auto action = LcdPolicy::transition(true, true, pending != 0, queue.suppressed());
    if (action == LcdPolicy::Action::Start) { assert(queue.create(r)); pending = r.id; }
    assert(queue.size() == 1 && !queue.firstReady() && queue.ready() == 0);
  }
  assert(LcdPolicy::transition(false, false, true, false) == LcdPolicy::Action::None);
  assert(LcdPolicy::transition(true, false, true, false) == LcdPolicy::Action::Complete);
  r.ready = true; assert(queue.put(r)); assert(queue.firstReady() == r.id && queue.ready() == 1);
  // Frozen bytes survive compaction/restart and delimiter-containing identities.
  r.uniqueCode = "vendor,\"device\"|identity";
  r.payload = "{\"StatusDateTime\":\"2026-12-29 08:34:03 PM\",\"ButtonNo\":\"2\"}";
  assert(queue.put(r));
  Consumption::Queue reboot;
  assert(reboot.begin(files, 2000, 640 * 1024));
  Consumption::Record got; assert(reboot.get(r.id, got));
  assert(got.payload == r.payload && got.uniqueCode == r.uniqueCode && got.epoch == r.epoch);
  // Error/no acknowledgement does not call erase; data remains across retry/reboot.
  assert(reboot.size() == 1);
  assert(reboot.erase(r.id));
  Consumption::Queue afterAck; assert(afterAck.begin(files, 2000, 640 * 1024));
  assert(afterAck.size() == 0);
  auto next = event(12); assert(afterAck.create(next)); assert(next.id > r.id);
  std::cout << "processing deduplication, ready, exact retry payload, ACK deletion: passed\n";
}

void capacityAndCompaction() {
  MemoryFiles files; Consumption::Queue queue;
  assert(queue.begin(files, 2000, 240 * 1024));
  for (unsigned i = 0; i < 2000; ++i) {
    auto r = event(); r.ready = true;
    assert(queue.create(r));
  }
  auto extra = event(); assert(!queue.create(extra) && queue.healthy() && queue.full());
  Consumption::Queue lower;
  assert(lower.begin(files, 1000, 240 * 1024));
  assert(lower.size() == 2000 && lower.full() && lower.ready() == 2000); // Lowering configuration cannot evict.
  for (uint64_t id : lower.ids()) {
    Consumption::Record r; assert(lower.get(id, r));
    r.payload = std::string(350, 'x'); assert(lower.put(r));
    assert(lower.erase(id));
  }
  assert(lower.size() == 0 && files.compactions > 0);
  auto next = event(); assert(lower.create(next) && next.id == 2001);
  Consumption::Queue reopen; assert(reopen.begin(files, 2000, 240 * 1024));
  requireEvent(reopen, next.id, false);
  std::cout << "2000-record capacity, lower limits, ordered drain and compaction: passed\n";
}

void tornWrites() {
  MemoryFiles base; Consumption::Queue q;
  assert(q.begin(base, 2000, 640 * 1024));
  auto r = event(); assert(q.create(r));
  // Test every byte boundary of a new/updating frame and of a deletion tombstone.
  size_t frameSize = q.bytes() - 25;
  for (size_t cut = 0; cut < frameSize; ++cut) {
    MemoryFiles f = base; Consumption::Queue live;
    assert(live.begin(f, 2000, 640 * 1024));
    f.remaining = cut;
    auto next = event(12); assert(!live.create(next));
    f.remaining = -1;
    Consumption::Queue reboot; assert(reboot.begin(f, 2000, 640 * 1024));
    assert(reboot.size() == 1); requireEvent(reboot, r.id, false);

    f = base; Consumption::Queue update; assert(update.begin(f, 2000, 640 * 1024));
    f.remaining = cut; auto ready = r; ready.ready = true; assert(!update.put(ready));
    f.remaining = -1;
    Consumption::Queue again; assert(again.begin(f, 2000, 640 * 1024));
    requireEvent(again, r.id, false);
  }
  for (size_t cut = 0; cut < 24; ++cut) {
    MemoryFiles f = base; Consumption::Queue live; assert(live.begin(f, 2000, 640 * 1024));
    f.remaining = cut; assert(!live.erase(r.id)); f.remaining = -1;
    Consumption::Queue reboot; assert(reboot.begin(f, 2000, 640 * 1024));
    requireEvent(reboot, r.id, false);
  }
  MemoryFiles f = base; Consumption::Queue uncertain;
  assert(uncertain.begin(f, 2000, 640 * 1024));
  f.finishFailure = true; auto next = event(12);
  assert(!uncertain.create(next) && !uncertain.healthy());
  f.finishFailure = false;
  Consumption::Queue restored; assert(restored.begin(f, 2000, 640 * 1024));
  assert(restored.size() == 2); // A failed sync may still have committed: preserve it.
  MemoryFiles inaccessible = base; inaccessible.sizeFailure = true;
  auto original = inaccessible.disk;
  Consumption::Queue unreadable;
  assert(!unreadable.begin(inaccessible, 2000, 640 * 1024));
  assert(inaccessible.disk == original);
  std::cout << "power cut at every byte of append/update/ACK tombstone: passed\n";
}

void compactionFailures() {
  MemoryFiles base; Consumption::Queue q;
  assert(q.begin(base, 2000, 1024));
  auto r = event(); r.payload = std::string(200, 'a'); assert(q.create(r));
  // Fill just below the compaction threshold using replacement snapshots.
  while (q.bytes() + (64 + r.uniqueCode.size() + r.payload.size()) <= 1024) assert(q.put(r));
  auto original = base.disk[Consumption::Queue::logPath()];
  for (int mode = 0; mode < 3; ++mode) {
    MemoryFiles f = base; Consumption::Queue live; assert(live.begin(f, 2000, 1024));
    if (mode == 0) f.remaining = 20;
    if (mode == 1) f.renameFailure = true;
    if (mode == 2) f.failureAfterRename = true;
    assert(!live.put(r));
    f.remaining = -1; f.renameFailure = false; f.failureAfterRename = false;
    Consumption::Queue reboot; assert(reboot.begin(f, 2000, 1024));
    requireEvent(reboot, r.id, false, r.payload);
  }
  MemoryFiles corrupt = base;
  corrupt.disk[Consumption::Queue::logPath()].back() ^= 1;
  auto damaged = corrupt.disk;
  Consumption::Queue rejected;
  assert(!rejected.begin(corrupt, 2000, 1024) && !rejected.healthy());
  assert(corrupt.disk == damaged); // No destructive automatic reformat/recovery.
  std::cout << "compaction interruptions, atomic replacement and corruption preservation: passed\n";
}

void recoveryAndMigration() {
  MemoryFiles f; Consumption::Queue q; assert(q.begin(f, 2000, 640 * 1024));
  auto legacy = event(); legacy.id = 1; assert(q.put(legacy));
  // Repeat migration after reboot, using the same legacy index-based IDs.
  Consumption::Queue reboot; assert(reboot.begin(f, 2000, 640 * 1024));
  assert(reboot.contains(1)); assert(reboot.put(legacy)); assert(reboot.size() == 1);
  auto unknown = event(12); unknown.epoch = 0; unknown.ready = true;
  assert(reboot.create(unknown)); assert(reboot.blocked() == 1 && reboot.ready() == 1);
  assert(reboot.setSuppressed(true));
  legacy.ready = true; assert(reboot.put(legacy));
  assert(reboot.firstReady() == legacy.id);
  assert(reboot.erase(legacy.id)); assert(!reboot.firstReady());
  auto later = event(); later.ready = true; assert(reboot.create(later));
  assert(reboot.firstReady() == later.id); // Unknown time never blocks later records.
  Consumption::Queue again; assert(again.begin(f, 2000, 640 * 1024));
  assert(again.suppressed() && again.blocked() == 1);
  unknown.epoch = 1798556643; assert(again.put(unknown)); assert(again.blocked() == 0);
  assert(again.setSuppressed(false));
  std::cout << "resumable import, recovery suppression and timestamp blocking: passed\n";
}
int main() {
  consumptionSequence(); capacityAndCompaction(); tornWrites(); compactionFailures(); recoveryAndMigration();
  std::cout << "All consumption journal tests passed.\n";
}
