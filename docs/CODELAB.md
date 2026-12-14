# Codelab: build a DoIP + UDS diagnostic ECU on QNX 8.0

This codelab takes you from a clean Linux host to a diagnostic ECU answering
ISO 13400-2 DoIP and ISO 14229-1 UDS requests on a real QNX Neutrino 8.0.0
target in QEMU. Every command and output below was run while building DoIPlane;
the captured outputs are in [`evidence/`](../evidence).

**Time:** 45–60 minutes, most of it downloading QNX SDP 8.0.
**Cost:** zero. QNX SDP 8.0 is free for non-commercial use through QNX
Everywhere.
**What you need:** Linux x86_64 host, QEMU (`qemu-system-x86_64`), OpenSSH
client, Python 3.9+, a C compiler, and a free myQNX account.

> No QNX SDK files, binaries or images are included in this repository. You
> obtain QNX SDP 8.0 yourself under the QNX Everywhere non-commercial license
> and build everything locally.

---

## Step 0 — Get the repository

```sh
git clone https://github.com/ErenYeager1836/doip-ecu.git
cd doip-ecu
```

## Step 1 — Try it without QNX first (optional, 10 seconds)

The UDS state machine and the DoIP state machine both build on a normal Linux
host. The host build links the UDS engine in-process (`-DDOIP_HOST_SIM`) and is
used for protocol development and CI.

```sh
./scripts/run_host_ci.sh
```

Expected tail:

```text
[PASS] 39 UDS round-trip latency within P2Server_max (50 ms) - ...
39/39 checks passed in 4.4 s

== alive-check suite against host simulator (port 13491) ==
[PASS] 01 Alive check: entity sends 0x0007, tester answers 0x0008, link stays up - ...
[PASS] 02 Alive check timeout: unanswered 0x0007 closes the TCP_DATA socket - ...
2/2 checks passed in 2.0 s
All host checks passed.
```

Now the real thing: QNX 8.0.

## Step 2 — Get QNX SDP 8.0 (free)

1. Create a free myQNX account and request the **QNX SDP 8.0 Non-Commercial
   Single-User License** at <https://www.qnx.com/getqnx> (see the QNX Everywhere
   page for the current flow). The license is free; deployment can take a few
   minutes.
2. Install **QNX Software Center** for Linux from
   <https://www.qnx.com/download/group.html?programid=29178>.
3. In QNX Software Center (or its `qnxsoftwarecenter_clt` CLI), sync and
   activate the license, then install the baseline
   `com.qnx.qnx800` to `~/qnx800` (default).

Verify:

```sh
source ~/qnx800/qnxsdp-env.sh
qcc -V
# 12.2.0,gcc_ntox86_64    (default)
# 12.2.0,gcc_ntoaarch64le
which mkqnximage mkifs
```

If your SDP is elsewhere, export `QNX_SDP=/path/to/qnx800`.

## Step 3 — Cross-compile the three QNX processes with qcc

```sh
./scripts/build_qnx.sh
```

This runs `make -C target clean qnx`, producing:

| Binary | Role | Links |
|---|---|---|
| `target/build/qnx/doipd` | DoIP gateway/entity | `-lsocket -lslog2`, QNX native IPC client |
| `target/build/qnx/uds_core` | UDS diagnostic ECU service | `-lsocket -lslog2`, QNX channel + timer pulses |
| `target/build/qnx/diagctl` | local maintenance CLI | QNX native IPC client |

The build is warning-free under `-Wall -Wextra -Werror`. Check the ELF
interpreter:

```sh
file target/build/qnx/uds_core
# ELF 64-bit LSB pie executable, x86-64 ... interpreter /usr/lib/ldqnx-64.so.2
```

The build log and SHA-256 hashes are written to `evidence/qnx-build.txt`.

## Step 4 — Build a QNX 8.0 QEMU image

`mkqnximage` generates a bootable x86_64 QEMU image with networking and sshd.

```sh
./scripts/qemu_run.sh build-image
```

It runs, in `~/qnx-runtime`:

```sh
mkqnximage --type=qemu --arch=x86_64 --hostname=doip-ecu \
    --clean --build --noprompt --graphics=no --ssh-ident="$HOME/qnx-runtime/ssh/id_ed25519.pub"
```

Expected output ends with `Building boot partition ... Building disk ... Target
type: qemu Architecture: x86_64`. You now have
`~/qnx-runtime/output/ifs.bin` (~11 MB) and `output/disk-qemu.vmdk` (~150 MB).

## Step 5 — Boot QNX 8.0 in QEMU

The helper starts QEMU headless with user-mode networking and forwards ports
`2222 → guest:22` and `13400 → guest:13400` (TCP and UDP):

```sh
./scripts/qemu_run.sh start
```

It waits for `Startup complete` in `output/qemu.out`. You should see:

```text
Startup complete
QNX doip-ecu 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64
```

Log in over SSH:

```sh
SSH_KEY=~/qnx-runtime/ssh/id_ed25519
ssh -i "$SSH_KEY" -p 2222 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null root@127.0.0.1 uname -a
# QNX doip-ecu 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64
```

## Step 6 — Deploy and start the diagnostic ECU

```sh
SSH_KEY=~/qnx-runtime/ssh/id_ed25519 ./scripts/deploy_qnx.sh
```

The script stops old instances, copies the three binaries to `/tmp` in the
guest (slaying first avoids "Text file busy"), starts `uds_core` and `doipd`,
and prints their QNX priorities:

```text
uds_core            30f 0000000006800000
doipd               25f 0000000006801000
```

`30f` / `25f` are `SCHED_FIFO` priorities 30 and 25. Looking inside the guest:

```sh
ssh -i "$SSH_KEY" -p 2222 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null root@127.0.0.1 \
  'cat /tmp/uds_core.log; echo ---; cat /tmp/doipd.log'
```

```text
[... ] scheduler: SCHED_FIFO policy=1 priority=30 (requested 30)
[... ] uds_core ready: channel 'uds_ecu' chid=1 SCHED_FIFO=30 timer_pulse=100ms
--- 
[... ] scheduler: SCHED_FIFO priority 25
[... ] DoIP entity on port 13400: entity=0x0100 VIN=1NX8D0ECU00000001 max_payload=16384 host_sim=no
```

`host_sim=no` confirms this is the real QNX two-process build.

## Step 7 — Run the conformance suite against QNX

From the host:

```sh
python3 tools/doip_ecu_test.py --host 127.0.0.1 --port 13400
```

The suite sends raw DoIP/UDS bytes over the forwarded port and checks 39
behaviours:

* UDP vehicle identification (plain, by EID, by VIN, negative cases), entity
  status, power mode, UDP rejection of diagnostic messages;
* TCP routing activation success/idempotence/unknown SA/bad type/bad length,
  header inverse/version errors, unknown payload, unknown target, oversize
  length, 4 concurrent sockets + 5th denied with 0x01, duplicate SA 0x03, SA
  mismatch 0x02, coalesced frames, TCP vehicle identification;
* UDS 0x22, 0x10, 0x3E (including suppress bit), 0x19, 0x27, 0x2E, 0x31 (quick
  check, pending self-test with NRC 0x78 before P2, final result within P2*,
  probe while pending gets NRC 0x21), 0x14, 0x11, 0x85, unknown SID and bad
  lengths, and latency within P2.

Expected tail:

```text
[PASS] 35 UDS 0x31 self-test returns NRC 0x78 within P2 then final result within P2* - RCRRP in 0.48 ms (< P2 50 ms), final in 1201 ms, 3 checks passed
[PASS] 36 Request during pending self-test gets UDS NRC 0x21, final response still delivered - probe while pending -> NRC 0x21 busyRepeatRequest; delayed final still delivered (1204 ms)
...
39/39 checks passed in 4.4 s
```

## Step 8 — Prove interop with a third-party UDS client

Our own tester and the server could share a misunderstanding. To rule that out,
run the same ECU against `doipclient` + `udsoncan`, two open-source libraries
written independently:

```sh
python3 -m venv .venv
.venv/bin/pip install doipclient udsoncan
.venv/bin/python tools/udsoncan_interop.py --host 127.0.0.1 --port 13400
```

Restart `uds_core` first if you have already cleared DTCs with another test
(`SSH_KEY=... ./scripts/deploy_qnx.sh`), because the interop test expects the two
default DTCs. Expected result: **8/8 checks passed**, covering `0x22` with
`AsciiCodec`, session timing, DTC reads, `unlock_security_access` +
`write_data_by_identifier`, programming-session VIN write, `routine_control`
(including automatic handling of NRC 0x78), `clear_dtc` and `ecu_reset`.

## Step 9 — Watch QNX isolation and local IPC

```sh
python3 tools/isolation_test.py --host 127.0.0.1 --port 13400 \
    --ssh-key ~/qnx-runtime/ssh/id_ed25519 --ssh-port 2222
```

What happens:

1. Read VIN over DoIP.
2. The test runs `slay -f uds_core` in the guest. `doipd` is still alive; the
   next diagnostic request gets DoIP NACK `0x8003` code `0x06` (target
   unreachable).
3. The test restarts `uds_core`. `doipd` reconnects through the QNX name service
   and the **same TCP connection** works again.
4. `diagctl inject-dtc 0x123456 09` runs locally in the guest over native
   `MsgSend`; a remote `0x19 0x02` request over DoIP returns the new DTC.
5. `0x14 FF FF FF` over DoIP clears it; `0x19 0x01` reports zero DTCs.

Expected tail:

```text
5/5 isolation checks passed
```

## Step 10 — Timing under load

Enable alive checks and test them:

```sh
SSH_KEY=~/qnx-runtime/ssh/id_ed25519 DOIP_ALIVE_INTERVAL_MS=400 DOIP_ALIVE_TIMEOUT_MS=800 ./scripts/deploy_qnx.sh
python3 tools/doip_ecu_test.py --host 127.0.0.1 --port 13400 --alive-only --alive-interval-ms 400
# 2/2 checks passed
```

Then load both vCPUs with four normal-priority spinners and measure 300 UDS
round trips plus three pending self-tests:

```sh
SSH_KEY=~/qnx-runtime/ssh/id_ed25519 ./scripts/deploy_qnx.sh   # back to default (no alive check)
source ~/qnx800/qnxsdp-env.sh
qcc -Vgcc_ntox86_64 -O2 tools/cpuhog.c -o /tmp/cpuhog
scp -i "$SSH_KEY" -P 2222 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null /tmp/cpuhog root@127.0.0.1:/tmp/cpuhog
ssh -i "$SSH_KEY" -p 2222 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null root@127.0.0.1 \
  'for i in 1 2 3 4; do (on -p 10 /tmp/cpuhog >/dev/null 2>&1 &); done'
python3 tools/latency_probe.py --host 127.0.0.1 --port 13400 --count 300 --selftest 3
```

Our run:

```text
latency probe 127.0.0.1:13400 count=300 failures=0
  UDS round trip : p50=0.191 ms  p95=0.367 ms  p99=0.438 ms  max=0.532 ms
  DoIP ACK       : p50=0.175 ms  p99=0.408 ms  max=0.493 ms
  RCRRP (0x78)   : p50=0.405 ms  p99=0.449 ms  max=0.449 ms
  self-test final: p50=1200.9 ms  max=1201.2 ms (budget 5000 ms)
  P2Server_max budget 50 ms: MET
```

While the load is running, `pidin -F "%N %p"` shows why:

```text
uds_core            30f
doipd               25f
cpuhog              10r
cpuhog              10r
cpuhog              10r
cpuhog              10r
```

Stop the load with `slay -f cpuhog` in the guest. (The one-shot script
`./scripts/run_qnx_evidence.sh` runs steps 6–10 and saves every output to
`evidence/`.)

## Step 11 — Your turn: add a new DID

Open `target/common/uds_engine.c`, add a read-only DID to `read_single_did()`
(for example `0xF18A` "System Supplier Identifier" returning `QNX`), rebuild
with `./scripts/build_qnx.sh`, redeploy, and read it:

```sh
python3 - <<'EOF'
import sys; sys.path.insert(0, "tools")
import doip_ecu_test as T
c = T.DoipConn("127.0.0.1", 13400); T.activate(c)
print(T.UdsClient(c).transact(b"\x22\xF1\x8A")["resp"].hex())
c.close()
EOF
```

For a writable DID, require `e->session == UDS_SESSION_EXTENDED` and
`e->security_level >= 1` in `svc_write_data()` and return the right NRCs
(`0x22`, `0x33`, `0x31`, `0x13`) as the existing `0xD001` path does.

## Troubleshooting

| Symptom | Cause / fix |
|---|---|
| `mkqnximage: Cannot find brctl` | Only happens when using `mkqnximage --run`. DoIPlane launches QEMU directly with user networking (`scripts/qemu_run.sh start`). |
| `Could not set up host forwarding rule` | Port 13400 or 2222 is already in use (another simulator/QEMU). Find and stop it, or set `DOIP_PORT`/`SSH_PORT` consistently for all scripts. |
| `scp: dest open "/tmp/uds_core": Failure` | The old binary is still executing. `deploy_qnx.sh` runs `slay -f uds_core; slay -f doipd` before copying; if doing it manually, slay first. |
| `doip_ecu_test.py` reports `NACK code 0x06` | `uds_core` is not running. Start it: `ssh ... 'cd /tmp && (./uds_core >/tmp/uds_core.log 2>&1 &)'`, or rerun `./scripts/deploy_qnx.sh`. |
| `interop` fails test 04 with `confirmed=0` | Earlier tests cleared the DTCs. Restart `uds_core` with `./scripts/deploy_qnx.sh` to restore the two default DTCs. |
| QEMU is very slow | `/dev/kvm` is missing or not writable; enable virtualization or accept TCG. P2 timings in this repo were measured with KVM. |
| `qcc: license ...` errors | The QNX Everywhere license is not deployed/activated in QNX Software Center, or `qnxsdp-env.sh` is not sourced. |
| `scripts/qemu_run.sh build-image` fails | Run `source ~/qnx800/qnxsdp-env.sh` or ensure `QNX_SDP` points to your SDP. |

## Cleanup

```sh
./scripts/qemu_run.sh stop
```

## What you built

* A QNX 8.0 DoIP entity (`doipd`) speaking ISO 13400-2 over TCP/UDP 13400.
* A separate, restartable QNX UDS server (`uds_core`) speaking ISO 14229-1 over
  native QNX channels with timer-pulse-driven S3 and lockout timers.
* A local diagnostic CLI (`diagctl`) sharing the same state over `MsgSend`.
* A zero-dependency conformance suite, an independent-client interop test, an
  isolation test, and a scheduling latency probe.

If you enjoyed this, open an issue or PR on the repository.
