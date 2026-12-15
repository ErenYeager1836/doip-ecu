# DoIPlane

**A DoIP + UDS diagnostic ECU for QNX 8.0.** Two QNX-native processes, built with
`qcc`, booted on QNX Neutrino 8.0.0 in QEMU, and verified by a 39-check protocol
suite, an independent third-party client, fault-isolation tests, and a
scheduling test under full CPU load.

- **Demo video (2:28, public):** <https://youtu.be/LZQZoonfciE>
- **Source / MIT:** <https://github.com/ErenYeager1836/doip-ecu>
- **QNX Global Hackathon 2026 — Automotive & Mobility**

## Start here

- [Codelab: build a DoIP + UDS diagnostic ECU on QNX 8.0](CODELAB.html) — from a clean Linux host to a QNX 8.0 target in QEMU.
- [Architecture](ARCHITECTURE.html) — why two processes, the native IPC protocol, timer pulses, pending-response flow, failure model.
- [Protocol reference](PROTOCOL.html) — DoIP payload matrix, UDS services, NRCs, DIDs, routines, wire examples.
- [Evidence index](EVIDENCE.html) — every real log and JSON result from the QNX target.

## Measured on QNX 8.0.0

| Check | Result |
|---|---|
| DoIP + UDS conformance suite | **39 / 39** in 4.4 s |
| Independent `udsoncan` + `doipclient` | **8 / 8** |
| Microkernel isolation + `diagctl` | **5 / 5** |
| Alive check (`0x0007` / `0x0008`) | **2 / 2** |
| 300 UDS round trips under 4 CPU spinners | p50 **0.191 ms**, p99 **0.438 ms**, max **0.532 ms** |
| Pending self-test under load | NRC `0x78` in **0.449 ms max**, final in **1201 ms** |
| Portable UDS unit tests | **362 checks** |

Toolchain: QNX SDP 8.0.0, `qcc` 12.2.0 (`gcc_ntox86_64`), QEMU x86_64 with KVM.

## What it is

`doipd` speaks ISO 13400-2 DoIP over TCP/UDP 13400. `uds_core` is a separate,
restartable ISO 14229-1 engine reached over QNX native message passing
(`name_open` / `MsgSend` / `MsgReceive` / `MsgReply`). A 100 ms
`CLOCK_MONOTONIC` → `SIGEV_PULSE` timer drives S3 session timeout and
SecurityAccess lockout expiry even with no traffic. Both services run
`SCHED_FIFO`, and `diagctl` shares the same diagnostic state over native IPC.

## Repository

<https://github.com/ErenYeager1836/doip-ecu>

```sh
git clone https://github.com/ErenYeager1836/doip-ecu.git
cd doip-ecu
./scripts/run_host_ci.sh     # host simulator + all checks, no QNX SDP needed
```

For the full QNX 8.0 target, follow the [codelab](CODELAB.html).

## License

MIT. QNX is a trademark of BlackBerry Limited; this is an independent project,
not affiliated with or endorsed by BlackBerry or QNX.
