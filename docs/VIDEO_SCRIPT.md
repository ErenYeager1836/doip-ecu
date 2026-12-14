# Demo video script

**Video:** [DoIPlane — DoIP + UDS Diagnostic ECU for QNX 8.0 (QNX Global Hackathon 2026)](https://youtu.be/LZQZoonfciE)
**Length:** 2:28 (under the 3-minute limit) · 1080p30 · public on YouTube.

All terminal scenes were recorded live against the QNX Neutrino 8.0.0 QEMU
target running on this machine; the counts and logs shown are real outputs.
Narration was generated with a text-to-speech voice; no music or third-party
media is used.

| Time | Scene | What is shown |
|---|---|---|
| 0:00 | Title | DoIPlane — a DoIP + UDS diagnostic ECU for QNX 8.0 (automotive & mobility) |
| 0:15 | Architecture | `doipd` (ISO 13400-2, SCHED_FIFO 25) ↔ QNX native message passing ↔ `uds_core` (ISO 14229-1, SCHED_FIFO 30, 100 ms timer pulse) |
| 0:41 | Real QNX 8.0 in QEMU | `qemu_run.sh status` tail (`Startup complete`, `QNX doip-ecu 8.0.0 ... x86pc x86_64`), `pidin` (`uds_core 30f`, `doipd 25f`), startup logs (`host_sim=no`, `uds_ecu`, `timer_pulse=100ms`), ELF interpreter `/usr/lib/ldqnx-64.so.2` |
| 1:04 | Conformance | Live 39-check DoIP/UDS suite against QNX + highlight lines; live `udsoncan` + `doipclient` independent-client run (8/8) |
| 1:28 | QNX isolation + native IPC | `slay uds_core` → doipd stays alive and answers DoIP NACK 0x8003 / 0x06; restart → same TCP connection recovers; `diagctl inject-dtc` over `MsgSend` visible over DoIP; alive check 0x0007/0x0008 + timeout |
| 1:52 | Timing under load | Four normal-priority spinners (`cpuhog 10r`) on 2 vCPUs; 300 UDS round trips + 3 pending self-tests; P2 budget met |
| 2:15 | Results | 39/39 conformance, 8/8 independent client, 5/5 isolation, 0.44 ms p99 under load; repo URL and MIT license |

## Full narration

1. **Title** — Every modern ECU answers diagnostics. DoIPlane is a DoIP and UDS diagnostic ECU written for QNX 8.0, built with qcc, and running on real QNX Neutrino in QEMU.
2. **Architecture** — Two QNX processes. doipd handles ISO 13400-2 over TCP and UDP. uds_core is a separate, restartable ISO 14229-1 engine reached over QNX native message passing. A 100 millisecond timer pulse drives session timeout and lockout, even with no traffic. Both run at real-time FIFO priorities.
3. **Boot** — Here it is on QNX Neutrino 8.0.0 with QEMU and KVM. qcc built both binaries with warnings as errors for the ldqnx runtime. pidin shows uds_core at FIFO priority 30 and doipd at 25. The logs confirm host sim equals no, named channel uds_ecu, and the 100 millisecond pulse.
4. **Tests** — A zero-dependency suite sends raw DoIP and UDS frames through QEMU's port forward, checking 39 behaviours: routing activation, concurrent sockets, NACKs, all UDS services, NRCs and the pending self-test. All 39 pass. Independently, doipclient and udsoncan pass eight out of eight checks against the same ECU.
5. **QNX isolation** — Now the QNX part. We kill uds_core. doipd stays alive and answers the next request with DoIP NACK 06, target unreachable. Restart uds_core, and doipd re-resolves the QNX name service; the same TCP connection works again. A DTC injected locally with diagctl appears immediately to a remote tester over DoIP.
6. **Timing under load** — Under four CPU spinners on two vCPUs, 300 UDS round trips stayed around 0.2 milliseconds median, half a millisecond at the 99th percentile, and under 0.6 milliseconds max. NRC 78 was sent in under half a millisecond, meeting the 50 millisecond P2 budget, and the delayed self-test finished in 1.2 seconds.
7. **Outro** — DoIPlane is open source under MIT, with a codelab and all evidence in the repository. A real, tested starting point for diagnostics on QNX 8.0.

## Reproducing the recording

The recording scripts are in the build workspace (`seg_boot.sh`, `seg_tests.sh`,
`seg_qnx.sh`, `seg_load.sh`) and drive the commands from
[`CODELAB.md`](CODELAB.md) against the booted QNX target. The canonical measured
evidence is in [`../evidence/`](../evidence); the load run captured in the video
is one of three repeated load trials (p99 0.44–0.59 ms across trials).
