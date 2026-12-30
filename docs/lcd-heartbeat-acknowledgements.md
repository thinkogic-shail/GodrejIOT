# LCD heartbeat and consumption acknowledgement isolation

Both profiles use the same heartbeat builder and MQTTPushInterval (5000 ms
default). LCD consumption delivery takes priority over a due heartbeat. Both
messages use `godrej/sendstatus/<UniqueCode>` and `RequestType: "Status"`.
Heartbeat keeps 04/01, BOOT_HEARTBEAT and ButtonNo 0. Its intended Machine Ready
reset/update behavior is unchanged. Consumption keeps 0/1, its beverage button,
and the original processing-start timestamp in AM/PM format.

## Stable consumption identity

Each consumption publication includes RequestId, derived from the record's
persisted boot nonce, local record ID and original UTC timestamp. Example:

```json
{
  "MachineId": 355,
  "UniqueCode": "PH1-5C-02",
  "ErrorLevel": "0",
  "ErrorNo": "1",
  "ErrorName": "Employee Beverage Info",
  "StatusDateTime": "2026-12-29 08:34:03 PM",
  "RequestType": "Status",
  "ButtonNo": "2",
  "EmployeeCode": "",
  "EmployeeName": "",
  "CardNo": "",
  "FacilityCode": "",
  "IssueType": "",
  "RequestId": "lcd-consumption:0000000000001234:0000000000000001:000000006B33CBE3"
}
```

The payload and ID are persisted before sending. Retries/reboots reuse that
identity. Old frozen payloads gain the field once; timestamps and business fields
are preserved. A conflicting frozen ID stops publishing for inspection rather
than changing event identity. Binary journal format and the 2000-record limit
are unchanged. Heartbeats need no RequestId.

## Optional service and procedure handling

The service accepts omitted/null IDs. Missing, empty and whitespace values omit
the SQL parameter. Nonempty IDs are trimmed and passed as NVARCHAR(100); longer
values are rejected without silent truncation. Other procedure calls are unchanged.

`sql/GetMachineStatusData.sql` adds a final optional @RequestId parameter, default
NULL. Blank IDs normalize to NULL. Every acknowledgement result, including errors,
echoes RequestId. Existing transaction/reset behavior, settings pipes and HB code
remain. Numeric validation rejection now correctly returns 01 instead of 00.
No transaction-table schema change is needed; SQL duplicate-insert handling remains.

The service forwards the SQL-returned ID and omits a NULL/blank RequestId column
from JSON, preserving the old three-field reply for existing clients. It does not
fabricate an ID when an older procedure fails to echo one. Counter heartbeat and
other clients without IDs continue working. New firmware rejects an uncorrelated
consumption reply and retains the record for retry.

Successful consumption acknowledgement:

```json
[{"ErrorCode":"00","ErrorMessage":"Successfully Inserted Record.|20|2|25A033900101|1","RequestType":"Status","RequestId":"lcd-consumption:0000000000001234:0000000000000001:000000006B33CBE3"}]
```

Deletion requires a sent, in-flight event, Status/00, and its exact RequestId.
Delayed success for beverage A cannot delete beverage B. Matching duplicate-insert
success is accepted. Missing/wrong IDs, malformed replies, errors and unsolicited
success retain records. Known invalid-input/legacy skipped-heartbeat messages
cannot confirm consumption. Settings pipes are ignored for deletion.

Heartbeat acknowledgement normally has no ID:

```json
[{"ErrorCode":"HB","ErrorMessage":"Heartbeat processed.|20|2|25A033900101|1","RequestType":"Status"}]
```

HB is recognized in either profile and never deletes consumption, even with an ID.

## Scheduling, rollout and tests

Consumption is attempted first. After its first publish attempt, heartbeat pauses
through acknowledgement waiting and all retries, including local publish failure.
Retry waits remain 10/20/40/60 seconds indefinitely. Next ready events retain
priority; when delivery is idle, the next due heartbeat sends without catch-up
bursts. LCD polling/storage continue. Offline and maintenance behavior is unchanged.
READ_ALL remains simplified.

Deploy in this order:

1. Apply `sql/GetMachineStatusData.sql` to GodrejUATDB.
2. Deploy the updated adjacent GodrejMQTTService project.
3. Flash the application-only IoT firmware update.

Builds/tests do not execute SQL or deploy anything. The procedure remains compatible
with callers omitting the ID. New firmware retains records until the updated service
and procedure return matching IDs. Do not downgrade pending devices to firmware
that accepts uncorrelated Status/00 acknowledgements.

Tests cover the actual journal/policy, stable IDs, delayed/duplicate/missing-ID
rejection, HB isolation, retries and restart persistence. Service compatibility
tests cover optional input, typed SQL forwarding, length bounds, NULL result omission
and unchanged legacy replies. SQL tests parse syntax/AST only and check optional
NULL input, all four acknowledgement paths, validation rejection and HB code:

```
dotnet run --project test/sql_request_id_tests/SqlContractTests.csproj -- sql/GetMachineStatusData.sql
```

Hardware, live broker and deployed-procedure integration still need testing.
