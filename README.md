# DoIPlane

[![CI](https://github.com/ErenYeager1836/doip-ecu/actions/workflows/ci.yml/badge.svg)](https://github.com/ErenYeager1836/doip-ecu/actions/workflows/ci.yml)

**A DoIP + UDS diagnostic ECU for QNX 8.0.** Two QNX-native processes, built with
`qcc`, booted on real QNX Neutrino 8.0.0 in QEMU, and verified by a 39-check
protocol suite, an independent third-party client, fault-isolation tests, and a
scheduling test under full CPU load.

> **QNX Global Hackathon 2026 — Automotive & Mobility.**
> New repository created 14 December 2026 (inside the submission period).
> License: MIT. **Demo video (2:28, public):** <https://youtu.be/LZQZoonfciE>
> **Project site & rendered codelab:** <https://erenyeager1836.github.io/doip-ecu/>
> [Codelab](docs/CODELAB.md) · [Evidence](docs/EVIDENCE.md) ·
> [Architecture](docs/ARCHITECTURE.md) · [Protocol reference](docs/PROTOCOL.md)

---

## At a glance: what was measured on QNX 8.0

| What | Result | Where |
|---|---|---|
| QNX 8.0 DoIP/UDS conformance suite | **39 / 39 checks** in 4.4 s | [evidence/qnx-conformance.txt](evidence/qnx-conformance.txt) |
| Independent client (`udsoncan` 1.26.1 + `doipclient` 1.3.0) | **8 / 8 checks** | [evidence/qnx-udsoncan-interop.txt](evidence/qnx-udsoncan-interop.txt) |
| Microkernel isolation + local QNX IPC | **5 / 5 checks** (`slay uds_core`, auto-reconnect, `diagctl`) | [evidence/qnx-isolation.txt](evidence/qnx-isolation.txt) |
| DoIP alive check (0x0007 / 0x0008) | **2 / 2 checks** | [evidence/qnx-alive.txt](evidence/qnx-alive.txt) |
| UDS round trip under load (300 requests, 4 CPU spinners on 2 vCPUs) | **p50 0.191 ms · p99 0.438 ms · max 0.532 ms**, 0 failures (three trials: p99 0.438–0.585 ms) | [evidence/qnx-latency-load.txt](evidence/qnx-latency-load.txt) · [trials](evidence/qnx-latency-load-trials.json) |
| NRC 0x78 response-pending latency under same load | **max 0.449 ms** (P2 budget 50 ms), final self-test in 1201.2 ms (P2* budget 5000 ms) | [evidence/qnx-latency-load.txt](evidence/qnx-latency-load.txt) |
| Portable UDS engine unit tests (host, gcc `-Werror`) | **362 checks, 0 failures** | [evidence/host-unit-tests.txt](evidence/host-unit-tests.txt) |
| QNX toolchain | QNX SDP 8.0.0, `qcc` 12.2.0 (`gcc_ntox86_64`), `-Wall -Wextra -Werror` | [evidence/qnx-build.txt](evidence/qnx-build.txt) |

Runtime: `QNX doip-ecu 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64` under QEMU 11.1.4
with KVM (2 vCPUs, 1 GiB). The latency numbers are end-to-end from a host process
through QEMU user-mode port forwarding to the UDS engine and back, so the real
on-target path is at most this. `uds_core` runs `SCHED_FIFO` priority 30 and
`doipd` priority 25; the four spinner processes used for load ran at normal
priority 10 (`10r` in [evidence/qnx-runtime-load.txt](evidence/qnx-runtime-load.txt)).

---

## Why DoIPlane?

Every modern vehicle ECU has to answer **UDS** (ISO 14229-1) diagnostic requests,
and software-defined vehicles increasingly carry them over **DoIP** (ISO 13400-2,
Ethernet) instead of only CAN. QNX runs in more than 275 million vehicles, yet
there is no small, readable, open reference implementation of the DoIP + UDS
server side written specifically for QNX 8.0 that also demonstrates the QNX
features that matter for diagnostics:

* **Native message passing between isolated processes.** `doipd` (network
  gateway) and `uds_core` (diagnostic state machine) are separate processes that
  talk through a QNX named channel using `MsgSend` / `MsgReceive` / `MsgReply`.
  Killing and restarting `uds_core` does not kill the TCP connection; `doipd`
  re-resolves the QNX name and keeps serving.
* **Timer pulses that do not depend on traffic.** S3 session timeout (5 s) and
  SecurityAccess lockout expiry (10 s) are driven by a `CLOCK_MONOTONIC` timer
  that delivers `SIGEV_PULSE` pulses to the `uds_core` channel every 100 ms, so
  they fire even when no client sends a request.
* **Strict-priority scheduling.** Diagnostic responses have hard P2/P2* budgets
  (50 ms / 5000 ms). Under four normal-priority CPU spinners saturating both
  vCPUs, the `SCHED_FIFO` diagnostic services keep a p99 round trip of 0.438 ms.
* **Deterministic, restartable services.** `uds_core` is an ordinary user-space
  process; a fault in it cannot take down the network front-end, and local
  maintenance (`diagctl`) reaches exactly the same state that remote testers see
  over DoIP.

DoIPlane is not a mock or a README-only scaffold: every number above comes from a
binary built with QNX SDP 8.0 `qcc` and run inside QNX Neutrino 8.0.0 in QEMU.

---

## What it does

### `doipd` — ISO 13400-2 DoIP entity (single-threaded `poll()` loop)

| Payload type | Supported | Behaviour |
|---|---|---|
| `0x0000` Generic header NACK | yes | bad inverse/version (0x00), unknown payload (0x01), payload > 16384 (0x02), invalid length (0x04) |
| `0x0001` Vehicle identification request | yes | UDP and TCP; replies with 33-byte announcement |
| `0x0002` Vehicle identification by EID | yes | answers only when EID matches |
| `0x0003` Vehicle identification by VIN | yes | answers only when VIN matches |
| `0x0004` Vehicle announcement | yes | VIN, entity address `0x0100`, EID, GID, further-action=0, sync=0 |
| `0x0005` / `0x0006` Routing activation | yes | 4 concurrent active sockets + 1 reserve socket; codes 0x00, 0x01, 0x02, 0x03, 0x06, 0x10; denial closes the socket |
| `0x0007` / `0x0008` Alive check | yes | optional periodic entity-initiated alive check (`--alive-interval-ms`); unanswered check closes socket |
| `0x4001` / `0x4002` Entity status | yes | node type 0x01, 4 concurrent sockets, current open sockets, max data size 16384 |
| `0x4003` / `0x4004` Power mode | yes | diagnostic power mode = ready (0x01) |
| `0x8001` Diagnostic message | yes | validates active route, tester SA, target SA, payload size; forwards UDS PDU to `uds_core` |
| `0x8002` Diagnostic ACK | yes | sent before the UDS response (or before NRC 0x78 when a routine goes pending) |
| `0x8003` Diagnostic NACK | yes | codes 0x02 invalid source, 0x03 unknown target, 0x04 too large, 0x06 target unreachable (`uds_core` down) |

TCP stream handling includes coalesced frames, partial frames, multiple
concurrent TCP_DATA sockets, `TCP_NODELAY` (so the ACK and response do not wait
for a 40 ms delayed ACK), and a reserve socket so a fifth connection is told
`0x01` instead of being refused at `accept()`.

### `uds_core` — ISO 14229-1 UDS server engine

* **0x10 DiagnosticSessionControl** — default / programming / extended; replies
  with P2 = 50 ms and P2* = 5000 ms (`00 32 01 F4`); S3 = 5000 ms timeout via
  timer pulses; changing session relocks SecurityAccess.
* **0x11 ECUReset** — hard reset (0x01) and soft reset (0x03); returns to
  default session, relocks security, keeps DTCs/VIN/config.
* **0x14 ClearDiagnosticInformation** — group `0xFFFFFF`; other groups NRC 0x31.
* **0x19 ReadDTCInformation** — report types 0x01 (count by status mask), 0x02
  (DTCs by status mask), 0x0A (all supported DTCs).
* **0x22 ReadDataByIdentifier** — multiple DIDs per request: `0xF190` VIN,
  `0xF18C` ECU serial, `0xF187` spare part, `0xF195` software version,
  `0xF186` active session, `0xD001` writable configuration.
* **0x27 SecurityAccess** — level 1, 4-byte random seed from `/dev/urandom`,
  challenge/response key derivation, 3 failed attempts → lockout for 10 s
  (NRC 0x36 then 0x37), zero seed when already unlocked, NRC 0x24 for a key
  without a seed.
* **0x2E WriteDataByIdentifier** — `0xD001` requires extended session + security
  level 1; `0xF190` VIN requires programming session + security level 1 and
  validates 17 VIN characters (no I/O/Q); wrong session → 0x22, locked → 0x33,
  invalid characters → 0x31.
* **0x31 RoutineControl** — quick check `0x0202`; full self-test `0x0203`
  (requires extended + security level 1) deliberately takes 1.2 s: the server
  sends **NRC 0x78** immediately, then the final positive response after the
  timer expires. A probe while pending receives NRC 0x21 `busyRepeatRequest`;
  stop (0x02) and requestResults (0x03) are handled.
* **0x3E TesterPresent** — including `suppressPosRspMsgIndicationBit` (0x80).
* **0x85 ControlDTCSetting** — on/off; while off, new faults are not stored.

Negative responses use the real NRC set (0x11, 0x12, 0x13, 0x21, 0x22, 0x24,
0x31, 0x33, 0x35, 0x36, 0x37, 0x78) and are never suppressed.

### `diagctl` — local QNX maintenance CLI

Runs on the target and talks to `uds_core` over the same QNX native channel:

```sh
/tmp/diagctl status
/tmp/diagctl inject-dtc 0x123456 09
/tmp/diagctl clear-dtc
```

A DTC injected locally is immediately visible to a remote DoIP tester
(`0x19 0x02`), and a DTC clear over DoIP is immediately visible to `diagctl`
(see [evidence/qnx-isolation.txt](evidence/qnx-isolation.txt)).

---

## Architecture

```mermaid
flowchart LR
    subgraph HOST["Linux host"]
        T["Conformance tester<br/>tools/doip_ecu_test.py<br/>udsoncan + doipclient"]
        SSH["ssh / scp"]
    end

    subgraph QNX["QNX Neutrino 8.0.0 · QEMU x86_64"]
        subgraph DOIPD["doipd · SCHED_FIFO 25"]
            NET["poll() loop<br/>TCP :13400 · UDP :13400"]
            GW["DoIP state machine<br/>routing · alive check · ACK/NACK"]
            LINKC["uds_link_qnx.c<br/>name_open / MsgSend"]
        end
        subgraph UDSC["uds_core · SCHED_FIFO 30"]
            CH["name_attach(&quot;uds_ecu&quot;)<br/>MsgReceive / MsgReply"]
            ENG["uds_engine.c<br/>ISO 14229-1 state machine"]
            TMR["CLOCK_MONOTONIC timer<br/>SIGEV_PULSE every 100 ms"]
            SLOG["slog2 + stderr"]
        end
        CLI["diagctl<br/>local IPC client"]
    end

    T -- "DoIP / UDS over TCP+UDP 13400<br/>(QEMU hostfwd)" --> NET
    NET --> GW
    GW --> LINKC
    LINKC -- "QNX native message<br/>MsgSend / MsgReply" --> CH
    CH --> ENG
    TMR -- "pulse: S3 timeout,<br/>lockout expiry" --> CH
    ENG --> SLOG
    CLI -- "QNX native MsgSend" --> CH
    SSH -. "deploy · slay · restart" .-> QNX
```

**Request flow with a delayed UDS response (self-test 0x31 0x01 0x02 0x03):**

1. Host sends DoIP `0x8001` (SA `0x0E80`, TA `0x0100`, UDS `31 01 02 03`).
2. `doipd` validates routing, tester SA, target, and size, then sends an internal
   request to `uds_core` with `MsgSend`.
3. `uds_engine_process()` arms the pending self-test (due +1200 ms) and returns
   `7F 31 78`. `uds_core` replies with `MsgReply`.
4. `doipd` sends DoIP ACK `0x8002` and DoIP diagnostic message `0x8001`
   carrying `7F 31 78`, then polls `uds_core` (`UDS_CMD_POLL`) every 5 ms.
5. At +1200 ms `uds_engine_poll()` returns `71 01 02 03 00 03`; `uds_core`
   replies; `doipd` sends the final `0x8001` on the same TCP connection.

The whole flow is visible in the logs in
[evidence/qnx-runtime.txt](evidence/qnx-runtime.txt) and was measured at
0.449 ms to the RCRRP and 1201.2 ms to the final response under CPU load.

---

## QNX 8.0 specifics (where to look)

| QNX mechanism | File / function | Evidence |
|---|---|---|
| Native message passing | `target/common/uds_link_qnx.c` (`name_open`, `MsgSend`), `target/uds_core/uds_core.c` (`MsgReceive`, `MsgReply`) | `host_sim=no` in logs; isolation test |
| Named channel / name service | `name_attach(NULL, "uds_ecu", 0)` in `uds_core.c`, re-resolved in `ensure_connected()` | killing/restarting `uds_core` keeps `doipd` alive and recovers the same TCP connection |
| Timer pulses | `timer_create(CLOCK_MONOTONIC, &sev, &g_timer)` + `SIGEV_PULSE_INIT(..., UDS_CORE_PRIORITY, UDS_PULSE_TICK, 0)`; pulse-driven `uds_engine_tick()` | `s3_timeout` log line 5 s after the last request |
| Real-time scheduling | `sched_setscheduler(0, SCHED_FIFO, ...)` in `uds_core.c` (30) and `doipd.c` (25) | `pidin` shows `uds_core 30f`, `doipd 25f`; load test p99 0.438 ms |
| `slog2` logging | `target/common/platform.c` (`slog2_register`, `slog2c`) | linked with `-lslog2`; messages also go to stderr/serial log |
| QNX sockets / poll | `-lsocket`, `poll()`, `TCP_NODELAY` in `doipd.c` | 4 concurrent TCP_DATA sockets + reserve socket test |
| Microkernel isolation | `doipd` and `uds_core` are separate processes; `slay uds_core` leaves `doipd` running | [evidence/qnx-isolation.txt](evidence/qnx-isolation.txt) |
| Target toolchain | `target/Makefile`: `qcc -Vgcc_ntox86_64 -O2 -Wall -Wextra -Werror ... -lsocket -lslog2` | [evidence/qnx-build.txt](evidence/qnx-build.txt) |

The UDS state machine (`target/common/uds_engine.c`) has **no OS dependencies**
and is compiled unchanged into both `uds_core` and the host test harness. The
QNX-specific layer is deliberately thin and readable:
`uds_core.c` (~300 lines) and `uds_link_qnx.c` (~190 lines).

---

## Repository layout

```text
target/
  include/doip.h          DoIP wire constants and big-endian helpers
  include/uds.h           UDS service/NRC/DID constants + engine API
  include/uds_ipc.h       private doipd <-> uds_core QNX message protocol
  include/uds_link.h      transport-neutral link API
  common/uds_engine.c     portable ISO 14229-1 server engine
  common/uds_link_qnx.c   QNX name_open/MsgSend link (target)
  common/uds_link_host.c  in-process link (Linux simulator/tests only)
  common/platform.c       monotonic clock, stderr + slog2 logging
  doipd/doipd.c           ISO 13400-2 gateway/entity (poll loop)
  uds_core/uds_core.c     QNX diagnostic ECU process (channel + pulse timer)
  diagctl/diagctl.c       local target CLI over native IPC
  Makefile                host + qcc cross-build
tests/test_uds_engine.c   362 host unit checks for the UDS engine
tools/doip_ecu_test.py    zero-dependency 39-check DoIP/UDS conformance suite
tools/udsoncan_interop.py independent-client test (udsoncan + doipclient)
tools/isolation_test.py   kill/restart uds_core + diagctl interop test
tools/latency_probe.py    p50/p95/p99/max latency probe
tools/cpuhog.c            CPU spinner used in the load test
scripts/                  build, QEMU run, deploy, host CI, QNX evidence collection
docs/                     ARCHITECTURE.md, PROTOCOL.md, CODELAB.md, EVIDENCE.md
evidence/                 real build/runtime/test outputs captured from QNX 8.0
```

No QNX SDK files, QNX binaries, or QNX images are redistributed in this
repository. The `evidence/` directory contains only text/JSON produced by this
project (plus binary SHA-256 hashes).

---

## Quick start

### 1. Host simulator + conformance suite (no QNX SDP needed, ~10 seconds)

Requires a C compiler and Python 3.9+ (standard library only).

```sh
./scripts/run_host_ci.sh
```

This builds `target/build/host/doipd_host` with gcc `-Wall -Wextra -Werror`,
runs the 362 UDS unit checks, starts the host simulator on a spare port, runs
all 39 conformance checks and the 2 alive-check checks, and writes
`evidence/host-*.txt`. The simulator compiles the same `doipd.c` and
`uds_engine.c` with `-DDOIP_HOST_SIM`; it is a test harness, not the QNX target.

Manual run:

```sh
make -C target host
./target/build/host/doipd_host --port 13400 &
python3 tools/doip_ecu_test.py --host 127.0.0.1 --port 13400
```

### 2. Full QNX 8.0 target in QEMU

Prerequisites: QNX SDP 8.0 installed via the free
[QNX Everywhere](https://qnx.software/en/developers/get-started/qnx-everywhere)
non-commercial license (default path `~/qnx800`), QEMU (`qemu-system-x86_64`),
OpenSSH client, and `/dev/kvm` for KVM (TCG also works, slower).

```sh
# 1. Cross-compile the three QNX binaries with qcc
./scripts/build_qnx.sh

# 2. One-time: build a QEMU runtime image with mkqnximage (x86_64)
./scripts/qemu_run.sh build-image

# 3. Boot QNX 8.0 headless with SSH on :2222 and DoIP forwarded on :13400
./scripts/qemu_run.sh start

# 4. Copy binaries into the guest and start uds_core + doipd
./scripts/deploy_qnx.sh

# 5. Run the conformance suite from the host
python3 tools/doip_ecu_test.py --host 127.0.0.1 --port 13400
```

Optional independent client (free pip packages):

```sh
python3 -m venv .venv && .venv/bin/pip install doipclient udsoncan
.venv/bin/python tools/udsoncan_interop.py --host 127.0.0.1 --port 13400
```

Collect the complete evidence set (build log, 39 checks, independent client,
isolation/diagctl, alive check, and the CPU-load latency probe):

```sh
UDSCAN_PY=.venv/bin/python ./scripts/run_qnx_evidence.sh
```

Stop the VM with `./scripts/qemu_run.sh stop`.

See [docs/CODELAB.md](docs/CODELAB.md) for a step-by-step walkthrough with every
command and expected output, and [docs/EVIDENCE.md](docs/EVIDENCE.md) for the
evidence index and how each artifact was produced.

---

## Try it from Python

With `doipd` running (host simulator or QNX target), a complete diagnostic
exchange with `udsoncan` + `doipclient` is:

```python
from doipclient import DoIPClient
from doipclient.connectors import DoIPClientUDSConnector
from udsoncan.client import Client

doip = DoIPClient("127.0.0.1", 0x0100, client_logical_address=0x0E80)
with Client(DoIPClientUDSConnector(doip)) as client:
    print(client.change_session(0x03).service_data.session_echo)          # 3
    print(client.read_data_by_identifier(0xF190).service_data.values)    # VIN
```

The zero-dependency `tools/doip_ecu_test.py` uses raw sockets and prints every
frame decision, which is useful when comparing against another stack.

---

## Honest limitations

DoIPlane is a hackathon prototype and reference implementation, not a
production ECU:

* **No CAN/ISO-TP transport.** It implements DoIP over Ethernet only. A real
  vehicle gateway would route UDS to CAN/CAN FD via ISO 15765-2.
* **One active diagnostic session.** The UDS engine holds one session/security
  state. Multiple testers may concurrently activate routing (up to 4 active
  sockets), but while a delayed routine is pending on one socket, a request on
  another socket receives NRC 0x21 `busyRepeatRequest`.
* **No flashing services.** RequestDownload/TransferData/RequestTransferExit
  (0x34/0x36/0x37) and authentication (0x29) are not implemented.
* **SecurityAccess is a demonstration algorithm.** The 4-byte seed/key
  derivation is public so clients can interoperate; real vehicles use
  OEM-specific symmetric or asymmetric algorithms, and DoIP TLS (port 3496) is
  not implemented.
* **No functional addressing.** Requests must target the entity address
  `0x0100`; `0xE000` is advertised as a constant but not routed.
* **Timing scope.** P2/P2* results were measured under QEMU with KVM and host
  port forwarding; they are not a hardware WCET measurement. The self-test
  delay is a fixed 1200 ms simulated workload, not a real flash/self-test.
* **Not certified.** Nothing here is ISO 26262, IEC 62304, AUTOSAR, or UNECE
  R155/R156 certified or compliant beyond implementing a subset of ISO 13400-2
  and ISO 14229-1 behaviour.

---

## Prior art and what is different

* QNX SDP includes `ptpd2` (PTP, unrelated to diagnostic DoIP), and QNX's
  commercial middleware stacks implement diagnostics. Open-source DoIP/UDS
  stacks exist for POSIX/Linux/Zephyr/FreeRTOS (e.g. `doipclient`, `udsoncan`,
  `udslib`, Xaloqi EDS), but they are not written around QNX native channels,
  timer pulses, and `SCHED_FIFO` services.
* Among public QNX Global Hackathon 2026 entries known at submission time, none
  implement a DoIP + UDS diagnostic ECU (the closest entries are CAN gateways,
  MCP/serial bridges, resource-manager scaffolds, and trace tools).
* `doipclient` and `udsoncan` are used here as *independent testers*, not as
  part of the implementation. The QNX target has zero third-party runtime
  dependencies: C11 + QNX libc + libsocket + libslog2 only.

---

## Built with

C11 · QNX SDP 8.0.0 (`qcc` 12.2.0 / GCC, `gcc_ntox86_64`) · QNX Neutrino 8.0.0
on QEMU x86_64 (KVM) · Python 3 standard library · `doipclient` 1.3.0 and
`udsoncan` 1.26.1 for the independent-client check.

QNX is a trademark of BlackBerry Limited. This is an independent project, not
affiliated with or endorsed by BlackBerry or QNX.

## License

[MIT](LICENSE) © 2026 Nithishvelan M
