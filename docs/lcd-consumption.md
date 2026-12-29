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
`READ_ALL` includes saved `deviceProfile`, running `activeDeviceProfile`, saved
`lcdAutoRinse`, saved `lcdPollIntervalMs`, and a running `lcd` status object.
Its `autoRinse` and `pollIntervalMs` report active settings. `GET` also includes
LCD queue status and reports counters, heartbeat and diagnostics disabled in LCD mode.
`READ_COUNTER_ONCE` is rejected in the LCD profile.

## UART collection

A dedicated task uses UART1 RX13/TX14, 9600 baud 8N1. It sends
`*1,R,r,1,1,71\r`: XOR every byte through the final comma, add decimal 90,
append the hexadecimal result and carriage return, as in the existing protocol.
There are no counter or machine-status requests and no MQTT heartbeat in this
profile. Wi-Fi/SIM, registration and server configuration exchanges remain shared.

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
This setting does not alter the original counter profile's rinse policy.

Code defaults are `DEFAULT_DEVICE_PROFILE`, `DEFAULT_LCD_AUTO_RINSE`, and
`DEFAULT_LCD_POLL_INTERVAL_MS` in `src/config.h`. Saved NVS values take precedence,
including a previously saved auto-rinse value of `0`. Use BLE to update that saved
value if needed; rebuilding the firmware only changes defaults for absent settings.
Set `DEFAULT_LCD_AUTO_RINSE=false` for builds intended for other machines.

## Persistence and timestamps

The local MachineStatus queue is a JSON blob in the NVS namespace
`machine_status`. Each update is committed before progressing to the next state.
It holds up to **32 unacknowledged records**, including pending events. Existing
records are never evicted to make space. Full storage refuses new cycles and
reports `queueFull`; storage errors stop the LCD collector/publisher and report
`storageHealthy=false`. Capacity therefore needs verification against the expected
offline duration. Polling cannot recover entire drink cycles that happen between
observations, while paused, powered off, or after the queue is full.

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

Queued records survive profile changes and connection/provisioning resets. The
separate queue namespace also survives the BLE settings factory reset; an erase-all
or factory firmware image erases it. Previously identified events are not silently
reattributed if UniqueCode changes: restore the original identity to deliver them.

## MQTT delivery

After network and MQTT connectivity and subscription setup, send one ready,
timestamped event at a time to `godrej/sendstatus/<UniqueCode>`. There is no separate
internet probe: an established broker connection confirms reachability.

Payload fields are `MachineId`, `UniqueCode`, `ErrorLevel="0"`, `ErrorNo="1"`,
`ErrorName="Employee Beverage Info"`, `StatusDateTime`, `RequestType="Status"`,
`ButtonNo`, and blank `EmployeeCode`, `EmployeeName`, `CardNo`, `FacilityCode`,
`IssueType`. The full payload is persisted before its first send; retries and
reboots reuse that exact payload, including the timestamp.

On `godrej/getinfo/<UniqueCode>`, a Status acknowledgement with string
`ErrorCode="00"` deletes the in-flight record, including the server's
"Skip Duplicate" success. Error text and pipe-separated values are ignored.
Other error codes, malformed replies and missing acknowledgements do not delete
anything. Registration responses continue to use the existing provisioning parser.

Retry waits are 10, 20, 40, then 60 seconds indefinitely, including local publish
failures. Offline/maintenance pauses attempts. Reconnection resets the schedule
and immediately retries the oldest eligible event after subscriptions are restored.

**Acknowledgement limitation:** the current response has no unique event identifier.
One in-flight event avoids parallel ambiguity, but cannot distinguish a delayed
duplicate/retained success for an earlier event from a success for the next one.
The server should publish non-retained replies and ideally echo a unique event ID
before this can provide reliable acknowledgement correlation under all conditions.

## Validation

`lcd_policy.h` contains compile-time regression checks for request checksums,
duplicate suppression, invalid-response gating, completion/reboot gating, retry
backoff and opt-in rinse/cooldown decisions. These run during firmware compilation.

Hardware acceptance still needs: flavour 1/12 with repeated processing, missed
Enjoy Drink followed by Ready, invalid checksum/echo/timeout, offline collection,
successful/error/duplicate acknowledgements, retry timing, power cuts during each
queue transition, unsynchronized-clock recovery, maintenance, queue full/storage
failure, both rinse settings, and switching back to the counter profile.
