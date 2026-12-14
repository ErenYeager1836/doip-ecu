#!/usr/bin/env python3
"""
DoIPlane conformance suite - zero-dependency ISO 13400-2 + ISO 14229-1 tester.

Usage:
    python3 tools/doip_ecu_test.py --host 127.0.0.1 --port 13400
    python3 tools/doip_ecu_test.py --alive-only --alive-interval-ms 500

Every check prints PASS/FAIL. Exit status is 0 only if every check passes.
The suite is used against both the Linux host simulator and the QNX 8.0 target.
"""
import argparse
import json
import socket
import struct
import sys
import time

# ---------------------------------------------------------------------------
# Protocol constants (ISO 13400-2 / ISO 14229-1)
# ---------------------------------------------------------------------------
PT_GENERIC_NACK = 0x0000
PT_VEHICLE_ID_REQ = 0x0001
PT_VEHICLE_ID_REQ_EID = 0x0002
PT_VEHICLE_ID_REQ_VIN = 0x0003
PT_VEHICLE_ANNOUNCE = 0x0004
PT_ROUTING_ACT_REQ = 0x0005
PT_ROUTING_ACT_RSP = 0x0006
PT_ALIVE_CHECK_REQ = 0x0007
PT_ALIVE_CHECK_RSP = 0x0008
PT_ENTITY_STATUS_REQ = 0x4001
PT_ENTITY_STATUS_RSP = 0x4002
PT_POWER_MODE_REQ = 0x4003
PT_POWER_MODE_RSP = 0x4004
PT_DIAG_MESSAGE = 0x8001
PT_DIAG_ACK = 0x8002
PT_DIAG_NACK = 0x8003

ENTITY_ADDR = 0x0100
TESTER_ADDR = 0x0E80
DEFAULT_VIN = "1NX8D0ECU00000001"
MAX_PAYLOAD = 16384
MAX_CONNS = 4
P2_MS = 50.0
P2_STAR_MS = 5000.0


def uds_key_from_seed(seed: int) -> int:
    """Mirror of uds_key_from_seed() in target/common/uds_engine.c."""
    x = (seed ^ 0xA5C35A3C) & 0xFFFFFFFF
    x = (x * 0x9E3779B1 + 0x7F4A7C15) & 0xFFFFFFFF
    x ^= x >> 15
    x = (x * 0x85EBCA6B) & 0xFFFFFFFF
    x ^= x >> 13
    return x & 0xFFFFFFFF


def header(pt: int, length: int, version: int = 0x02, inverse: int = None) -> bytes:
    if inverse is None:
        inverse = (~version) & 0xFF
    return bytes([version, inverse]) + struct.pack("!HI", pt, length)


def frame(pt: int, payload: bytes = b"", version: int = 0x02,
          inverse: int = None, length: int = None) -> bytes:
    if length is None:
        length = len(payload)
    return header(pt, length, version, inverse) + payload


class DoipConn:
    """One TCP_DATA socket with a small receive buffer."""

    def __init__(self, host: str, port: int, timeout: float = 2.0):
        self.host = host
        self.port = port
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.buf = b""
        self.closed = False

    def send_raw(self, data: bytes):
        self.sock.sendall(data)

    def send(self, pt: int, payload: bytes = b"", version: int = 0x02,
             inverse: int = None, length: int = None):
        self.send_raw(frame(pt, payload, version, inverse, length))

    def recv_frame(self, timeout: float = 1.0, allow_closed: bool = False):
        """Return (version, pt, payload) or None on timeout/close."""
        deadline = time.monotonic() + timeout
        while True:
            if len(self.buf) >= 8:
                version, inverse, pt, plen = struct.unpack("!BBHI", self.buf[:8])
                if len(self.buf) >= 8 + plen:
                    payload = self.buf[8:8 + plen]
                    self.buf = self.buf[8 + plen:]
                    return version, pt, payload
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return None
            self.sock.settimeout(max(0.01, min(remaining, 0.5)))
            try:
                chunk = self.sock.recv(65536)
            except socket.timeout:
                continue
            except (ConnectionResetError, BrokenPipeError, OSError):
                self.closed = True
                if allow_closed:
                    return None
                return None
            if not chunk:
                self.closed = True
                return None
            self.buf += chunk

    def expect_closed(self, timeout: float = 1.0) -> bool:
        """Drain until the peer closes; return True if EOF/reset observed."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self.sock.settimeout(max(0.01, deadline - time.monotonic()))
            try:
                data = self.sock.recv(4096)
            except socket.timeout:
                return False
            except (ConnectionResetError, BrokenPipeError, OSError):
                self.closed = True
                return True
            if not data:
                self.closed = True
                return True
            self.buf += data
        return False

    def close(self):
        if not self.closed:
            try:
                self.sock.close()
            except OSError:
                pass
        self.closed = True


def activate(conn: DoipConn, tester_sa: int = TESTER_ADDR, act_type: int = 0x00,
             reserved: bytes = b"\x00\x00\x00\x00", version: int = 0x02):
    conn.send(PT_ROUTING_ACT_REQ, struct.pack("!HB", tester_sa, act_type) + reserved,
              version=version)
    return conn.recv_frame(1.0)


class UdsClient:
    """UDS-over-DoIP helper on top of an activated DoipConn."""

    def __init__(self, conn: DoipConn, tester_sa: int = TESTER_ADDR,
                 entity_addr: int = ENTITY_ADDR):
        self.conn = conn
        self.tester_sa = tester_sa
        self.entity_addr = entity_addr

    def _recv_diag(self, timeout: float):
        """Read until a 0x8001 diagnostic response; returns (uds, t_ms, other)."""
        t0 = time.perf_counter()
        others = []
        while True:
            left = timeout - (time.perf_counter() - t0)
            if left <= 0:
                raise TimeoutError("timed out waiting for 0x8001")
            f = self.conn.recv_frame(left)
            if f is None:
                raise TimeoutError("connection closed waiting for 0x8001")
            _, pt, payload = f
            if pt == PT_DIAG_MESSAGE:
                if len(payload) < 4:
                    raise AssertionError("short diagnostic message")
                sa, ta = struct.unpack("!HH", payload[:4])
                assert sa == self.entity_addr, f"response SA 0x{sa:04X} != entity"
                assert ta == self.tester_sa, f"response TA 0x{ta:04X} != tester"
                return payload[4:], (time.perf_counter() - t0) * 1000.0, others
            if pt == PT_DIAG_ACK:
                others.append(("ack", payload))
                continue
            if pt == PT_DIAG_NACK:
                others.append(("nack", payload))
                raise AssertionError(f"DoIP diagnostic NACK: {payload.hex()}")
            if pt == PT_ALIVE_CHECK_REQ:
                others.append(("alive_req", payload))
                self.conn.send(PT_ALIVE_CHECK_RSP, struct.pack("!H", self.tester_sa))
                continue
            others.append(("other", pt))

    def transact(self, uds: bytes, timeout: float = 2.0,
                 target: int = None, allow_pending: bool = False):
        """Send one UDS request and return a result dict.

        result = {resp, ack_ms, first_ms, final_ms, rcrrp_ms, pending, acks}
        For a normal request: resp is the final UDS response and final_ms is
        measured from request transmission.
        For a pending request (allow_pending=True): resp is the 0x78 response,
        rcrrp_ms is the time to it, final is the eventual final response and
        final_ms is measured from request transmission.
        """
        if target is None:
            target = self.entity_addr
        payload = struct.pack("!HH", self.tester_sa, target) + uds
        t0 = time.perf_counter()
        self.conn.send(PT_DIAG_MESSAGE, payload)
        # Wait for the positive acknowledgement first.
        ack_ms = None
        while ack_ms is None:
            left = timeout - (time.perf_counter() - t0)
            if left <= 0:
                raise TimeoutError("no DoIP ACK")
            f = self.conn.recv_frame(left)
            if f is None:
                raise TimeoutError("closed before ACK")
            _, pt, p = f
            if pt == PT_DIAG_ACK:
                assert len(p) >= 5 and p[4] == 0x00, f"bad ACK {p.hex()}"
                sa, ta = struct.unpack("!HH", p[:4])
                assert sa == self.entity_addr and ta == self.tester_sa, \
                    f"ACK addresses SA=0x{sa:04X} TA=0x{ta:04X}"
                ack_ms = (time.perf_counter() - t0) * 1000.0
            elif pt == PT_DIAG_MESSAGE:
                # Response without ACK is a protocol violation.
                raise AssertionError("diagnostic response arrived before ACK")
            elif pt == PT_DIAG_NACK:
                raise AssertionError(f"DoIP NACK {p.hex()}")
            elif pt == PT_ALIVE_CHECK_REQ:
                self.conn.send(PT_ALIVE_CHECK_RSP, struct.pack("!H", self.tester_sa))
            else:
                raise AssertionError(f"unexpected frame 0x{pt:04X} before ACK")

        t_first = time.perf_counter()
        resp, _, others = self._recv_diag(timeout)
        first_ms = (time.perf_counter() - t0) * 1000.0
        rcrrp_ms = None
        pending = False
        final_resp = resp
        final_ms = first_ms
        if len(resp) == 3 and resp[0] == 0x7F and resp[2] == 0x78:
            pending = True
            rcrrp_ms = first_ms
            if not allow_pending:
                raise AssertionError(f"unexpected response pending for {uds.hex()}")
            final_resp = None
            while final_resp is None:
                left = timeout - (time.perf_counter() - t0)
                if left <= 0:
                    raise TimeoutError("no final response after 0x78")
                f = self.conn.recv_frame(left)
                if f is None:
                    raise TimeoutError("closed after 0x78")
                _, pt, p = f
                if pt == PT_ALIVE_CHECK_REQ:
                    self.conn.send(PT_ALIVE_CHECK_RSP, struct.pack("!H", self.tester_sa))
                    continue
                if pt == PT_DIAG_MESSAGE and len(p) >= 4:
                    final_resp = p[4:]
                    final_ms = (time.perf_counter() - t0) * 1000.0
                    break
                if pt == PT_DIAG_ACK:
                    # ACK of some later message (e.g. the busy probe); collect it.
                    others.append(("ack", p))
                    continue
        return {
            "resp": final_resp,
            "first_resp": resp,
            "ack_ms": ack_ms,
            "first_ms": first_ms,
            "final_ms": final_ms,
            "rcrrp_ms": rcrrp_ms,
            "pending": pending,
            "acks": others,
            "raw_count": len(others),
        }

    def raw_diag(self, uds: bytes, target: int = None, sa: int = None):
        if target is None:
            target = self.entity_addr
        if sa is None:
            sa = self.tester_sa
        self.conn.send(PT_DIAG_MESSAGE, struct.pack("!HH", sa, target) + uds)


# ---------------------------------------------------------------------------
# Test runner
# ---------------------------------------------------------------------------
class Runner:
    def __init__(self, host, port, quiet=False):
        self.host = host
        self.port = port
        self.quiet = quiet
        self.results = []
        self.t_start = time.monotonic()
        self.latencies = []

    def check(self, name: str, fn, detail: str = ""):
        t0 = time.perf_counter()
        try:
            info = fn()
            ok = True
            msg = detail
            if isinstance(info, tuple) and len(info) == 2:
                ok, msg = info
            elif isinstance(info, str):
                msg = info
            elif info is not None:
                msg = str(info)
        except Exception as exc:  # noqa: BLE001 - test harness reports everything
            ok = False
            msg = f"{type(exc).__name__}: {exc}"
        dur_ms = (time.perf_counter() - t0) * 1000.0
        self.results.append({"name": name, "ok": bool(ok), "detail": msg, "ms": round(dur_ms, 3)})
        if not self.quiet:
            status = "PASS" if ok else "FAIL"
            line = f"[{status}] {len(self.results):02d} {name}"
            if msg:
                line += f" - {msg}"
            print(line, flush=True)
        if not ok:
            raise AssertionError(f"{name}: {msg}")

    def new_conn(self, timeout=2.0):
        return DoipConn(self.host, self.port, timeout=timeout)

    def activated(self, tester_sa=TESTER_ADDR, version=0x02):
        c = self.new_conn()
        f = activate(c, tester_sa=tester_sa, version=version)
        assert f is not None, "no routing activation response"
        _, pt, p = f
        assert pt == PT_ROUTING_ACT_RSP and len(p) == 9, f"bad routing response pt=0x{pt:04X} len={len(p)}"
        csa, esa, code = struct.unpack("!HHB", p[:5])
        assert csa == tester_sa and esa == ENTITY_ADDR and code == 0x10, \
            f"activation rejected code=0x{code:02X}"
        return c


def udp_exchange(host, port, payload: bytes, timeout: float = 0.5, sock=None):
    own = sock is None
    if own:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.settimeout(timeout)
    try:
        sock.sendto(payload, (host, port))
        try:
            data, _ = sock.recvfrom(65535)
            return data
        except socket.timeout:
            return None
    finally:
        if own:
            sock.close()


def expect_neg(resp: bytes, sid: int, nrc: int):
    assert resp == bytes([0x7F, sid, nrc]), f"expected 7F {sid:02X} {nrc:02X}, got {resp.hex().upper()}"
    return f"7F {sid:02X} {nrc:02X}"


# ---------------------------------------------------------------------------
# Suite A: UDP entity discovery
# ---------------------------------------------------------------------------
def run_udp_suite(r: Runner):
    def t_vehicle_id():
        data = udp_exchange(r.host, r.port, frame(PT_VEHICLE_ID_REQ))
        assert data is not None, "no UDP vehicle identification response"
        assert len(data) == 8 + 33, f"announcement length {len(data)}"
        ver, inv, pt, plen = struct.unpack("!BBHI", data[:8])
        assert ver == 0x02 and inv == 0xFD and pt == PT_VEHICLE_ANNOUNCE and plen == 33
        body = data[8:]
        vin = body[:17].decode("ascii")
        la = struct.unpack("!H", body[17:19])[0]
        eid, gid = body[19:25], body[25:31]
        far, sync = body[31], body[32]
        assert la == ENTITY_ADDR, f"logical address 0x{la:04X}"
        assert far == 0x00 and sync == 0x00
        run_udp_suite.state["vin"] = vin
        run_udp_suite.state["eid"] = eid
        return f"VIN={vin} EID={eid.hex()} GID={gid.hex()} LA=0x{la:04X}"
    r.check("UDP vehicle identification request (0x0001) -> announcement (0x0004, 33 bytes)", t_vehicle_id)

    def t_vehicle_eid_match():
        eid = run_udp_suite.state["eid"]
        data = udp_exchange(r.host, r.port, frame(PT_VEHICLE_ID_REQ_EID, eid))
        assert data is not None and struct.unpack("!H", data[2:4])[0] == PT_VEHICLE_ANNOUNCE
        return "matching EID answered"
    r.check("UDP vehicle identification by matching EID (0x0002)", t_vehicle_eid_match)

    def t_vehicle_eid_other():
        data = udp_exchange(r.host, r.port, frame(PT_VEHICLE_ID_REQ_EID, b"\x99" * 6), timeout=0.25)
        assert data is None, "non-matching EID must be ignored"
        return "ignored in 250 ms"
    r.check("UDP vehicle identification by different EID is ignored", t_vehicle_eid_other)

    def t_vehicle_vin_match():
        vin = run_udp_suite.state["vin"].encode("ascii")
        data = udp_exchange(r.host, r.port, frame(PT_VEHICLE_ID_REQ_VIN, vin))
        assert data is not None and struct.unpack("!H", data[2:4])[0] == PT_VEHICLE_ANNOUNCE
        return "matching VIN answered"
    r.check("UDP vehicle identification by matching VIN (0x0003)", t_vehicle_vin_match)

    def t_vehicle_vin_other():
        data = udp_exchange(r.host, r.port, frame(PT_VEHICLE_ID_REQ_VIN, b"1HGCM82633A000001"), timeout=0.25)
        assert data is None, "non-matching VIN must be ignored"
        return "ignored in 250 ms"
    r.check("UDP vehicle identification by different VIN is ignored", t_vehicle_vin_other)

    def t_entity_status():
        data = udp_exchange(r.host, r.port, frame(PT_ENTITY_STATUS_REQ))
        assert data is not None
        ver, inv, pt, plen = struct.unpack("!BBHI", data[:8])
        assert pt == PT_ENTITY_STATUS_RSP and plen == 7, f"pt=0x{pt:04X} plen={plen}"
        node, mcts, ncts, maxdata = struct.unpack("!BBBI", data[8:15])
        assert node == 0x01 and mcts == MAX_CONNS and maxdata == MAX_PAYLOAD, \
            f"node={node} mcts={mcts} maxdata={maxdata}"
        run_udp_suite.state["ncts"] = ncts
        return f"node=0x{node:02X} max_sockets={mcts} open={ncts} max_data={maxdata}"
    r.check("UDP entity status request (0x4001) -> node=0x01, 4 sockets, 16384-byte max", t_entity_status)

    def t_power_mode():
        data = udp_exchange(r.host, r.port, frame(PT_POWER_MODE_REQ))
        assert data is not None
        pt = struct.unpack("!H", data[2:4])[0]
        assert pt == PT_POWER_MODE_RSP and data[8] == 0x01, f"power mode {data.hex()}"
        return "diagnostic power mode = ready (0x01)"
    r.check("UDP diagnostic power mode request (0x4003) -> ready (0x01)", t_power_mode)

    def t_udp_diag_nack():
        payload = struct.pack("!HH", TESTER_ADDR, ENTITY_ADDR) + b"\x22\xF1\x90"
        data = udp_exchange(r.host, r.port, frame(PT_DIAG_MESSAGE, payload))
        assert data is not None and struct.unpack("!H", data[2:4])[0] == PT_GENERIC_NACK and data[8] == 0x01
        return "generic header NACK 0x01 (unknown payload type on UDP)"
    r.check("UDP diagnostic message (TCP-only) rejected with header NACK 0x01", t_udp_diag_nack)


run_udp_suite.state = {}


# ---------------------------------------------------------------------------
# Suite B: DoIP TCP state machine and error handling
# ---------------------------------------------------------------------------
def run_tcp_doip_suite(r: Runner):
    def t_activation():
        c = r.new_conn()
        try:
            f = activate(c)
            assert f is not None
            ver, pt, p = f
            assert pt == PT_ROUTING_ACT_RSP and ver == 0x02 and len(p) == 9
            csa, esa, code = struct.unpack("!HHB", p[:5])
            assert p[5:] == b"\x00\x00\x00\x00", "reserved bytes not zero"
            assert csa == TESTER_ADDR and esa == ENTITY_ADDR and code == 0x10
            return f"SA=0x{csa:04X} entity=0x{esa:04X} code=0x{code:02X}"
        finally:
            c.close()
    r.check("TCP routing activation request (0x0005) accepted with code 0x10", t_activation)

    def t_activation_idempotent():
        c = r.activated()
        try:
            f = activate(c)
            assert f is not None and f[2][4] == 0x10
            return "same SA on same socket accepted again"
        finally:
            c.close()
    r.check("TCP routing activation is idempotent for the same SA on the same socket", t_activation_idempotent)

    def t_activation_unknown_sa():
        c = r.new_conn()
        try:
            f = activate(c, tester_sa=0x0123)
            assert f is not None and f[1] == PT_ROUTING_ACT_RSP and f[2][4] == 0x00, f"resp={f}"
            assert c.expect_closed(), "socket must close after code 0x00"
            return "code 0x00, socket closed"
        finally:
            c.close()
    r.check("Routing activation with unknown tester SA -> code 0x00 and close", t_activation_unknown_sa)

    def t_activation_bad_type():
        c = r.new_conn()
        try:
            f = activate(c, tester_sa=0x0E81, act_type=0x05)
            assert f is not None and f[1] == PT_ROUTING_ACT_RSP and f[2][4] == 0x06, f"resp={f}"
            assert c.expect_closed(), "socket must close after code 0x06"
            return "code 0x06, socket closed"
        finally:
            c.close()
    r.check("Routing activation with unsupported activation type -> code 0x06 and close", t_activation_bad_type)

    def t_activation_bad_length():
        c = r.new_conn()
        try:
            c.send(PT_ROUTING_ACT_REQ, b"\x0E\x80\x00\x00\x00")
            f = c.recv_frame(1.0)
            assert f is not None and f[1] == PT_GENERIC_NACK and f[2] == b"\x04", f"resp={f}"
            assert c.expect_closed()
            return "generic NACK 0x04, socket closed"
        finally:
            c.close()
    r.check("Routing activation with 5-byte payload -> generic NACK 0x04 and close", t_activation_bad_length)

    def t_bad_inverse():
        c = r.new_conn()
        try:
            c.send_raw(header(PT_VEHICLE_ID_REQ, 0, version=0x02, inverse=0x00))
            f = c.recv_frame(1.0)
            assert f is not None and f[1] == PT_GENERIC_NACK and f[2] == b"\x00", f"resp={f}"
            assert c.expect_closed()
            return "generic NACK 0x00, socket closed"
        finally:
            c.close()
    r.check("DoIP header with bad inverse version -> generic NACK 0x00 and close", t_bad_inverse)

    def t_bad_version():
        c = r.new_conn()
        try:
            c.send_raw(header(PT_VEHICLE_ID_REQ, 0, version=0x04))
            f = c.recv_frame(1.0)
            assert f is not None and f[1] == PT_GENERIC_NACK and f[2] == b"\x00", f"resp={f}"
            assert c.expect_closed()
            return "generic NACK 0x00, socket closed"
        finally:
            c.close()
    r.check("DoIP header with unsupported protocol version (0x04) -> generic NACK 0x00 and close", t_bad_version)

    def t_unknown_payload_keeps_open():
        c = r.activated()
        try:
            c.send(0x1234)
            f = c.recv_frame(1.0)
            assert f is not None and f[1] == PT_GENERIC_NACK and f[2] == b"\x01", f"resp={f}"
            # Connection stays usable: power mode request still answered.
            c.send(PT_POWER_MODE_REQ)
            f2 = c.recv_frame(1.0)
            assert f2 is not None and f2[1] == PT_POWER_MODE_RSP and f2[2] == b"\x01"
            return "generic NACK 0x01; connection still serves 0x4003"
        finally:
            c.close()
    r.check("Unknown TCP payload type -> generic NACK 0x01, connection stays open", t_unknown_payload_keeps_open)

    def t_diag_before_activation():
        c = r.new_conn()
        try:
            uds = UdsClient(c)
            uds.raw_diag(b"\x22\xF1\x90")
            f = c.recv_frame(1.0)
            assert f is not None and f[1] == PT_DIAG_NACK, f"resp={f}"
            sa, ta, nack = struct.unpack("!HHB", f[2][:5])
            assert nack == 0x02, f"nack=0x{nack:02X}"
            assert c.expect_closed(), "socket must close after NACK 0x02"
            return "diagnostic NACK 0x02, socket closed"
        finally:
            c.close()
    r.check("Diagnostic message before routing activation -> NACK 0x02 and close", t_diag_before_activation)

    def t_unknown_target():
        c = r.activated()
        try:
            uds = UdsClient(c)
            uds.raw_diag(b"\x22\xF1\x90", target=0x0200)
            f = c.recv_frame(1.0)
            assert f is not None and f[1] == PT_DIAG_NACK, f"resp={f}"
            sa, ta, nack = struct.unpack("!HHB", f[2][:5])
            assert sa == ENTITY_ADDR and ta == TESTER_ADDR and nack == 0x03, \
                f"SA=0x{sa:04X} TA=0x{ta:04X} nack=0x{nack:02X}"
            # Still usable afterwards.
            res = uds.transact(b"\x22\xF1\x90")
            assert res["resp"][0] == 0x62
            return "diagnostic NACK 0x03; socket stays usable"
        finally:
            c.close()
    r.check("Diagnostic message to unknown target address -> NACK 0x03, socket stays open", t_unknown_target)

    def t_oversize_header():
        c = r.new_conn()
        try:
            c.send_raw(header(PT_DIAG_MESSAGE, MAX_PAYLOAD + 1))
            f = c.recv_frame(1.0)
            assert f is not None and f[1] == PT_GENERIC_NACK and f[2] == b"\x02", f"resp={f}"
            assert c.expect_closed()
            return "generic NACK 0x02, socket closed"
        finally:
            c.close()
    r.check("DoIP payload length above 16384 -> generic NACK 0x02 and close", t_oversize_header)

    def t_duplicate_sa_and_slots():
        conns = []
        try:
            c1 = r.activated(TESTER_ADDR)
            conns.append(c1)
            # Second socket with the same SA -> 0x03, closed; c1 keeps working.
            c_dup = r.new_conn()
            f = activate(c_dup, tester_sa=TESTER_ADDR)
            assert f is not None and f[1] == PT_ROUTING_ACT_RSP and f[2][4] == 0x03, f"resp={f}"
            assert c_dup.expect_closed()
            c_dup.close()
            res = UdsClient(c1).transact(b"\x22\xF1\x90")
            assert res["resp"][0] == 0x62, "original route broken by duplicate attempt"
            # Fill remaining slots with different SAs.
            for sa in (0x0E81, 0x0E82, 0x0E83):
                c = r.activated(sa)
                conns.append(c)
            # Fifth active routing attempt is denied with 0x01 because all 4
            # TCP_DATA sockets are registered and active.
            c5 = r.new_conn()
            f = activate(c5, tester_sa=0x0E84)
            assert f is not None and f[1] == PT_ROUTING_ACT_RSP and f[2][4] == 0x01, f"resp={f}"
            assert c5.expect_closed()
            c5.close()
            # Entity status now reports 4 open sockets.
            data = udp_exchange(r.host, r.port, frame(PT_ENTITY_STATUS_REQ))
            assert data is not None and struct.unpack("!BBBI", data[8:15])[1:] == (MAX_CONNS, MAX_CONNS, MAX_PAYLOAD)
            return "duplicate SA -> 0x03; 4 concurrent sockets; 5th -> 0x01"
        finally:
            for c in conns:
                c.close()
    r.check("Concurrent TCP_DATA sockets: duplicate SA 0x03, max 4 active, 5th denied 0x01", t_duplicate_sa_and_slots)

    def t_sa_mismatch_on_active_socket():
        c = r.activated(0x0E80)
        try:
            f = activate(c, tester_sa=0x0E81)
            assert f is not None and f[1] == PT_ROUTING_ACT_RSP and f[2][4] == 0x02, f"resp={f}"
            assert c.expect_closed()
            return "code 0x02, socket closed"
        finally:
            c.close()
    r.check("Second activation with a different SA on an active socket -> code 0x02 and close", t_sa_mismatch_on_active_socket)

    def t_diag_sa_mismatch():
        c = r.activated(0x0E80)
        try:
            UdsClient(c, tester_sa=0x0E81).raw_diag(b"\x22\xF1\x90")
            f = c.recv_frame(1.0)
            assert f is not None and f[1] == PT_DIAG_NACK, f"resp={f}"
            nack = f[2][4]
            assert nack == 0x02, f"nack=0x{nack:02X}"
            assert c.expect_closed()
            return "diagnostic NACK 0x02, socket closed"
        finally:
            c.close()
    r.check("Diagnostic message with SA different from activated route -> NACK 0x02 and close", t_diag_sa_mismatch)

    def t_pipelined_frames():
        c = r.activated()
        try:
            # Two DoIP frames in a single TCP write (entity status + power mode).
            blob = frame(PT_ENTITY_STATUS_REQ) + frame(PT_POWER_MODE_REQ)
            c.send_raw(blob)
            got = []
            for _ in range(2):
                f = c.recv_frame(1.0)
                assert f is not None, "missing pipelined response"
                got.append(f[1])
            assert got == [PT_ENTITY_STATUS_RSP, PT_POWER_MODE_RSP], f"responses {got}"
            return "two frames in one TCP segment answered in order"
        finally:
            c.close()
    r.check("Two DoIP frames coalesced in one TCP segment are both processed", t_pipelined_frames)

    def t_tcp_vehicle_id():
        c = r.new_conn()
        try:
            c.send(PT_VEHICLE_ID_REQ)
            f = c.recv_frame(1.0)
            assert f is not None and f[1] == PT_VEHICLE_ANNOUNCE and len(f[2]) == 33
            return "announcement returned over TCP"
        finally:
            c.close()
    r.check("Vehicle identification request over TCP returns announcement", t_tcp_vehicle_id)


# ---------------------------------------------------------------------------
# Suite C: UDS services over DoIP
# ---------------------------------------------------------------------------
def run_uds_suite(r: Runner):
    state = {}

    c = r.activated()
    uds = UdsClient(c)
    try:
        def t_read_vin():
            res = uds.transact(b"\x22\xF1\x90")
            assert res["ack_ms"] is not None and res["ack_ms"] < 50.0, f"ACK took {res['ack_ms']} ms"
            assert res["resp"][0] == 0x62 and res["resp"][1:3] == b"\xF1\x90"
            assert len(res["resp"]) == 20
            vin = res["resp"][3:].decode("ascii")
            assert vin == DEFAULT_VIN, f"VIN={vin}"
            state["orig_vin"] = vin
            r.latencies.append(("0x22 ReadDataByIdentifier (VIN)", res["final_ms"]))
            return f"VIN={vin} ack={res['ack_ms']:.2f} ms total={res['final_ms']:.2f} ms"
        r.check("UDS 0x22 ReadDataByIdentifier F190 (VIN)", t_read_vin)

        def t_read_multi():
            res = uds.transact(b"\x22\xF1\x87\xF1\x8C\xF1\x95\xF1\x86")
            resp = res["resp"]
            assert resp[0] == 0x62
            # parse DID pairs
            i = 1
            got = {}
            while i < len(resp):
                did = struct.unpack("!H", resp[i:i + 2])[0]
                i += 2
                # lengths known for these DIDs
                ln = {0xF187: 13, 0xF18C: 16, 0xF195: 8, 0xF186: 1}[did]
                got[did] = resp[i:i + ln]
                i += ln
            assert got[0xF186] == b"\x01", "active session should be default (0x01)"
            assert got[0xF195] == b"QNX8.0.1"
            assert got[0xF187] == b"DOIP-ECU-0001"
            return f"F187={got[0xF187].decode()} F195={got[0xF195].decode()} session=0x{got[0xF186][0]:02X}"
        r.check("UDS 0x22 ReadDataByIdentifier with four DIDs in one request", t_read_multi)

        def t_read_bad():
            assert expect_neg(uds.transact(b"\x22\x12\x34")["resp"], 0x22, 0x31) == "7F 22 31"
            assert expect_neg(uds.transact(b"\x22\xF1")["resp"], 0x22, 0x13) == "7F 22 13"
            return "unknown DID -> 0x31, odd length -> 0x13"
        r.check("UDS 0x22 error paths (unknown DID 0x31, malformed length 0x13)", t_read_bad)

        def t_unknown_sid():
            return expect_neg(uds.transact(b"\x99\x00")["resp"], 0x99, 0x11)
        r.check("Unknown UDS service 0x99 -> NRC 0x11 serviceNotSupported", t_unknown_sid)

        def t_extended():
            res = uds.transact(b"\x10\x03")
            assert res["resp"] == bytes.fromhex("5003003201F4"), res["resp"].hex()
            r.latencies.append(("0x10 DiagnosticSessionControl", res["final_ms"]))
            res2 = uds.transact(b"\x22\xF1\x86")
            assert res2["resp"] == bytes.fromhex("62F18603"), res2["resp"].hex()
            assert expect_neg(uds.transact(b"\x10\x04")["resp"], 0x10, 0x12)
            return "50 03 00 32 01 F4 (P2=50 ms, P2*=5000 ms); active session DID = 03"
        r.check("UDS 0x10 DiagnosticSessionControl -> extended session and timing record", t_extended)

        def t_tester_present():
            res = uds.transact(b"\x3E\x00")
            assert res["resp"] == b"\x7E\x00"
            # Suppressed positive response: ACK only, no 0x8001.
            t0 = time.perf_counter()
            uds.raw_diag(b"\x3E\x80")
            f = c.recv_frame(1.0)
            assert f is not None and f[1] == PT_DIAG_ACK, f"expected ACK, got {f}"
            nxt = c.recv_frame(0.25)
            assert nxt is None, f"suppressed positive response must be silent, got {nxt}"
            return "3E 00 -> 7E 00; 3E 80 -> ACK only, no UDS response"
        r.check("UDS 0x3E TesterPresent and suppressPosRspMsgIndicationBit", t_tester_present)

        def t_dtcs():
            res = uds.transact(b"\x19\x01\x08")
            assert res["resp"][:4] == bytes.fromhex("5901FF01") and res["resp"][4:] == b"\x00\x02", res["resp"].hex()
            res = uds.transact(b"\x19\x02\x01")
            assert res["resp"] == bytes.fromhex("5902FF01020309"), res["resp"].hex()
            res = uds.transact(b"\x19\x0A")
            assert res["resp"][:3] == bytes.fromhex("590AFF") and len(res["resp"]) == 11, res["resp"].hex()
            assert res["resp"][3:7] == bytes.fromhex("01020309")
            assert res["resp"][7:11] == bytes.fromhex("C1000108")
            return "0x19 01/02/0A: 2 DTCs (010203 status 09, C10001 status 08)"
        r.check("UDS 0x19 ReadDTCInformation (0x01 count, 0x02 by status mask, 0x0A all)", t_dtcs)

        def t_security_write():
            # Write config while locked -> 0x33.
            assert expect_neg(uds.transact(b"\x2E\xD0\x01test")["resp"], 0x2E, 0x33) == "7F 2E 33"
            # Request seed, send a wrong key -> 0x35.
            res = uds.transact(b"\x27\x01")
            assert res["resp"][0] == 0x67 and res["resp"][1] == 0x01 and len(res["resp"]) == 6
            seed = struct.unpack("!I", res["resp"][2:6])[0]
            bad = (uds_key_from_seed(seed) ^ 1).to_bytes(4, "big")
            assert expect_neg(uds.transact(b"\x27\x02" + bad)["resp"], 0x27, 0x35) == "7F 27 35"
            # SendKey without prior requestSeed -> 0x24.
            assert expect_neg(uds.transact(b"\x27\x02" + bad)["resp"], 0x27, 0x24) == "7F 27 24"
            # Fresh seed, correct key.
            res = uds.transact(b"\x27\x01")
            seed = struct.unpack("!I", res["resp"][2:6])[0]
            assert seed != 0
            key = uds_key_from_seed(seed).to_bytes(4, "big")
            res = uds.transact(b"\x27\x02" + key)
            assert res["resp"] == b"\x67\x02", res["resp"].hex()
            state["unlocked_payload"] = "DoIPlane-qnx-8.0"
            res = uds.transact(b"\x2E\xD0\x01" + state["unlocked_payload"].encode())
            assert res["resp"] == bytes.fromhex("6ED001"), res["resp"].hex()
            res = uds.transact(b"\x22\xD0\x01")
            assert res["resp"][:3] == bytes.fromhex("62D001") and res["resp"][3:].decode() == state["unlocked_payload"]
            # Read-only DID write -> 0x31.
            assert expect_neg(uds.transact(b"\x2E\xF1\x95" + b"X" * 8)["resp"], 0x2E, 0x31) == "7F 2E 31"
            return f"locked->0x33, bad key->0x35, no seed->0x24, unlock->67 02, write/read 0xD001='{state['unlocked_payload']}'"
        r.check("UDS 0x27 SecurityAccess + 0x2E WriteDataByIdentifier (extended session)", t_security_write)

        def t_programming_vin():
            # VIN write in extended session -> 0x22 conditionsNotCorrect.
            new_vin = "1HGCM82633A000001"
            assert expect_neg(uds.transact(b"\x2E\xF1\x90" + new_vin.encode())["resp"], 0x2E, 0x22) == "7F 2E 22"
            # Enter programming session (relocks security).
            res = uds.transact(b"\x10\x02")
            assert res["resp"] == bytes.fromhex("5002003201F4")
            assert expect_neg(uds.transact(b"\x2E\xF1\x90" + new_vin.encode())["resp"], 0x2E, 0x33) == "7F 2E 33"
            res = uds.transact(b"\x27\x01")
            seed = struct.unpack("!I", res["resp"][2:6])[0]
            key = uds_key_from_seed(seed).to_bytes(4, "big")
            assert uds.transact(b"\x27\x02" + key)["resp"] == b"\x67\x02"
            bad_vin = "1HGCM82633A0000O1"  # 'O' is not allowed in a VIN
            assert expect_neg(uds.transact(b"\x2E\xF1\x90" + bad_vin.encode())["resp"], 0x2E, 0x31) == "7F 2E 31"
            res = uds.transact(b"\x2E\xF1\x90" + new_vin.encode())
            assert res["resp"] == bytes.fromhex("6EF190"), res["resp"].hex()
            res = uds.transact(b"\x22\xF1\x90")
            assert res["resp"][3:].decode() == new_vin
            # Restore the original VIN for subsequent runs.
            res = uds.transact(b"\x2E\xF1\x90" + state["orig_vin"].encode())
            assert res["resp"] == bytes.fromhex("6EF190")
            return "extended->0x22, locked programming->0x33, invalid char->0x31, write VIN ok, restored"
        r.check("UDS 0x2E VIN write in programming session with security + validation", t_programming_vin)

        def t_quick_routine():
            res = uds.transact(b"\x31\x01\x02\x02")
            assert res["resp"] == bytes.fromhex("7101020200"), res["resp"].hex()
            assert expect_neg(uds.transact(b"\x31\x01\x12\x34")["resp"], 0x31, 0x31) == "7F 31 31"
            return "routine 0x0202 -> 71 01 02 02 00 (pass); unknown routine -> 0x31"
        r.check("UDS 0x31 RoutineControl quick check (0x0202)", t_quick_routine)

        def t_selftest_pending():
            # Back to extended and unlock.
            assert uds.transact(b"\x10\x03")["resp"] == bytes.fromhex("5003003201F4")
            res = uds.transact(b"\x27\x01")
            seed = struct.unpack("!I", res["resp"][2:6])[0]
            assert uds.transact(b"\x27\x02" + uds_key_from_seed(seed).to_bytes(4, "big"))["resp"] == b"\x67\x02"
            res = uds.transact(b"\x31\x01\x02\x03", timeout=6.0, allow_pending=True)
            assert res["pending"] is True
            assert res["first_resp"] == bytes.fromhex("7F3178"), res["first_resp"].hex()
            assert res["rcrrp_ms"] is not None and res["rcrrp_ms"] < P2_MS, \
                f"RCRRP took {res['rcrrp_ms']} ms (P2={P2_MS} ms)"
            assert res["final_ms"] < P2_STAR_MS, f"final took {res['final_ms']} ms"
            assert res["resp"] == bytes.fromhex("710102030003"), res["resp"].hex()
            assert res["final_ms"] >= 1100.0, f"self-test finished too early ({res['final_ms']} ms)"
            r.latencies.append(("0x31 self-test RCRRP (0x78)", res["rcrrp_ms"]))
            r.latencies.append(("0x31 self-test final response", res["final_ms"]))
            res2 = uds.transact(b"\x31\x03\x02\x03")
            assert res2["resp"] == bytes.fromhex("710302030003"), res2["resp"].hex()
            return f"RCRRP in {res['rcrrp_ms']:.2f} ms (< P2 50 ms), final in {res['final_ms']:.0f} ms, 3 checks passed"
        r.check("UDS 0x31 self-test returns NRC 0x78 within P2 then final result within P2*", t_selftest_pending)

        def t_pending_busy():
            # Start the pending routine again and probe with a second request while it runs.
            res = uds.transact(b"\x31\x01\x02\x03", timeout=6.0, allow_pending=True)
            # We cannot use transact() for the probe because it consumed the final.
            # transact() already waited for the final; instead restart with raw frames.
            assert res["pending"] and res["resp"] == bytes.fromhex("710102030003")
            # Now do it explicitly with raw frames.
            uds.raw_diag(b"\x31\x01\x02\x03")
            t0 = time.perf_counter()
            f = c.recv_frame(1.0)
            assert f is not None and f[1] == PT_DIAG_ACK
            f = c.recv_frame(1.0)
            assert f is not None and f[1] == PT_DIAG_MESSAGE and f[2][4:] == bytes.fromhex("7F3178")
            rcrrp_ms = (time.perf_counter() - t0) * 1000.0
            # Probe while pending: ACK + busyRepeatRequest (0x21).
            uds.raw_diag(b"\x22\xF1\x90")
            f = c.recv_frame(1.0)
            assert f is not None and f[1] == PT_DIAG_ACK, f"expected ACK for probe, got {f}"
            f = c.recv_frame(1.0)
            assert f is not None and f[1] == PT_DIAG_MESSAGE and f[2][4:] == bytes.fromhex("7F2221"), \
                f"expected 7F 22 21, got {f[2][4:].hex() if f else None}"
            f = c.recv_frame(3.0)
            assert f is not None and f[1] == PT_DIAG_MESSAGE and f[2][4:] == bytes.fromhex("710102030003"), \
                f"expected final self-test result, got {f}"
            final_ms = (time.perf_counter() - t0) * 1000.0
            assert rcrrp_ms < P2_MS and final_ms < P2_STAR_MS
            return f"probe while pending -> NRC 0x21 busyRepeatRequest; delayed final still delivered ({final_ms:.0f} ms)"
        r.check("Request during pending self-test gets UDS NRC 0x21, final response still delivered", t_pending_busy)

        def t_clear_and_reset():
            res = uds.transact(b"\x14\xFF\xFF\xFF")
            assert res["resp"] == b"\x54"
            res = uds.transact(b"\x19\x01\xFF")
            assert res["resp"][4:] == b"\x00\x00", f"count after clear {res['resp'].hex()}"
            assert expect_neg(uds.transact(b"\x14\x00\x00\x01")["resp"], 0x14, 0x31) == "7F 14 31"
            # ECU reset returns to default session and relocks security.
            res = uds.transact(b"\x11\x01")
            assert res["resp"] == b"\x51\x01"
            assert uds.transact(b"\x22\xF1\x86")["resp"] == bytes.fromhex("62F18601")
            assert expect_neg(uds.transact(b"\x2E\xD0\x01x")["resp"], 0x2E, 0x22) == "7F 2E 22"
            return "0x14 clear -> 54; count 0; 0x11 hard reset -> 51 01, default session, security relocked"
        r.check("UDS 0x14 ClearDiagnosticInformation and 0x11 ECUReset", t_clear_and_reset)

        def t_control_dtc():
            assert uds.transact(b"\x85\x02")["resp"] == b"\xC5\x02"
            assert uds.transact(b"\x85\x01")["resp"] == b"\xC5\x01"
            return "85 02 -> C5 02, 85 01 -> C5 01"
        r.check("UDS 0x85 ControlDTCSetting on/off", t_control_dtc)

        def t_latency_summary():
            if not r.latencies:
                return True, "no latency samples"
            vals = sorted(x[1] for x in r.latencies)
            p50 = vals[len(vals) // 2]
            worst = max(x[1] for x in r.latencies if "RCRRP" not in x[0] and "self-test final" not in x[0]) \
                if any("RCRRP" not in x[0] and "self-test final" not in x[0] for x in r.latencies) else 0.0
            assert p50 < P2_MS, f"median UDS round trip {p50:.2f} ms exceeds P2"
            return f"{len(vals)} timed transactions, median={p50:.2f} ms, worst-normal={worst:.2f} ms"
        r.check("UDS round-trip latency within P2Server_max (50 ms)", t_latency_summary)
    finally:
        c.close()


# ---------------------------------------------------------------------------
# Alive check scenario (run against a server started with --alive-interval-ms)
# ---------------------------------------------------------------------------
def run_alive_suite(r: Runner, interval_ms: int):
    def t_alive_ok():
        c = r.activated(TESTER_ADDR)
        try:
            t0 = time.perf_counter()
            f = None
            while time.perf_counter() - t0 < (interval_ms / 1000.0 + 2.0):
                f = c.recv_frame(1.0)
                if f is not None:
                    break
            assert f is not None and f[1] == PT_ALIVE_CHECK_REQ, f"expected alive check request, got {f}"
            wait_ms = (time.perf_counter() - t0) * 1000.0
            c.send(PT_ALIVE_CHECK_RSP, struct.pack("!H", TESTER_ADDR))
            # Connection must remain usable after the alive check exchange.
            res = UdsClient(c).transact(b"\x22\xF1\x90")
            assert res["resp"][0] == 0x62
            # Second alive check should also arrive.
            t1 = time.perf_counter()
            f2 = None
            while time.perf_counter() - t1 < (interval_ms / 1000.0 + 2.0):
                f2 = c.recv_frame(1.0)
                if f2 is not None:
                    break
            assert f2 is not None and f2[1] == PT_ALIVE_CHECK_REQ, f"second alive check missing: {f2}"
            c.send(PT_ALIVE_CHECK_RSP, struct.pack("!H", TESTER_ADDR))
            return f"alive check 0x0007 arrived after {wait_ms:.0f} ms, tester replied 0x0008, link stayed usable"
        finally:
            c.close()
    r.check("Alive check: entity sends 0x0007, tester answers 0x0008, link stays up", t_alive_ok)

    def t_alive_timeout():
        c = r.activated(0x0E81)
        try:
            t0 = time.perf_counter()
            saw_req = False
            while time.perf_counter() - t0 < (interval_ms / 1000.0 + 1.0):
                f = c.recv_frame(0.5)
                if f is not None and f[1] == PT_ALIVE_CHECK_REQ:
                    saw_req = True
                    break
            assert saw_req, "no alive check request received"
            # Deliberately do not answer; entity must close the socket.
            assert c.expect_closed(timeout=2.5), "entity did not close socket after unanswered alive check"
            return "unanswered alive check -> socket closed"
        finally:
            c.close()
    r.check("Alive check timeout: unanswered 0x0007 closes the TCP_DATA socket", t_alive_timeout)


# ---------------------------------------------------------------------------
# Entry point
# ---------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser(description="DoIPlane ISO 13400-2 / ISO 14229-1 conformance suite")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=13400)
    ap.add_argument("--json", help="write machine-readable results to this path")
    ap.add_argument("--quiet", action="store_true")
    ap.add_argument("--alive-only", action="store_true")
    ap.add_argument("--alive-interval-ms", type=int, default=500)
    args = ap.parse_args()

    r = Runner(args.host, args.port, quiet=args.quiet)
    failed = False
    print(f"DoIPlane conformance suite -> {args.host}:{args.port}", flush=True)
    try:
        if args.alive_only:
            run_alive_suite(r, args.alive_interval_ms)
        else:
            run_udp_suite(r)
            run_tcp_doip_suite(r)
            run_uds_suite(r)
    except AssertionError as exc:
        failed = True
        print(f"\nSUITE STOPPED: {exc}", file=sys.stderr)
    passed = sum(1 for x in r.results if x["ok"])
    total = len(r.results)
    dur = time.monotonic() - r.t_start
    summary = {
        "target": f"{args.host}:{args.port}",
        "passed": passed,
        "total": total,
        "failed": failed or passed != total,
        "duration_s": round(dur, 3),
        "results": r.results,
        "latencies": [{"name": n, "ms": round(v, 3)} for n, v in r.latencies],
        "timestamp_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    }
    print(f"\n{passed}/{total} checks passed in {dur:.2f} s", flush=True)
    if args.json:
        with open(args.json, "w", encoding="utf-8") as f:
            json.dump(summary, f, indent=2)
    return 0 if (not failed and passed == total and total > 0) else 1


if __name__ == "__main__":
    sys.exit(main())
