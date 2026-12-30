# LCD consumption profile

The production firmware defaults to `godrej_lcd` on every device without a saved
profile, including devices upgraded from the counter-only firmware. Selecting
`godrej_counters` and rebooting retains the existing counter/status polling,
automatic rinse, heartbeat, diagnostic and counter publishing behavior.
The diagnostic/probe build environments explicitly retain their existing UART flow.

## BLE configuration

Enable TX notifications, send `MAINTENANCE_ON`, and wait for each acknowledgement:

```
SET_DEVICE_PROFILE:godrej_lcd
SET_LCD_AUTO_RINSE:1
SET_LCD_POLL_INTERVAL:1000
READ_ALL
REBOOT
```

Select `godrej_counters` to return to counters. Auto-rinse accepts `0` (disabled)
or `1` (enabled). The current test-machine build defaults to enabled. Poll interval is integer milliseconds, 100 through 3600000;
the default is 1000. All three settings are saved and applied on reboot.
Disconnecting without reboot keeps the running profile/settings unchanged.
`READ_ALL` includes one saved value for `deviceProfile`, `lcdAutoRinse`, and
`lcdPollIntervalMs`, plus top-level `readyToPushCount`. Android reboots after saving
and reads settings after reconnecting; no duplicate active values or reboot flags
are returned. The detailed `lcd` object is not included in `READ_ALL`. `GET` includes
LCD queue status; counters and UART diagnostics are disabled in LCD mode.
Heartbeat is enabled at the counter-profile interval, pausing for consumption delivery.
`READ_COUNTER_ONCE` is rejected in the LCD profile.

## UART collection

A dedicated task uses UART1 RX13/TX14, 9600 baud 8N1. It sends
`*1,R,r,1,1,71\r`: XOR every byte through the final comma, add decimal 90,
append the hexadecimal result and carriage return, as in the existing protocol.
There are no counter or machine-status requests in this profile. MQTT heartbeat
uses the counter-profile interval and pauses while consumption awaits acknowledgement.
Wi-Fi/SIM, registration and server configuration exchanges remain shared.

Responses must start with `*1R,2,`, contain two LCD text fields, have a valid
checksum, and terminate with CR/LF. Spaces and case are retained for checksum
validation; text matching is case-insensitive. Both `FLAVOUR` and `FLAVOR` are
accepted. Invalid frames, command echoes and timeouts never complete consumption.
A request waits up to five seconds for a response; requests cannot overlap.
The configured interval is a minimum start-to-start interval, not a guarantee
of one-second responses from an unresponsive machine.

The first valid `PROCESSING` response with a positive numeric flavour creates a
persistent record with `ButtonNo` and `PushState=0`. Repeated processing responses,
including a different flavour without an intervening non-processing response,
do not create another record. Any valid non-processing response marks that
record `PushState=1`. Idle responses without a pending event create nothing.
Maintenance pauses LCD commands and automatic rinse, while retaining the queue.

When LCD auto-rinse is enabled, `PRESS RINSE KEY` or `RINSE REQUIRED`
sends `*1,D,w,1,100,5E\r`. A continuously displayed prompt cannot retrigger it;
a different valid display rearms the latch, and five minutes must pass between
attempts. Reads pause three seconds after a rinse attempt. A UART write is not
confirmation of physical rinse completion. Latch/cooldown reset on reboot.
The same saved switch also enables/disables automatic rinse in `godrej_counters`,
where the trigger remains validated machine status level 1/code 24. The legacy
`SET_LCD_AUTO_RINSE` / `lcdAutoRinse` names are kept for Android compatibility.
Reboot after saving. The counter polling, parsing, publishing, latching and
cooldown behavior is otherwise unchanged.

Code defaults are `DEFAULT_DEVICE_PROFILE`, `DEFAULT_LCD_AUTO_RINSE`, and
`DEFAULT_LCD_POLL_INTERVAL_MS` in `src/config.h`. Saved NVS values take precedence,
including a previously saved auto-rinse value of `0`. Use BLE to update that saved
value if needed; rebuilding the firmware only changes defaults for absent settings.
Set `DEFAULT_LCD_AUTO_RINSE=false` for builds intended for other machines.

## Persistence and timestamps

The local MachineStatus queue is a versioned binary journal at
`/godrej-consumption.log` on LittleFS in the
existing 1.375 MiB filesystem partition. The partition layout is unchanged. Its
default admission limit is **2000 unacknowledged records**, including pending
events; change `MAX_CONSUMPTION_RECORDS` in `src/config.h` and rebuild to adjust it.
Lowering the limit preserves all existing records and blocks new ones until the
count falls below the new limit. Physical free space remains a separate limit;
raising the constant does not create more flash storage.

There are no repeated JSON field names in ordinary queued events. Numeric fields
use fixed little-endian positions; variable strings use explicit lengths rather
than comma separators, so commas/quotes in identity fields need no CSV escaping.
Each frame has a version, operation type, stable local ID, length and checksum.
A typical compacted record with a nine-character UniqueCode occupies 73 bytes
(24-byte frame header + 40 fixed bytes + identity). Two thousand such records
occupy about 146 KB in a compacted journal, excluding filesystem metadata and the
frozen in-flight payload. A small RAM index uses approximately 32 KB at 2000
records; full records are read individually, not all loaded into RAM.

Each state transition appends and flushes a frame, then verifies it before
continuing. Acknowledgements append deletion tombstones. Compaction copies only
live records to a temporary snapshot, verifies it and atomically renames it over
the old journal. It reserves room for both files plus a 128 KiB filesystem margin.
An incomplete final append is recovered from its valid prefix on startup;
complete checksum-invalid frames are preserved and stop processing for inspection.
The mount code formats only an entirely erased partition, never an unreadable
populated partition. Do not use filesystem upload/format/Erase All while queued
events must be preserved.

Existing NVS JSON queues are migrated automatically using stable IDs so interrupted
migration can resume without duplication. The old blob is removed only after
all records and the migration-complete marker have been saved. Do not downgrade
to the older NVS-only firmware after migration: it cannot read the filesystem queue.

Existing records are never evicted to make space. Full storage refuses new cycles
and reports `queueFull`; storage errors stop the LCD collector/publisher and report
`storageHealthy=false`. `journalBytes` reports the append-log size, including obsolete
frames awaiting compaction. Polling cannot recover entire drink cycles that happen
between observations, while paused, powered off, or after the queue is full.

On reboot, unfinished records become ready. Processing is suppressed until a
valid non-processing display is seen, preventing the recovered cycle from being
counted again. That suppression survives further reboots.

`StatusDateTime` is the processing-start time in the configured local timezone,
formatted `YYYY-MM-DD hh:mm:ss AM/PM`. If the clock is initially unsynchronized,
the record is kept and publishing waits; synchronization during the same boot
recovers the start time using elapsed uptime. If power fails before this recovery,
the original start time is unknowable: that record stays persisted and blocked,
reported by `timestampBlockedRecords`. No invented timestamp is sent. Later
timestamped records can still publish. There is currently no manual timestamp
repair command. Uptime-based recovery assumes synchronization within one millis
wrap (about 49 days).

Queued records survive profile changes, application updates, connection/provisioning
resets and the BLE settings factory reset. Erase All or a filesystem upload/format
erases the queue. Use the application-only firmware update to also retain identity
and network settings; no filesystem upload is required for this upgrade. Previously identified events are not silently
reattributed if UniqueCode changes: restore the original identity to deliver them.

## MQTT delivery

After network and MQTT connectivity and subscription setup, send one ready,
timestamped event at a time to `godrej/sendstatus/<UniqueCode>`. There is no separate
internet probe: an established broker connection confirms reachability.

Payload fields are `MachineId`, `UniqueCode`, `ErrorLevel="0"`, `ErrorNo="1"`,
`ErrorName="Employee Beverage Info"`, `StatusDateTime`, `RequestType="Status"`,
`ButtonNo`, and blank `EmployeeCode`, `EmployeeName`, `CardNo`, `FacilityCode`,
`IssueType` and a stable per-record `RequestId`. The full JSON wire payload is frozen in the selected record before
its first send; retries and reboots reuse that exact payload, including the
timestamp. Other unsent records remain compact binary data until selected.
JSON remains the MQTT format without being the general queue format.

On `godrej/getinfo/<UniqueCode>`, a Status acknowledgement with string
`ErrorCode="00"` and the matching `RequestId` deletes the successfully sent in-flight consumption record, including the server's
"Skip Duplicate" success. Error text and pipe-separated values are ignored.
Other error codes, malformed replies and missing acknowledgements do not delete
anything. Registration responses continue to use the existing provisioning parser.

Retry waits are 10, 20, 40, then 60 seconds indefinitely, including local publish
failures. Offline/maintenance pauses attempts. Reconnection resets the schedule
and immediately retries the oldest eligible event after subscriptions are restored.

The updated stored procedure returns `ErrorCode="HB"` for heartbeat, which never
deletes consumption. The updated MQTT service forwards optional RequestId to SQL
and preserves legacy replies when no ID is supplied. See
[heartbeat and acknowledgement isolation](lcd-heartbeat-acknowledgements.md) for
the procedure/service rollout and per-record acknowledgement matching.

## Validation

`lcd_policy.h` contains compile-time regression checks for request checksums,
duplicate suppression, invalid-response gating, completion/reboot gating, retry
backoff and opt-in rinse/cooldown decisions. These run during firmware compilation.

Hardware acceptance still needs: flavour 1/12 with repeated processing, missed
Enjoy Drink followed by Ready, invalid checksum/echo/timeout, offline collection,
successful/error/duplicate acknowledgements, retry timing, power cuts during each
queue transition, unsynchronized-clock recovery, maintenance, queue full/storage
failure, both rinse settings, and switching back to the counter profile.

`test/consumption_queue_test.cpp` exercises the production portable journal against
an injected filesystem: 2000 records, draining/compaction, lower configured limits,
exact frozen payload/timestamp round trips, every byte boundary of interrupted
create/update/delete frames, compaction/rename failures, corruption preservation,
resumable ID-based import and persistent reboot suppression. Compile with C++11:

```
c++ -std=c++11 test/consumption_queue_test.cpp src/consumption_queue.cpp -o queue_test
```

Run the resulting executable. These tests exercise actual queue code, but mocked
storage cannot replace physical ESP32 power-cut testing or flash-wear validation.
