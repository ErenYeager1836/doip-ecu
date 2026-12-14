#!/usr/bin/env python3
"""
Latency probe for DoIPlane - measures UDS-over-DoIP response times end to end.

  python3 tools/latency_probe.py --host 127.0.0.1 --port 13400 --count 200

Prints p50/p95/p99/max in milliseconds and verifies every response fits the
ECU's advertised P2Server_max (50 ms). Optionally runs N pending self-tests
to measure the NRC 0x78 (RCRRP) response latency against P2.
"""
import argparse
import json
import statistics
import sys
import time

import doip_ecu_test as T


def pct(values, p):
    if not values:
        return float("nan")
    ordered = sorted(values)
    k = max(0, min(len(ordered) - 1, int(round((p / 100.0) * (len(ordered) - 1)))))
    return ordered[k]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=13400)
    ap.add_argument("--count", type=int, default=200)
    ap.add_argument("--selftest", type=int, default=0, help="number of pending self-test runs")
    ap.add_argument("--json")
    args = ap.parse_args()

    conn = T.DoipConn(args.host, args.port, timeout=3.0)
    f = T.activate(conn, tester_sa=T.TESTER_ADDR)
    if f is None or f[1] != T.PT_ROUTING_ACT_RSP or f[2][4] != 0x10:
        print("routing activation failed", file=sys.stderr)
        return 2
    uds = T.UdsClient(conn)
    totals, acks = [], []
    failures = 0
    try:
        for i in range(args.count):
            try:
                res = uds.transact(b"\x22\xF1\x90", timeout=2.0)
                if res["resp"][:3] != b"\x62\xF1\x90":
                    failures += 1
                    continue
                totals.append(res["final_ms"])
                acks.append(res["ack_ms"])
            except Exception as exc:  # noqa: BLE001
                failures += 1
                print(f"request {i} failed: {exc}", file=sys.stderr)
        rcrrp = []
        final_ms = []
        if args.selftest > 0:
            # Enter extended session and unlock once.
            uds.transact(b"\x10\x03")
            r = uds.transact(b"\x27\x01")
            seed = int.from_bytes(r["resp"][2:6], "big")
            key = T.uds_key_from_seed(seed).to_bytes(4, "big")
            uds.transact(b"\x27\x02" + key)
            for i in range(args.selftest):
                res = uds.transact(b"\x31\x01\x02\x03", timeout=6.0, allow_pending=True)
                if not res["pending"] or res["resp"] != bytes.fromhex("710102030003"):
                    failures += 1
                    continue
                rcrrp.append(res["rcrrp_ms"])
                final_ms.append(res["final_ms"])
                # Keep the extended session alive while iterating.
                if i + 1 < args.selftest:
                    uds.transact(b"\x3E\x00")
    finally:
        conn.close()

    def summarize(vals):
        if not vals:
            return None
        return {
            "n": len(vals),
            "min_ms": round(min(vals), 3),
            "p50_ms": round(statistics.median(vals), 3),
            "p95_ms": round(pct(vals, 95), 3),
            "p99_ms": round(pct(vals, 99), 3),
            "max_ms": round(max(vals), 3),
            "mean_ms": round(statistics.mean(vals), 3),
        }

    norm = summarize(totals)
    ack = summarize(acks)
    rr = summarize(rcrrp)
    st = summarize(final_ms)
    summary = {
        "target": f"{args.host}:{args.port}",
        "count": args.count,
        "failures": failures,
        "udd_round_trip": norm,
        "doip_ack": ack,
        "rcrrp_0x78": rr,
        "selftest_final": st,
        "p2_budget_ms": 50.0,
        "p2_met": False,
    }
    p2_met = True
    if norm is None or norm["max_ms"] > 50.0:
        p2_met = False
    if rr is not None and rr["max_ms"] > 50.0:
        p2_met = False
    summary["p2_met"] = p2_met and failures == 0
    print(f"latency probe {summary['target']} count={args.count} failures={failures}")
    if norm:
        print(f"  UDS round trip : p50={norm['p50_ms']:.3f} ms  p95={norm['p95_ms']:.3f} ms  "
              f"p99={norm['p99_ms']:.3f} ms  max={norm['max_ms']:.3f} ms")
        print(f"  DoIP ACK       : p50={ack['p50_ms']:.3f} ms  p99={ack['p99_ms']:.3f} ms  max={ack['max_ms']:.3f} ms")
    if rr:
        print(f"  RCRRP (0x78)   : p50={rr['p50_ms']:.3f} ms  p99={rr['p99_ms']:.3f} ms  max={rr['max_ms']:.3f} ms")
        print(f"  self-test final: p50={st['p50_ms']:.1f} ms  max={st['max_ms']:.1f} ms (budget 5000 ms)")
    print(f"  P2Server_max budget 50 ms: {'MET' if summary['p2_met'] else 'MISSED'}")
    if args.json:
        with open(args.json, "w", encoding="utf-8") as f:
            json.dump(summary, f, indent=2)
    return 0 if summary["p2_met"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
