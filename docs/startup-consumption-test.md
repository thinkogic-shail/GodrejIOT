# Temporary startup consumption test

The one-time startup fixture is disabled by default. Enable it in `src/config.h`
to test in LCD mode without a vending machine or Android test command:

```cpp
static constexpr bool ENABLE_STARTUP_CONSUMPTION_TEST = false; // Set true to test.
static constexpr uint32_t STARTUP_CONSUMPTION_TEST_BATCH_ID = 2;
static constexpr size_t STARTUP_CONSUMPTION_TEST_COUNT = 3;
```

The batch requires saved UniqueCode and valid saved machine registration. It
creates three ready records for buttons 1, 2 and 3 even if Wi-Fi is unavailable
and the clock has not synchronized. Ready count therefore increases offline.
With a synchronized clock, timestamps are in the most recent three seconds.
Otherwise timestamps start unknown and are recovered from elapsed uptime when
this same boot synchronizes; publishing waits for that recovery. Reconnect without
rebooting to finish this test. Power loss before initial synchronization preserves
the records/count but their original times cannot be recovered; they remain blocked.
These are normal consumption events
for the configured machine: they will insert real rows into the UAT database.
Use the test machine registration. No physical dispensing/rinse command is sent
by the fixture, and no actual Processing LCD reply is required.

Records use the existing binary filesystem queue and the normal payload builder,
persistent RequestId, MQTT publishing, retry and matching-acknowledgement deletion.
The fixture does not fake a successful acknowledgement or remove records itself.
Deploy the latest RequestId-aware procedure/service before expecting queue deletion.

Flash the application update, reboot, and subscribe to:

- `godrej/sendstatus/<UniqueCode>` for the three consumption messages.
- `godrej/getinfo/<UniqueCode>` for Status/00 with the matching RequestId.

`READ_ALL.readyToPushCount` rises by three and returns to its previous count as
acknowledgements arrive; fast delivery may finish before a manual refresh.
`GET.telemetry.lcd.startupTestState` reports waiting/completed/skipped-queue-full
or storage-error state. Pending state waits for saved registration; test record
creation is allowed during BLE maintenance, while publishing and UART commands
remain paused. The fixture has no effect in the counters profile.

For the offline test, flash batch 2 with Wi-Fi off after the machine has already
been provisioned. Wait a few seconds and read readyToPushCount; with no old backlog,
it should be 3. Reconnect Wi-Fi without rebooting, wait for time synchronization,
then observe MQTT sends and matching acknowledgements. If the count is zero,
check saved registration and whether that batch already completed/pushed. Batch 1
was used by the previous build and is not automatically regenerated.

## Disable or repeat

After testing, set `ENABLE_STARTUP_CONSUMPTION_TEST = false` and rebuild/flash.
Already queued records stay stored and still require normal acknowledgement.

To generate another batch, enable the flag and increase
`STARTUP_CONSUMPTION_TEST_BATCH_ID` to 3, then 4, etc. Rebooting/reflashing with
the same or a lower batch ID does not generate another batch. Count is 1 through
14, within queue capacity. Change the batch ID when changing the test count.

An 8-byte marker in the NVS namespace `lcd_test` tracks the pending/completed
batch. Records are identified by a stable fixture batch/slot in their existing
metadata. Publishing waits until the completion marker is durable. A power cut
partway through creation resumes missing slots instead of duplicating records.
Disabling an interrupted fixture cancels further creation but preserves existing
queued records. A full queue is never evicted; the batch is skipped and normal
publishing resumes. Increase the batch ID after freeing space to retry that test.
Erasing NVS resets the test marker; use batch IDs rather than Erase All to retest.

This is a queue/MQTT/SQL/acknowledgement test, not a replacement for real LCD
response parsing, dispense detection or physical auto-rinse tests. Turn the flag
off before any non-test deployment.

`test/startup_consumption_test.cpp` runs the production fixture and journal with
fake flash/marker storage, checking clock/identity gating, one-time generation,
every-byte interruption, completion-marker failure, disable/re-enable, next-batch
retest and preservation of existing data when capacity is full.
