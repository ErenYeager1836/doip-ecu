# Architecture

DoIPlane is split into two QNX processes with a narrow, explicit boundary:

```
                 Linux host / vehicle tester
                            │
               DoIP over TCP/UDP :13400
                            │
┌───────────────────────────▼──────────────────────────────┐
│ doipd  (QNX process, SCHED_FIFO 25)                      │
│                                                          │
│  poll() event loop                                       │
│   ├─ TCP listener + up to 4 active connections + 1 reserve socket
│   ├─ per-connection rx buffer (8 + 16384 bytes)          │
│   ├─ DoIP routing activation / alive check / ACK / NACK  │
│   └─ pending delayed-response poll every 5 ms            │
│                                                          │
│  uds_link_qnx.c: name_open("uds_ecu"), MsgSend()         │
└───────────────────────────┬──────────────────────────────┘
                            │ QNX native message (4104-byte request/reply)
┌───────────────────────────▼──────────────────────────────┐
│ uds_core  (QNX process, SCHED_FIFO 30)                   │
│                                                          │
│  name_attach("uds_ecu") → MsgReceive() / MsgReply()      │
│   ├─ uds_engine.c: pure C11 ISO 14229-1 state machine    │
│   ├─ CLOCK_MONOTONIC timer → SIGEV_PULSE every 100 ms    │
│   │    drives S3 timeout + SecurityAccess lockout expiry │
│   ├─ /dev/urandom seeds for SecurityAccess               │
│   └─ slog2 logging                                       │
└───────────────────────────▲──────────────────────────────┘
                            │ same native IPC protocol
                   diagctl (local target CLI)
```

## 1. Why two processes?

A diagnostic server has two very different jobs:

* `doipd` owns untrusted network input: TCP stream reassembly, malformed DoIP
  headers, concurrent sockets, timeouts. A bug here must not corrupt diagnostic
  state.
* `uds_core` owns the diagnostic state machine: sessions, security seeds and
  lockouts, DTCs, VIN/config, delayed routines.

Splitting them across QNX processes gives fault isolation and restartability
without a shared-memory protocol. `doipd` caches the connection ID returned by
`name_open("uds_ecu", 0)`. If `MsgSend` fails with `ESRCH`/`EBADF`, it closes the
connection ID, re-resolves `"uds_ecu"` through the QNX name service, and retries
the request. If `uds_core` is down, `doipd` answers a diagnostic message with
DoIP negative acknowledgement `0x8003` code `0x06` (target unreachable) and keeps
the TCP connection alive; once `uds_core` is restarted, the next request works on
the same TCP connection (proved by `tools/isolation_test.py`).

`diagctl` uses the exact same IPC messages, so local maintenance and remote
testers operate on one source of truth.

## 2. `doipd` design

* **Single-threaded `poll()` loop.** No locks, no per-connection threads, no
  priority inversion between connection handlers. Each iteration builds a
  `pollfd` array of the listener, UDP socket and open client sockets.
* **Buffers.** Per connection: `rx[8 + 16384]`; a frame larger than
  `DOIP_MAX_PAYLOAD = 16384` is rejected with generic NACK `0x02` and the socket
  closes. A single 16 KiB stack buffer builds outgoing frames, so no allocation
  happens on the data path (the one `malloc` is only for building a diagnostic
  response payload).
* **Connection slots.** `DOIP_MAX_CONNS = 4` active TCP_DATA sockets plus one
  reserve slot (`DOIP_MAX_SLOTS = 5`). ISO 13400-2 keeps a reserve socket so a
  5th tester receives routing activation response `0x01` ("all sockets active")
  rather than a TCP reset. Entity status reports `max_concurrent_sockets = 4`.
* **TCP stream handling.** Frames can arrive split across reads or coalesced in
  one segment; the loop consumes one complete frame at a time and `memmove`s the
  remainder. `TCP_NODELAY` is set on accepted sockets because the positive ACK
  (`0x8002`) and the diagnostic response (`0x8001`) are two short writes;
  without it, Nagle + delayed ACK adds ~40 ms per transaction (observed on the
  host simulator before the fix).
* **Delayed UDS responses.** When `uds_core` answers `UDS_IPC_PENDING`, the
  immediate payload (`7F SID 78`) is sent at once and the connection is marked
  pending with its tester address. The main loop then polls `uds_core` every
  5 ms (`UDS_CMD_POLL`). When the final response is ready it is sent as a second
  `0x8001` on the same socket. While pending, another request on that socket
  gets DoIP ACK + UDS NRC `0x21` (`busyRepeatRequest`) and does not disturb the
  pending operation. A 10 s safety timeout prevents a stuck pending entry from
  living forever.
* **Alive check.** Disabled by default (`--alive-interval-ms 0`). When enabled,
  each active route receives `0x0007` every interval; a matching `0x0008`
  clears the outstanding flag, otherwise the socket is closed after
  `--alive-timeout-ms` (default 2000 ms).
* **QNX scheduling.** On QNX only, `doipd` calls `sched_setscheduler(0,
  SCHED_FIFO, {25})` at startup. (The host simulator build compiles the same
  source with `-DDOIP_HOST_SIM` and skips QNX-only behavior through `#ifdef`.)

## 3. `uds_core` design

* **Channel setup.** `name_attach(NULL, "uds_ecu", 0)` creates the channel and
  registers the name. `MsgReceive` blocks for both messages and pulses.
* **Pulse timer.** A 100 ms periodic `CLOCK_MONOTONIC` timer is created with
  `SIGEV_PULSE_INIT(&sev, coid, 30, UDS_PULSE_TICK, 0)` and connected to the
  service channel with `ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0)`. On
  every pulse the loop calls `uds_engine_tick(&engine, now)`, which enforces:
  * S3 timeout: 5000 ms without a request while in extended/programming session
    → revert to default session, relock security;
  * SecurityAccess lockout: after 10 s, clear failed-attempt counter and lockout.
  Because ticks are pulses, these transitions happen even when no client sends
  anything.
* **IPC validation.** A received message must be exactly `sizeof(uds_ipc_req_t)`
  and carry magic `"UDS1"`; otherwise `UDS_IPC_ERROR` is returned. Request
  payload length is bounded by `UDS_IPC_MAX_DATA = 4096`.
* **Local maintenance.** `UDS_CMD_STATUS` returns a JSON snapshot (session,
  security level, DTC list, counters, VIN, config). `UDS_CMD_INJECT_DTC` and
  `UDS_CMD_CLEAR_DTC` let `diagctl` drive the same engine used by DoIP.
* **Priority.** `sched_setscheduler(0, SCHED_FIFO, {30})` is called after
  channel and timer setup. Note: `SIGEV_PULSE_PRIO_INHERIT` (-1) caused QNX 8
  `pidin` to display an effective priority of `10f` for the timer-driven thread;
  using the explicit priority 30 in `SIGEV_PULSE_INIT` keeps the thread at
  `30f` (`pidin -F "%N %p"` in the evidence).

## 4. Portable UDS engine (`uds_engine.c`)

No allocation, no OS calls, fixed-size state. All timing is passed in as
`uint64_t now_ms`; seed generation is a callback installed by the caller
(`/dev/urandom` on QNX, `/dev/urandom` or fallback in the host simulator).
An optional event callback reports state transitions (`session`,
`security_unlocked`, `security_lockout`, `s3_timeout`, `selftest_started`,
`selftest_finished`, `dtc_added`, `dtc_cleared`, ...) which `uds_core` logs via
`slog2`/stderr.

The engine distinguishes three outcomes from `uds_engine_process()`:

| Return | Meaning |
|---|---|
| `UDS_RESULT_FINAL` | `resp` holds the final positive or negative response (or is empty if impossible) |
| `UDS_RESULT_PENDING` | `resp` holds `7F SID 78`; a final response will come from `uds_engine_poll()` |
| `UDS_RESULT_NONE` | positive response suppressed by bit 7 of the subfunction; send nothing |

Pending state is part of the engine: one running routine at a time
(`pending_active`, `pending_routine`, `pending_due_ms`, `pending_suppress`).
`uds_engine_poll()` emits the final result once `now_ms >= pending_due_ms`,
honoring a suppressed positive response by returning zero bytes.

## 5. Private IPC protocol (`uds_ipc.h`)

```c
#define UDS_IPC_MAGIC      0x55445331u   /* "UDS1" */
#define UDS_IPC_MAX_DATA   4096u
#define UDS_IPC_SERVICE_NAME "uds_ecu"

typedef struct {
    uint32_t magic;
    uint32_t cmd;     /* REQUEST, POLL, STATUS, INJECT_DTC, CLEAR_DTC */
    uint32_t arg;     /* INJECT_DTC: 24-bit DTC code */
    uint32_t len;     /* REQUEST: UDS PDU length; INJECT_DTC: status byte */
    uint8_t  data[UDS_IPC_MAX_DATA];
} uds_ipc_req_t;

typedef struct {
    uint32_t magic;
    uint32_t status;  /* FINAL, PENDING, NONE, STILL_PENDING, NO_PENDING, OK, ERROR */
    uint32_t len;
    uint32_t aux;
    uint8_t  data[UDS_IPC_MAX_DATA];
} uds_ipc_rsp_t;
```

Request and reply are fixed-size (~4.1 KiB) messages, padded by `memset` so no
stale bytes cross the process boundary. This trades some bandwidth for a very
simple, auditable protocol: every diagnostic exchange is two QNX messages
(`MsgSend`, `MsgReply`) and, while a routine is pending, one small poll message
every 5 ms.

## 6. Host simulator vs. QNX target

`target/Makefile` builds the same `doipd.c` twice:

| Build | UDS backend | Purpose |
|---|---|---|
| `make host` (`-DDOIP_HOST_SIM`) | `uds_link_host.c` (engine in-process) | fast protocol development, conformance CI, unit tests; no QNX license needed |
| `make qnx` (`qcc -Vgcc_ntox86_64`) | `uds_link_qnx.c` (`name_open`/`MsgSend`) | real target binaries: `doipd`, `uds_core`, `diagctl` |

The QNX target does not include `uds_link_host.c` or any test-only code. Logs
print `host_sim=yes/no` so evidence clearly identifies which build produced it.

## 7. Failure model

| Failure | Behaviour |
|---|---|
| Malformed DoIP header/version/inverse | generic NACK `0x00`, close socket |
| Payload length > 16384 | generic NACK `0x02`, close socket |
| Unknown payload type | generic NACK `0x01`; TCP connection stays open (UDP: NACK) |
| Routing activation unknown SA / bad type / duplicate / full | response `0x00` / `0x06` / `0x03` / `0x01`, close socket |
| Diagnostic before routing, wrong SA | NACK `0x8003` code `0x02`, close socket |
| Unknown target address | NACK `0x8003` code `0x03`, connection stays open |
| `uds_core` not running | NACK `0x8003` code `0x06`; connection stays open |
| Request while self-test pending on same socket | DoIP ACK + UDS `7F SID 21`; final result still delivered |
| Pending self-test exceeds 10 s safety limit | connection closed and logged |
| Unanswered alive check (when enabled) | socket closed after timeout |
| Invalid UDS length / unknown service / conditions | UDS NRC (`0x13`, `0x11`, `0x22`, `0x31`, `0x33`, ...) |
