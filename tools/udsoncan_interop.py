#!/usr/bin/env python3
"""
Independent-client interoperability test for DoIPlane.

Uses two third-party open-source libraries (not written for this project):
  - doipclient  (https://github.com/jacobschaer/python-doipclient)  ISO 13400-2 transport
  - udsoncan    (https://github.com/pylessard/python-udsoncan)      ISO 14229-1 UDS client

Run inside a virtualenv with:
    pip install doipclient udsoncan
    python tools/udsoncan_interop.py --host 127.0.0.1 --port 13400
"""
import argparse
import json
import struct
import sys
import time

try:
    import udsoncan
    from doipclient import DoIPClient
    from doipclient.connectors import DoIPClientUDSConnector
    from udsoncan.client import Client
    from udsoncan import configs
    from udsoncan.exceptions import NegativeResponseException
    from udsoncan.services import DiagnosticSessionControl, RoutineControl, ECUReset
except ImportError as exc:  # pragma: no cover
    print("Missing dependency: pip install doipclient udsoncan", file=sys.stderr)
    raise SystemExit(2) from exc

ENTITY_ADDR = 0x0100
TESTER_ADDR = 0x0E80
DEFAULT_VIN = "1NX8D0ECU00000001"


def uds_key_from_seed(seed: int) -> int:
    x = (seed ^ 0xA5C35A3C) & 0xFFFFFFFF
    x = (x * 0x9E3779B1 + 0x7F4A7C15) & 0xFFFFFFFF
    x ^= x >> 15
    x = (x * 0x85EBCA6B) & 0xFFFFFFFF
    x ^= x >> 13
    return x & 0xFFFFFFFF


def security_algo(level, seed, params):
    seed_int = int.from_bytes(seed, "big")
    return uds_key_from_seed(seed_int).to_bytes(4, "big")


def as_bytes(value):
    if isinstance(value, bytes):
        return value
    if isinstance(value, str):
        return value.encode("ascii")
    if isinstance(value, (bytearray, list, tuple)):
        return bytes(value)
    return bytes(value)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=13400)
    ap.add_argument("--json")
    args = ap.parse_args()

    results = []

    def check(name, fn):
        t0 = time.perf_counter()
        try:
            detail = fn()
            ok = True
        except Exception as exc:  # noqa: BLE001
            ok = False
            detail = f"{type(exc).__name__}: {exc}"
        ms = (time.perf_counter() - t0) * 1000.0
        results.append({"name": name, "ok": ok, "detail": str(detail or ""), "ms": round(ms, 2)})
        print(f"[{'PASS' if ok else 'FAIL'}] {len(results):02d} {name}" + (f" - {detail}" if detail else ""), flush=True)
        return ok

    print(f"udsoncan/doipclient interop -> {args.host}:{args.port}", flush=True)
    doip = DoIPClient(args.host, ENTITY_ADDR, tcp_port=args.port, udp_port=args.port,
                      client_logical_address=TESTER_ADDR)
    conn = DoIPClientUDSConnector(doip)
    cfg = dict(configs.default_client_config)
    cfg.update({
        "security_algo": security_algo,
        "security_algo_params": None,
        "data_identifiers": {
            0xF190: udsoncan.AsciiCodec(17),
            0xF195: udsoncan.AsciiCodec(8),
            0xF187: udsoncan.AsciiCodec(13),
            0xF186: "B",
            0xD001: udsoncan.AsciiCodec(16),
        },
        "request_timeout": 3.0,
        "p2_timeout": 3.0,
        "p2_star_timeout": 6.0,
        "exception_on_negative_response": True,
        "exception_on_invalid_response": True,
        "exception_on_unexpected_response": True,
    })

    state = {}
    client = Client(conn, config=cfg)
    client.open()
    all_ok = True
    try:
        def t_vin():
            r = client.read_data_by_identifier(0xF190)
            vin = r.service_data.values[0xF190]
            assert vin == DEFAULT_VIN, vin
            state["orig_vin"] = vin
            return f"VIN={vin}"
        all_ok &= check("udsoncan read_data_by_identifier(0xF190) over doipclient", t_vin)

        def t_ext():
            r = client.change_session(DiagnosticSessionControl.Session.extendedDiagnosticSession)
            assert int(r.service_data.session_echo) == 0x03
            assert abs(r.service_data.p2_server_max - 0.050) < 1e-6, r.service_data.p2_server_max
            assert abs(r.service_data.p2_star_server_max - 5.0) < 1e-6, r.service_data.p2_star_server_max
            return f"session=0x03 P2={r.service_data.p2_server_max * 1000:.0f} ms P2*={r.service_data.p2_star_server_max * 1000:.0f} ms"
        all_ok &= check("udsoncan change_session(extended)", t_ext)

        def t_did_multi():
            r = client.read_data_by_identifier([0xF195, 0xF186, 0xF187])
            vals = r.service_data.values
            assert vals[0xF195] == "QNX8.0.1", vals
            sess = vals[0xF186][0] if isinstance(vals[0xF186], tuple) else vals[0xF186]
            assert sess == 0x03, vals
            assert vals[0xF187] == "DOIP-ECU-0001", vals
            return f"F195={vals[0xF195]} F186=0x{sess:02X} F187={vals[0xF187]}"
        all_ok &= check("udsoncan read_data_by_identifier([F195,F186,F187])", t_did_multi)

        def t_dtc():
            n = client.get_number_of_dtc_by_status_mask(0x08)
            assert n.service_data.dtc_count == 2, n.service_data.dtc_count
            r = client.get_dtc_by_status_mask(0x01)
            dtcs = r.service_data.dtcs
            codes = [int(d.id) for d in dtcs]
            assert 0x010203 in codes, codes
            return f"confirmed={n.service_data.dtc_count}, testFailed DTCs={[hex(c) for c in codes]}"
        all_ok &= check("udsoncan get_number_of_dtc_by_status_mask / get_dtc_by_status_mask", t_dtc)

        def t_unlock_write():
            r = client.unlock_security_access(1)
            # The echoed subfunction is sendKey (0x02) for the unlock response.
            assert int(r.service_data.security_level_echo) == 0x02, r.service_data.security_level_echo
            payload = "udsoncan-interop"
            r = client.write_data_by_identifier(0xD001, payload)
            assert int(r.service_data.did_echo) == 0xD001
            r = client.read_data_by_identifier(0xD001)
            got = r.service_data.values[0xD001]
            assert got == payload, got
            return f"unlocked level 1; wrote/read 0xD001={got}"
        all_ok &= check("udsoncan unlock_security_access + write/read 0xD001", t_unlock_write)

        def t_vin_programming():
            client.change_session(DiagnosticSessionControl.Session.programmingSession)
            client.unlock_security_access(1)
            new_vin = "1HGCM82633A000001"
            client.write_data_by_identifier(0xF190, new_vin)
            r = client.read_data_by_identifier(0xF190)
            got = r.service_data.values[0xF190]
            assert got == new_vin, got
            # restore original VIN
            client.write_data_by_identifier(0xF190, state["orig_vin"])
            return f"VIN temporarily set to {new_vin} and restored"
        all_ok &= check("udsoncan programming session: write VIN 0xF190 and restore", t_vin_programming)

        def t_routines():
            client.change_session(DiagnosticSessionControl.Session.extendedDiagnosticSession)
            client.unlock_security_access(1)
            r = client.routine_control(0x0202, RoutineControl.ControlType.startRoutine)
            assert bytes(r.service_data.routine_status_record) == b"\x00"
            t0 = time.perf_counter()
            r = client.routine_control(0x0203, RoutineControl.ControlType.startRoutine)
            dt = (time.perf_counter() - t0) * 1000.0
            assert bytes(r.service_data.routine_status_record) == b"\x00\x03", r.service_data.routine_status_record
            state["selftest_ms"] = dt
            return f"0x0202 pass; 0x0203 pass (3 checks) in {dt:.0f} ms via client NRC-0x78 handling"
        all_ok &= check("udsoncan routine_control 0x0202 and pending self-test 0x0203", t_routines)

        def t_clear_reset():
            client.clear_dtc(0xFFFFFF)
            n = client.get_number_of_dtc_by_status_mask(0xFF)
            assert n.service_data.dtc_count == 0, n.service_data.dtc_count
            r = client.ecu_reset(ECUReset.ResetType.hardReset)
            assert int(r.service_data.reset_type_echo) == 0x01
            r = client.read_data_by_identifier(0xF186)
            sess = r.service_data.values[0xF186]
            sess = sess[0] if isinstance(sess, tuple) else sess
            assert sess == 0x01, sess
            return "clear_dtc -> count 0; ecu_reset(hard) -> session back to default"
        all_ok &= check("udsoncan clear_dtc + ecu_reset(hard) + session check", t_clear_reset)
    finally:
        try:
            client.close()
        except Exception:  # noqa: BLE001
            pass
        try:
            doip.close()
        except Exception:  # noqa: BLE001
            pass

    passed = sum(1 for r in results if r["ok"])
    summary = {"client": "udsoncan+doipclient", "passed": passed, "total": len(results),
               "ok": bool(all_ok and passed == len(results)), "results": results}
    print(f"\n{passed}/{len(results)} independent-client checks passed", flush=True)
    if args.json:
        with open(args.json, "w", encoding="utf-8") as f:
            json.dump(summary, f, indent=2)
    return 0 if summary["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
