# Evidence index

Everything in [`evidence/`](../evidence) was produced on **14 December 2026**
by the committed source code on:

* **Host:** Arch Linux x86_64, Linux 7.3.7, GCC, Python 3, QEMU 11.1.4 with KVM.
* **QNX toolchain:** QNX SDP 8.0.0, `qcc` 12.2.0, variant `gcc_ntox86_64`
  (non-commercial QNX Everywhere license).
* **Target:** QNX Neutrino `8.0.0 2026/10/30-09:10:05EDT x86pc x86_64`,
  2 vCPUs, 1 GiB RAM, built with `mkqnximage --type=qemu --arch=x86_64`,
  booted headless with user-mode networking and host forwards
  `2222→22`, `13400→13400` TCP+UDP.
* **Independent client versions:** `doipclient` 1.3.0, `udsoncan` 1.26.1.

## QNX 8.0 target evidence

| File | What it shows |
|---|---|
| [`qnx-build.txt`](../evidence/qnx-build.txt) | Host uname, `qcc -V` targets, full `make -C target clean qnx` command lines (3 binaries, `-Wall -Wextra -Werror`, zero warnings), `file` output showing `interpreter /usr/lib/ldqnx-64.so.2`, and SHA-256 hashes. |
| [`qnx-processes.txt`](../evidence/qnx-processes.txt) | Freshly deployed processes on QNX: `uds_core 30f ...`, `doipd 25f ...` (`SCHED_FIFO` priorities as reported by `pidin`). |
| [`qnx-conformance.txt`](../evidence/qnx-conformance.txt) / [`.json`](../evidence/qnx-conformance.json) | **39/39 checks passed** against QNX in 4.42 s. Every DoIP header/routing/ACK/NACK case, all UDS services, NRC paths, pending self-test with RCRRP in 0.48 ms and final response in 1201 ms, P2 latency check. |
| [`qnx-udsoncan-interop.txt`](../evidence/qnx-udsoncan-interop.txt) / [`.json`](../evidence/qnx-udsoncan-interop.json) | **8/8 checks passed** using the independent `doipclient` + `udsoncan` libraries against the QNX target. |
| [`qnx-isolation.txt`](../evidence/qnx-isolation.txt) / [`.json`](../evidence/qnx-isolation.json) | **5/5 checks passed**: baseline VIN read; `slay -f uds_core` leaves `doipd` up and yields DoIP NACK `0x8003`/code `0x06`; restarting `uds_core` restores the same TCP connection via QNX name re-resolution; `diagctl inject-dtc 0x123456 09` over native IPC appears in DoIP `0x19 0x02`; clearing over DoIP is visible to `0x19 0x01`. |
| [`qnx-alive.txt`](../evidence/qnx-alive.txt) | **2/2 checks passed** with `doipd --alive-interval-ms 400 --alive-timeout-ms 800`: entity sends `0x0007`, tester answers `0x0008` and the link stays usable; an unanswered `0x0007` closes the socket. |
| [`qnx-latency-load.txt`](../evidence/qnx-latency-load.txt) / [`.json`](../evidence/qnx-latency-load.json) | 300 UDS round trips + 3 pending self-tests with four normal-priority CPU spinners running on 2 vCPUs: 0 failures, UDS RTT p50 0.191 ms / p99 0.438 ms / max 0.532 ms, RCRRP max 0.449 ms, final self-test max 1201.2 ms, P2 budget met. |
| [`qnx-latency-load-trials.json`](../evidence/qnx-latency-load-trials.json) | Three repeated load trials (300 round trips + 3 pending self-tests each): p50 0.191–0.263 ms, p99 0.438–0.585 ms, max 0.532–1.587 ms, 0 failures, P2 met in all three. The canonical file above is trial 2. |
| [`qnx-runtime-load.txt`](../evidence/qnx-runtime-load.txt) | `uname -a` and `pidin` during the load test: `uds_core 30f`, `doipd 25f`, four `cpuhog 10r`. |
| [`qnx-runtime.txt`](../evidence/qnx-runtime.txt) | Final runtime snapshot: `uname -a`, `pidin` state, `/tmp/diagctl status` JSON, and the last lines of `/tmp/uds_core.log` and `/tmp/doipd.log` showing the pending self-test flow (`7F 31 78` → delayed final → `s3_timeout` pulse). |

### Binary SHA-256 (same build as evidence)

```text
7e96c5c964befac8dda4a158ef151c40d402064859e905cc697cf602396506fe  target/build/qnx/diagctl
f45be4c4ee6b0b8bce36f2d62e35006ca7ef3769d329ced72c429db3a3559a04  target/build/qnx/doipd
cac82173b8447eb7ec65e926853f33abba635a35bdf2bb1188850d608f9e3551  target/build/qnx/uds_core
```

(The binaries themselves are **not** committed, to avoid redistributing
compiled artifacts; rebuild them with `./scripts/build_qnx.sh`.)

## Host simulator / CI evidence (no QNX SDP required)

These files come from the Linux host build (`-DDOIP_HOST_SIM`, in-process UDS
engine) and are clearly separate from the QNX target evidence above.

| File | What it shows |
|---|---|
| [`host-unit-tests.txt`](../evidence/host-unit-tests.txt) | Portable UDS engine unit tests: **362 checks, 0 failures** (gcc `-std=c11 -Wall -Wextra -Werror`). |
| [`host-conformance.txt`](../evidence/host-conformance.txt) / [`.json`](../evidence/host-conformance.json) | The same 39-check DoIP/UDS suite against the host simulator: 39/39. |
| [`host-alive.txt`](../evidence/host-alive.txt) / [`.json`](../evidence/host-alive.json) | Alive-check suite against the host simulator: 2/2. |
| [`host-simulator.log`](../evidence/host-simulator.log), [`host-alive.log`](../evidence/host-alive.log) | Host simulator stdout/stderr logs (`host_sim=yes`). |

Reproduce with `./scripts/run_host_ci.sh`.

## Reproducing the QNX evidence

With QNX SDP 8.0 installed at `~/qnx800` and QEMU available:

```sh
./scripts/qemu_run.sh build-image          # once
./scripts/qemu_run.sh start                # boot QNX 8.0, forwards 2222 + 13400
export SSH_KEY=~/qnx-runtime/ssh/id_ed25519
./scripts/run_qnx_evidence.sh              # builds, deploys, runs all suites, writes evidence/
./scripts/qemu_run.sh stop
```

To include the independent-client check, first install the two free libraries
into a virtualenv and pass its Python:

```sh
python3 -m venv .venv && .venv/bin/pip install doipclient udsoncan
UDSCAN_PY=.venv/bin/python ./scripts/run_qnx_evidence.sh
```

Step 2 of `run_qnx_evidence.sh` produces the 39-check result on a fresh
deployment; step 3 redeploys fresh state (restoring the two default DTCs) for the
interop test; step 4 redeploys fresh state for the isolation test; step 5
restarts `doipd` in alive-check mode; step 6 redeploys fresh and runs the load
test, then stops the spinners; step 7 writes the final runtime snapshot.

## Notes on interpretation

* **Latency numbers include the host and QEMU port forwarding.** They are
  end-to-end wall-clock timings from a host Python process through QEMU user-mode
  networking to `doipd` → QNX IPC → `uds_core` and back. The on-target portion
  cannot be larger than this; no hardware WCET claim is made.
* **`pidin` priority display.** `uds_core` uses `SCHED_FIFO` priority 30 and
  `doipd` priority 25. On QNX 8, a timer created with `SIGEV_PULSE_PRIO_INHERIT`
  caused `pidin` to show `10f` for `uds_core` even though `sched_getparam()`
  reported 30; using the explicit priority in `SIGEV_PULSE_INIT` makes `pidin`
  report `30f` consistently (see `uds_core.c`, `start_tick_timer()`).
* **Default DTCs.** A freshly started `uds_core` has two stored DTCs
  (`0x010203` status 0x09, `0xC10001` status 0x08). Suites that clear DTCs
  (`doip_ecu_test.py`, `udsoncan_interop.py`) expect a fresh `uds_core` for
  checks that count them; `run_qnx_evidence.sh` redeploys between suites for
  this reason.
* **`host_sim=yes/no`.** Every startup log line states whether the process is
  the Linux host simulator or the QNX target build; QNX evidence files show
  `host_sim=no`.
