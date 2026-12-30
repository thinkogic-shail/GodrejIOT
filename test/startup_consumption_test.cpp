#include "../src/startup_consumption_test.h"
#include "../src/status_ack_policy.h"
#include "support/memory_files.h"
#include <assert.h>
#include <stdio.h>

using Seeder = StartupConsumptionTest::Seeder;
struct Marker : StartupConsumptionTest::MarkerStore {
  uint64_t value = 0;
  unsigned writes = 0, failOnWrite = 0;
  bool read(uint64_t& output) override { output = value; return true; }
  bool write(uint64_t input) override {
    if (++writes == failOnWrite) return false;
    value = input; return true;
  }
};
constexpr int64_t NOW = 1798556643;
void run(Seeder& seeder, Consumption::Queue& queue, int64_t now = NOW) {
  assert(seeder.run(queue, now, 355, "PH1-5C-02"));
}
void checkBatch(Consumption::Queue& queue) {
  assert(queue.size() == 3);
  bool buttons[3] = {};
  for (uint64_t id : queue.ids()) {
    Consumption::Record r; assert(queue.get(id, r));
    assert(r.ready && r.epoch && r.machineId == 355 && r.uniqueCode == "PH1-5C-02");
    assert(r.button >= 1 && r.button <= 3 && !buttons[r.button - 1]);
    buttons[r.button - 1] = true;
    assert(StatusAckPolicy::consumptionId(r.boot, r.id, r.epoch).size() <= 100);
  }
}
void onceAndRetest() {
  MemoryFiles files; Marker marker; Consumption::Queue queue;
  assert(queue.begin(files, 2000, 640 * 1024));
  Seeder s; assert(s.begin(marker, true, 1, 3));
  assert(s.blocksPublishing());
  assert(s.run(queue, NOW, 0, "PH1-5C-02") && queue.size() == 0);
  assert(s.run(queue, NOW, 355, "") && queue.size() == 0);
  run(s, queue); checkBatch(queue);
  assert(!s.blocksPublishing() && s.state() == Seeder::State::Completed);
  for (uint64_t id : queue.ids()) {
    Consumption::Record r; assert(queue.get(id, r));
    assert(r.epoch == NOW - (3 - r.button));
    assert(queue.erase(id)); // Normal publisher only does this after its matching ACK.
  }
  Consumption::Queue reboot; assert(reboot.begin(files, 2000, 640 * 1024));
  Seeder again; assert(again.begin(marker, true, 1, 3));
  run(again, reboot); assert(reboot.size() == 0 && !again.blocksPublishing());
  Seeder next; assert(next.begin(marker, true, 2, 3));
  run(next, reboot, NOW + 100); checkBatch(reboot);
  Seeder older; assert(older.begin(marker, true, 1, 3));
  run(older, reboot); checkBatch(reboot); // Decreasing batch ID does not replay old tests.
  puts("startup time/identity gating, one-time seed and next-batch retest: passed");
}
void powerCuts() {
  // One ordinary record is 24 header + 40 fixed + 9 identity = 73 bytes.
  for (long long cut = 0; cut < 3 * 73; ++cut) {
    MemoryFiles files; Marker marker; Consumption::Queue queue;
    assert(queue.begin(files, 2000, 640 * 1024));
    Seeder s; assert(s.begin(marker, true, 1, 3));
    files.remaining = cut;
    assert(!s.run(queue, NOW, 355, "PH1-5C-02") && s.blocksPublishing());
    files.remaining = -1;
    Consumption::Queue reboot; assert(reboot.begin(files, 2000, 640 * 1024));
    Seeder resumed; assert(resumed.begin(marker, true, 1, 3));
    run(resumed, reboot, NOW + 100);
    checkBatch(reboot); // Partial batches resume; no duplicate fixture slots.
  }
  MemoryFiles files; Marker marker; Consumption::Queue queue;
  assert(queue.begin(files, 2000, 640 * 1024));
  Seeder s; assert(s.begin(marker, true, 1, 3));
  marker.failOnWrite = 2; // All queue records saved; completion marker fails.
  assert(!s.run(queue, NOW, 355, "PH1-5C-02")); checkBatch(queue);
  const size_t bytes = queue.bytes();
  marker.failOnWrite = 0;
  Consumption::Queue reboot; assert(reboot.begin(files, 2000, 640 * 1024));
  Seeder resumed; assert(resumed.begin(marker, true, 1, 3));
  run(resumed, reboot, NOW + 100); checkBatch(reboot);
  assert(reboot.bytes() == bytes); // Only the NVS marker is retried, not the records.
  puts("every-byte startup interruption and completion-marker recovery: passed");
}
void disableAndFull() {
  MemoryFiles files; Marker marker; Consumption::Queue queue;
  assert(queue.begin(files, 2000, 640 * 1024));
  Seeder off; assert(off.begin(marker, false, 1, 3));
  run(off, queue); assert(queue.size() == 0 && marker.value == 0);
  Seeder s; assert(s.begin(marker, true, 1, 3));
  files.remaining = 73;
  assert(!s.run(queue, NOW, 355, "PH1-5C-02"));
  files.remaining = -1;
  Consumption::Queue reboot; assert(reboot.begin(files, 2000, 640 * 1024));
  assert(reboot.size() == 1);
  Seeder cancelled; assert(cancelled.begin(marker, false, 1, 3));
  assert(!cancelled.blocksPublishing());
  for (uint64_t id : reboot.ids()) assert(reboot.erase(id));
  Seeder reenabled; assert(reenabled.begin(marker, true, 1, 3));
  run(reenabled, reboot); assert(reboot.size() == 0);

  MemoryFiles fullFiles; Marker fullMarker; Consumption::Queue full;
  assert(full.begin(fullFiles, 2, 640 * 1024));
  Consumption::Record r; r.button = 14; r.epoch = NOW; r.ready = true;
  assert(full.create(r)); r.id = 0; assert(full.create(r));
  Seeder skip; assert(skip.begin(fullMarker, true, 1, 3));
  run(skip, full);
  assert(skip.state() == Seeder::State::Full && !skip.blocksPublishing() && full.size() == 2);
  puts("disabled fixture, interrupted-batch cancellation and no eviction on full queue: passed");
}
void offlineCreation() {
  MemoryFiles files; Marker marker; Consumption::Queue queue;
  assert(queue.begin(files, 2000, 640 * 1024));
  Seeder s; assert(s.begin(marker, true, 2, 3));
  assert(s.run(queue, 0, 355, "PH1-5C-02", 1000));
  assert(queue.size() == 3 && queue.ready() == 3 && queue.blocked() == 3);
  assert(!queue.firstReady()); // Ready count is visible offline, not yet publishable.
  assert(s.resolveTimestamps(queue, 0, 15000));
  assert(queue.blocked() == 3);
  assert(s.resolveTimestamps(queue, NOW + 20, 21000));
  assert(queue.blocked() == 0 && queue.ready() == 3 && queue.firstReady());
  for (uint64_t id : queue.ids()) {
    Consumption::Record r; assert(queue.get(id, r));
    assert(r.epoch == NOW - (3 - r.button)); // Capture time, not reconnect time.
  }
  MemoryFiles interruptedFiles; Marker interruptedMarker; Consumption::Queue offline;
  assert(offline.begin(interruptedFiles, 2000, 640 * 1024));
  Seeder offlineSeed; assert(offlineSeed.begin(interruptedMarker, true, 2, 3));
  assert(offlineSeed.run(offline, 0, 355, "PH1-5C-02", 1000));
  Consumption::Queue reboot; assert(reboot.begin(interruptedFiles, 2000, 640 * 1024));
  Seeder rebootSeed; assert(rebootSeed.begin(interruptedMarker, true, 2, 3));
  assert(rebootSeed.resolveTimestamps(reboot, NOW + 100, 1000));
  assert(reboot.size() == 3 && reboot.ready() == 3 && reboot.blocked() == 3);
  assert(!reboot.firstReady()); // Never invent original wall time after power loss.
  puts("offline count=3, same-boot time recovery and power-loss timestamp preservation: passed");
}
int main() { onceAndRetest(); powerCuts(); disableAndFull(); offlineCreation(); }
