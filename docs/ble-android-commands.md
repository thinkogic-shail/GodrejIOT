# Android BLE command contract

The production default is now `godrej_lcd`. See [LCD consumption](lcd-consumption.md)
for `SET_DEVICE_PROFILE`, `SET_LCD_AUTO_RINSE`, `SET_LCD_POLL_INTERVAL`, queue state,
and LCD-specific behavior. LCD mode disables counter/status UART reads and counter
publications. Both profiles send heartbeat at the configured interval; LCD pauses
heartbeat while consumption delivery awaits acknowledgement. See
[acknowledgement isolation](lcd-heartbeat-acknowledgements.md).

Removed duplicate aliases GET_SETTINGS and BYE. Use READ_ALL and DISCONNECT.
SET_NETWORK is unsupported: use SET_MODE and SET_WIFI/SET_SIM.
Vending UART is fixed at RX13/TX14 and has no BLE configuration commands.

Commands with no arguments:
GET, READ_ALL, GET_TIME, GET_TIMEZONE, READ_COUNTER_ONCE, MAINTENANCE_ON, REBOOT, DISCONNECT, RESET.
Also supported: GET_LCD_AUTO_RINSE, GET_DEVICE_PROFILE, GET_PENDING_IOT_COUNT.
GET reads runtime status; READ_ALL reads saved settings.

## Profile, auto-rinse and pending consumption

| Action | Command |
| --- | --- |
| Get auto-rinse (both profiles) | `GET_LCD_AUTO_RINSE` |
| Enable auto-rinse (both profiles) | `SET_LCD_AUTO_RINSE:1` |
| Disable auto-rinse (both profiles) | `SET_LCD_AUTO_RINSE:0` |
| Get device profile | `GET_DEVICE_PROFILE` |
| Select counters | `SET_DEVICE_PROFILE:godrej_counters` |
| Select LCD commands | `SET_DEVICE_PROFILE:godrej_lcd` |
| Get unacknowledged consumption count | `GET_PENDING_IOT_COUNT` |

Subscribe to TX notifications first. The three getters do not require maintenance
and do not pause collection, publish, remove records, or change settings. Their
responses are built on the session-scoped notification worker. Setters require
`MAINTENANCE_ON`; successful setters return `{"ok":true,"msg":"Saved; reboot to apply"}`.
Send `REBOOT` to apply. Invalid values or storage errors return `ok:false`.

Example auto-rinse response:

```json
{"lcdAutoRinse":true}
```

`lcdAutoRinse` is the shared saved auto-rinse setting for both profiles. The legacy
command and JSON names are retained for Android compatibility. Reboot after saving
to apply it. LCD mode detects rinse keywords; counters mode detects validated
machine status level 1/code 24. Disabled means neither profile sends automatic
rinse commands. Existing latching, cooldown and maintenance protections remain.

Example profile response:

```json
{"deviceProfile":"godrej_lcd"}
```

Reboot after saving a profile and read settings again after reconnecting.
These GET responses return only their value, without `ok`. SET responses retain
`ok` and `msg` for success/failure handling.

Example count response (illustrative):

```json
{"readyToPushCount":11}
```

`readyToPushCount` counts completed/recovered, unacknowledged events. It includes
an event awaiting acknowledgement but excludes unfinished dispensing. These events
may still be waiting for connectivity or clock synchronization. Counts are a live
snapshot. In counters mode or when storage is unhealthy, the response is exactly
`{"readyToPushCount":null}`; Android should show unavailable rather than zero.
No `ok`, error message or additional queue fields are included in this response.

### One request for all three controls

Android can use `READ_ALL` instead of sending the three dedicated GET commands.
It retains existing settings fields and additionally exposes:

```json
{
  "deviceProfile": "godrej_lcd",
  "lcdAutoRinse": true,
  "lcdPollIntervalMs": 1000,
  "readyToPushCount": 11
}
```

This is a subset of the full response. `readyToPushCount` is a top-level field,
with the same value as `GET_PENDING_IOT_COUNT`. It is null in counters mode or
when storage is unhealthy. Profile and auto-rinse report one saved value each;
Android must reboot after successful configuration writes. There are no active/saved
pairs, reboot-required flags or detailed `lcd` section in `READ_ALL`. The existing
`GET` command retains LCD diagnostic information.
`READ_ALL` requires TX notification setup but no maintenance. It is built on the
notification worker, preserving the existing session-scoped response fragmentation.
Use it on screen load/manual refresh, and after saving settings or reconnecting
following reboot. Continue to use the individual SET commands to make changes.

READ_ALL also includes runtime `diagnosticsEnabled` as a JSON boolean (true/false).
It reflects DIAGNOSTICS_ON/OFF immediately and is true after every reboot.
READ_ALL also includes top-level `timezone`, `utcOffsetMinutes`, `timeSynced`,
`epoch` (UTC seconds), and `dateTime` (ISO date/time with signed offset), using
the same field names and types as GET_TIME. Before clock synchronization,
`timeSynced` is false and `epoch` and `dateTime` are null. These clock fields
are live values and remain readable during maintenance; no reboot is needed
after SET_TIMEZONE to see the updated timezone in READ_ALL.

## Compact grouped GET status

GET returns network, time, device, telemetry and machine groups. It contains no
schemaVersion, repeated interval/configuration fields or legacy intervals.
Android clients should use the paths in this example; READ_ALL, GET_TIME and
GET_TIMEZONE retain their existing formats.

```json
{
  "network": {
    "activeMode": "WIFI",
    "state": "paused_for_maintenance",
    "connected": null,
    "internetStatus": "not_checked_during_maintenance",
    "mqttConnected": null,
    "lastKnownInternetStatus": "available",
    "lastCheckedAtUptimeMs": 17000
  },
  "time": {"synced": true, "timezone": "+05:30", "dateTime": "2026-11-27T20:53:38+05:30"},
  "device": {"maintenanceMode": true, "provisioned": true},
  "telemetry": {
    "publishingState": "paused_for_maintenance",
    "diagnostics": {"enabled": true, "intervalMs": 60000},
    "counters": {"intervalMs": 60000},
    "heartbeat": {"intervalMs": 20000}
  },
  "machine": {"MachineId": 1648, "MachineName": "IOT 123", "CompanyName": "Akasa Coworking, Delhi", "LocationName": "Sector-62 Gurugram"}
}
```

MAINTENANCE_ON deliberately disconnects networking/MQTT. Connection flags
are null while paused: current connectivity is not being checked. The last live
internet observation is shown as lastKnownInternetStatus with its sample time
in lastCheckedAtUptimeMs (milliseconds since boot), not as a current result.
If no observation exists, the status is not_checked and its timestamp is null. Read GET without
first entering maintenance to inspect live connectivity; DISCONNECT ends
maintenance. `activeMode` indicates the selected runtime mode even while paused.
For the mobile app, connect and enable TX notifications, then send GET before
MAINTENANCE_ON when opening live network diagnostics. Enter maintenance only
for configuration or maintenance operations. An app that sends MAINTENANCE_ON
on every connection can display paused/cached diagnostics only; disconnect and
reconnect without that command to observe connection retries.
In connected Wi-Fi mode, network.ipAddress is included. In SIM mode,
network.cellular includes state, simState, registrationState and signalQuality
(0-31; 99 unknown). SIM states and registration are readable text, not duplicate
numeric codes. Cellular measurements are cached and may predate maintenance.

Internet status is available when MQTT is connected, network_disconnected when
no link is connected, not_checked_during_maintenance while paused, or not_verified when
a link exists but MQTT does not. The last case cannot distinguish internet,
broker and authentication failures. GET performs no separate internet probe.
No connection or IP details are obtained through blocking network calls on GET.

All intervals are milliseconds. Counters still require valid machine responses;
heartbeat does not. Publishing state is active, waiting_for_mqtt or
paused_for_maintenance. A null dateTime with synced false means the clock is not
yet synchronized. Complete clock epoch/offset details remain in GET_TIME.

Configuration syntax (literal pipe separators):
```
SET_UNIQUE_CODE:UNIQUE_CODE
SET_MODE:WIFI
SET_MODE:SIM
SET_WIFI:SSID|PASSWORD
SET_MQTT:HOST|PORT|USERNAME|PASSWORD
SET_SIM:APN|USERNAME|PASSWORD|PIN
UPDATE_ALL:UNIQUE_CODE|MODE|SSID|WIFI_PASSWORD|MQTT_HOST|MQTT_PORT|MQTT_USERNAME|MQTT_PASSWORD
```

Send MAINTENANCE_ON after connection setup and before configuration or RESET.
Wait for each command's JSON acknowledgement. DISCONNECT ends maintenance when
BLE disconnects; link loss also clears maintenance and resumes automatic operation.
REBOOT applies saved settings; disconnect resumes the previous runtime settings
until reboot. There is no MAINTENANCE_OFF command and no Android polling required.

SIM fields are optional; send all four fields with exactly three separators.
Empty fields clear saved values. READ_ALL includes simApn,
simCredentialsConfigured (username present), and simPinConfigured, without SIM
password/PIN values. Android should serialize one command from the whole SIM form.
Reject pipe delimiters inside SIM fields; PIN is empty or 4-8 digits.

UPDATE_ALL retains the existing eight-field format. It excludes SIM settings and
still requires SSID in SIM mode. Prefer individual commands for SIM configuration.

Subscribe to TX notifications before commands. READ_COUNTER_ONCE returns queued
or busy, then counter_read_finished. On completion, long-read characteristic
6E400004-B5A3-F393-E0A9-E50E24DCCA9E for JSON status/bytes/valid and, on success,
omittedSlot13 plus temporary/permanent arrays. Read 0005 for raw bytes. Arrays
have 15 entries: beverage slots 1-14 (14 hot water), then totals. A transport
complete frame may still have valid=false; validate that flag in Android.

BLE service: 6E400001-B5A3-F393-E0A9-E50E24DCCA9E.
Write: 6E400002-B5A3-F393-E0A9-E50E24DCCA9E.
Notify: 6E400003-B5A3-F393-E0A9-E50E24DCCA9E.
All text responses are queued and fragmented to the negotiated MTU minus 3 bytes,
with 20-byte fallback and 512-byte cap. Fragments preserve UTF-8 character boundaries,
are paced 20 ms apart and sent as raw text without extra envelopes or separators.
Android accumulates fragments until a complete JSON object is parsed. Do not cancel
the application timeout on the first fragment. Clear partial buffers on disconnect
and new sessions. A single worker serializes whole responses so frames cannot
interleave. Old-session queued responses are discarded; failed fragment delivery
or queue exhaustion disconnects the link for a clean retry. No field renaming needed.

## BLE connection recovery and Android flow

Firmware checks disconnected advertising every 2 seconds and retries if stopped.
One technician connection is accepted. Setup must enable TX notifications and
send a nonempty command within 30 seconds. Commands before notification
subscription are ignored. Established sessions have no inactivity timeout and
need no heartbeat/polling. Release/reboot disables advertising recovery.
Disconnect callbacks and the disconnected recovery check clear maintenance.
Main-loop recovery resumes UART polling, Wi-Fi/cellular and MQTT using the current
runtime configuration. Saved settings take effect on reboot. Cellular resume
re-enables connection attempts without reinitializing UART or reloading SIM secrets.
Timeout boundary and millis rollover checks run at compile time.

Android flow:
1. Connect button scans and shows nearby devices; selection connects BLE.
2. Discover services, negotiate adequate MTU, enable TX notifications and write
   CCCD. Wait for each successful callback through a serialized GATT operation queue.
3. Send MAINTENANCE_ON and wait for its JSON ack before displaying Ready or
   enabling maintenance actions. No periodic GET/READ_ALL is required.
4. Read/update settings and counters only on user action, one command at a time.
5. Disconnect button sends DISCONNECT and always disconnects/closes BluetoothGatt
   after callback or bounded timeout. Cancel queued operations and clear stale refs.
6. Connection/setup/command failures clean up GATT similarly before retrying.
7. Lost link/app termination clears firmware maintenance once BLE detects link loss.
   If Android keeps a live connection open, firmware cannot infer abandonment;
   Android must close on exit/error. Established idle sessions are intentionally kept.
8. To apply saved configuration, send REBOOT and treat disconnection as expected.

Typical command-ack timeout: 5 seconds. Counter completion timeout: about 10 seconds.
A write callback alone is not the firmware acknowledgement. On a lost maintenance
ack, close/disconnect to let firmware clear the mode before retrying. There is no
need to add SET_NETWORK, GET_SETTINGS, BYE or UART configuration commands.

## MQTT diagnostics control

Send `DIAGNOSTICS_ON` or `DIAGNOSTICS_OFF` after subscribing to TX notifications.
These commands do not require maintenance mode and change runtime state immediately.
Acknowledgement includes `ok`, `msg`, and `intervalMs` (default 60000).
Diagnostics default to enabled after reboot. Disconnect BLE to resume MQTT if
maintenance mode was enabled; diagnostics remain enabled across BLE disconnect.
Subscribe to `godrej/diagnostics/<UniqueCode>` to receive the latest UART capture
each interval. Publishing does not change UART polling frequency.

## Reconnect to IoT

Android label: Reconnect to IoT. BLE command: RECONNECT_IOT (no parameters).
Requires maintenance mode and a saved nonempty UniqueCode. Invalidates/removes
only cached machine provisioning fields and clears their RAM snapshot. UniqueCode,
Wi-Fi, SIM, MQTT, network mode and schema are preserved. Cleanup failure returns
ok=false without scheduling a reboot; provisioning may already be invalidated.
Success response:
```
{"ok":true,"msg":"IoT reconnect scheduled. Rebooting"}
```
Restart is deferred to the main loop by 500 ms so the write callback returns and
the notification worker can send the acknowledgement. Android should show
Reconnecting, clear its BLE session on the expected disconnect, and avoid treating
that disconnect as an error. After reboot and MQTT connection, the normal startup
path subscribes to godrej/getinfo/<UniqueCode> and sends
{"MachineId":0,"UniqueCode":"TK100","RequestType":"Info-IOT"}
on godrej/sendinfo/<UniqueCode>. It saves a valid server response as usual.
The BLE success means cleanup/restart was scheduled, not that server registration
already completed. Existing server-response retry behavior is unchanged. A normal
REBOOT preserves cached machine information and does not force this refresh.

## Device clock and timezone

- `GET_TIME` returns `ok`, `timeSynced`, `epoch` (UTC seconds), `dateTime`
  (ISO date/time with signed offset), `timezone`, and `utcOffsetMinutes`.
  Before network clock synchronization, `timeSynced` is false and `epoch` and
  `dateTime` are null. No fabricated device date/time is returned.
- `GET_TIMEZONE` returns `ok`, `timezone`, and `utcOffsetMinutes`.
- `SET_TIMEZONE:+05:30` requires MAINTENANCE_ON. Accepts exactly a signed
  `HH:MM` offset from -12:00 through +14:00, with minutes 00-59. The offset is
  saved in NVS and applied immediately, without changing UTC clock time.
  Default is +05:30. Offsets are fixed; automatic daylight saving is not supported.

Example GET_TIME response:
```json
{"ok":true,"timezone":"+05:30","utcOffsetMinutes":330,"timeSynced":true,"epoch":1795732200,"dateTime":"2026-11-27T04:00:00+05:30"}
```

Wi-Fi SSID/password spaces are preserved exactly in SET_WIFI and UPDATE_ALL.
SSID must contain 1-32 bytes; password can contain 0-64 bytes. An empty password
supports an open access point. Use REBOOT after saving network settings; the
existing disconnect/resume behavior continues using the previous runtime settings.
Saved Wi-Fi, network mode, and MQTT values now load correctly after reboot.
Compiled defaults apply only when the corresponding saved settings are absent.

## Cellular diagnostics

Use GET without MAINTENANCE_ON to inspect connectivity. In SIM mode,
network.cellular.state identifies the modem stage or failure (for example,
modem_not_responding, sim_missing_or_error, registering, registration_denied,
attach_failed, data_activation_failed, connected or maintenance). simState and
registrationState distinguish a ready/locked/missing SIM from home/roaming/
searching/denied registration. signalQuality is CSQ RSSI (0-31; 99 unknown).
These are cached snapshots refreshed by cellular attempts about every 15 seconds.
Network connected confirms packet data; network.mqttConnected confirms the broker.
Configure the operator APN with SET_SIM, select SET_MODE:SIM and REBOOT. A saved
UniqueCode is required before MQTT starts.

### Device acceptance checks

1. Save different Wi-Fi credentials in maintenance, REBOOT, verify READ_ALL and
   connection to that access point. Repeat after a power cycle and with a password
   containing leading/trailing spaces. Check MQTT connection and server receipt.
2. Save SIM mode and the operator APN, REBOOT, and use GET to observe SIM ready,
   home/roaming registration, signal quality, data connected and MQTT connected.
   Verify the server receives telemetry. Test absent SIM and PIN-locked SIM
   separately; never repeatedly submit an incorrect PIN.
3. Before clock synchronization, GET_TIME must return null time. After sync,
   compare GET_TIME against UTC. Set +00:00, +05:30, -03:30, -12:00, +14:00;
   verify local time changes while UTC epoch progresses normally. Reboot and
   verify persistence. Reject +14:01, -12:01, +05:60 and malformed strings.
4. Disconnect BLE after maintenance and verify networking resumes. Test Wi-Fi
   and cellular independently, including connection recovery after signal loss.

## Periodic MQTT heartbeat

`godrej/sendstatus/<UniqueCode>` publishes the original fixed-value heartbeat
once after MQTT connects, then at MQTTPushInterval (20000 ms for the reported
configuration). The same payload builder handles initial and recurring messages,
so there are no separate machine-status messages on this topic.

Each heartbeat uses the saved MachineId and UniqueCode, current device timestamp
in ISO 8601 `YYYY-MM-DDTHH:MM:SS` format (for example,
`2026-11-27T20:29:42`), accepted by SQL Server DATETIME without locale-dependent
day/month parsing, ErrorLevel "04", ErrorNo "01", ErrorName
"BOOT_HEARTBEAT", RequestType "Status", ButtonNo "0", and empty employee/card/
facility/issue fields. The historical BOOT_HEARTBEAT name is retained for payload
compatibility even on recurring heartbeats. The timestamp is null until synchronized.
It does not include MachineStatusValid, StatusSource or MACHINE_STATUS_UNAVAILABLE.
Heartbeat publishing does not require a valid vending-machine UART response;
the fixed 04/01 values are the requested heartbeat codes and do not assert machine health.
Machine communication errors remain in diagnostics.

Diagnostics are enabled on reboot and rate-limited to once per 60000 ms on
`godrej/diagnostics/<UniqueCode>`; DIAGNOSTICS_OFF pauses them until enabled again
or rebooted. The first available capture may publish immediately after connecting.
Both heartbeat and diagnostics require MQTT and are paused by maintenance.
Actual delivery depends on connectivity and broker availability.

Heartbeat StatusDateTime retains the configured device local time. It has no UTC
suffix or offset because the receiving stored procedure takes DATETIME, not
DATETIMEOFFSET. Timezone remains available through BLE GET/GET_TIMEZONE.
The ISO format applies to both initial and recurring heartbeats. When the clock
is not synchronized, StatusDateTime remains JSON null; the consumer should bind
it as SQL NULL rather than the text "null" or an empty string.

## GET execution and timeout tracing

GET is queued by the GATT write callback. Its grouped response is built on the
notification worker (8192-byte stack), then fragmented through the existing
session-scoped notification queue. Configuration/storage/clock/JSON work does
not run on the NimBLE host callback. IP address is cached by the main task;
GET performs no Wi-Fi or modem/socket calls. Disconnects discard old-session work.
Command syntax and compact grouped response are retained by this execution change.

Serial traces identify receipt/queueing, worker start, machine info/configuration,
network snapshot, clock, serialized byte count/build duration/remaining stack,
and first-notification size and send result. Trace a GET after READ_ALL on the
same device; zero notifications with a missing later trace identifies the build
stage that needs investigation. A successful build does not confirm device BLE
latency; verify on hardware with the Android four-second command timeout.
