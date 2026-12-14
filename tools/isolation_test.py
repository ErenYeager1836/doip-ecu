#!/usr/bin/env python3
"""
Microkernel isolation + local IPC demo against a running QNX 8.0 target.

Uses SSH only to kill/restart the separate uds_core process and to call the
local diagctl utility. The DoIP TCP connection stays open the whole time.

  1. Read VIN over DoIP.
  2. Kill uds_core. doipd stays alive; the next diagnostic request gets a DoIP
     negative acknowledgement 0x8003 / code 0x06 (target unreachable).
  3. Restart uds_core on the QNX target. doipd re-resolves the QNX name
     "uds_ecu" and the SAME TCP connection works again.
  4. Inject a DTC locally with `diagctl inject-dtc` (native QNX MsgSend to
     uds_core); read it remotely over DoIP 0x19 0x02.
  5. Clear it over DoIP 0x14; confirm with 0x19 0x01.
"""
import argparse
import json
import os
import struct
import subprocess
import sys
import time

import doip_ecu_test as T


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=13400)
    ap.add_argument("--qnx-host", default="127.0.0.1")
    ap.add_argument("--ssh-port", type=int, default=2222)
    ap.add_argument("--ssh-key", default=os.path.join(os.path.expanduser("~"), "qnx-runtime", "ssh", "id_ed25519"))
    ap.add_argument("--json")
    args = ap.parse_args()

    ssh = [
        "ssh", "-i", args.ssh_key, "-p", str(args.ssh_port),
        "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
        "-o", "LogLevel=ERROR", "-o", "ConnectTimeout=8",
        f"root@{args.qnx_host}",
    ]

    def qnx(cmd: str) -> str:
        p = subprocess.run(ssh + [cmd], capture_output=True, text=True, timeout=30)
        if p.returncode != 0:
            raise RuntimeError(f"ssh failed ({p.returncode}): {p.stderr.strip()}")
        return p.stdout + p.stderr

    results = []

    def record(name, ok, detail):
        results.append({"name": name, "ok": bool(ok), "detail": detail})
        print(f"[{'PASS' if ok else 'FAIL'}] {len(results):02d} {name} - {detail}", flush=True)

    conn = T.DoipConn(args.host, args.port, timeout=2.0)
    f = T.activate(conn)
    assert f is not None and f[1] == T.PT_ROUTING_ACT_RSP and f[2][4] == 0x10
    uds = T.UdsClient(conn)
    ok_all = True
    try:
        # 1. baseline
        res = uds.transact(b"\x22\xF1\x90")
        ok = res["resp"][:3] == b"\x62\xF1\x90"
        record("baseline ReadDataByIdentifier over DoIP", ok, res["resp"].hex())
        ok_all &= ok

        # 2. kill uds_core; doipd should report target unreachable (NACK 0x06)
        qnx("slay -f uds_core 2>/dev/null; sleep 0.2; true")
        time.sleep(0.3)
        uds.raw_diag(b"\x22\xF1\x90")
        fr = conn.recv_frame(1.0)
        code = None
        if fr is not None and fr[1] == T.PT_DIAG_NACK and len(fr[2]) >= 5:
            code = fr[2][4]
        ok2 = (code == 0x06)
        record("uds_core killed: doipd stays up and returns DoIP NACK 0x8003 code 0x06 (target unreachable)",
               ok2, f"NACK code=0x{code:02X}" if code is not None else f"unexpected frame {fr}")
        ok_all &= ok2

        # 3. restart uds_core, reuse the ORIGINAL connection
        qnx("cd /tmp && rm -f uds_core.log && (./uds_core >/tmp/uds_core.log 2>&1 &) && sleep 0.8 && pidin -F '%N %p' | grep uds_core")
        res = uds.transact(b"\x22\xF1\x90")
        ok = res["resp"][:3] == b"\x62\xF1\x90"
        record("uds_core restarted: doipd reconnects through QNX name service; same TCP connection works",
               ok, f"VIN={res['resp'][3:].decode('ascii', 'replace')} in {res['final_ms']:.2f} ms")
        ok_all &= ok

        # 4. local diagctl injects a DTC -> visible over DoIP
        out = qnx("/tmp/diagctl inject-dtc 0x123456 09").strip()
        res = uds.transact(b"\x19\x02\x01")
        ok = b"\x12\x34\x56\x09" in res["resp"]
        record("diagctl inject-dtc 0x123456 09 via QNX MsgSend is visible over DoIP ReadDTCInformation",
               ok, f"{out}; DoIP 0x19 0x02 -> {res['resp'].hex()}")
        ok_all &= ok

        # 5. clear over DoIP
        res = uds.transact(b"\x14\xFF\xFF\xFF")
        cnt = uds.transact(b"\x19\x01\xFF")
        ok = res["resp"] == b"\x54" and cnt["resp"][4:] == b"\x00\x00"
        record("ClearDiagnosticInformation 0x14 over DoIP; 0x19 0x01 reports 0 DTCs",
               ok, f"0x19 0x01 -> {cnt['resp'].hex()}")
        ok_all &= ok
    finally:
        conn.close()

    summary = {"ok": bool(ok_all), "results": results}
    print(f"\n{sum(1 for r in results if r['ok'])}/{len(results)} isolation checks passed")
    if args.json:
        with open(args.json, "w", encoding="utf-8") as f:
            json.dump(summary, f, indent=2)
    return 0 if ok_all else 1


if __name__ == "__main__":
    raise SystemExit(main())
