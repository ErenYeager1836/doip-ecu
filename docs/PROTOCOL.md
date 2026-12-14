# Protocol reference

This document describes exactly what DoIPlane implements from ISO 13400-2 (DoIP)
and ISO 14229-1 (UDS), and the project-specific choices (addresses, DIDs,
routines, DTCs, SecurityAccess algorithm). Values can be verified against
`target/include/doip.h`, `target/include/uds.h` and `target/common/uds_engine.c`.

## 1. DoIP (ISO 13400-2)

Default ports: **TCP 13400** and **UDP 13400**. DoIP header (8 bytes, big-endian):

```
byte 0      protocol version     0x02 (2010) or 0x03 (2019) accepted
byte 1      inverse version      bitwise inverse of byte 0
byte 2..3   payload type
byte 4..7   payload length       > 16384 rejected (generic NACK 0x02)
```

Entity configuration:

| Parameter | Value |
|---|---|
| Entity logical address | `0x0100` |
| Accepted tester addresses | `0x0E00` .. `0x0EFF` |
| VIN | `1NX8D0ECU00000001` (default, override with `--vin`) |
| EID | `02 00 00 00 00 01` |
| GID | `02 00 00 00 00 02` |
| Max concurrent TCP_DATA sockets | 4 (+1 reserve slot) |
| Max DoIP payload / advertised max data size | 16384 bytes |
| Node type | `0x01` (DoIP node) |
| Diagnostic power mode | `0x01` (ready) |
| VIN/GID sync status | `0x00` (synchronized) |

### Payload types

| Type | Direction | Transport | Payload and validation |
|---|---|---|---|
| `0x0000` Generic header NACK | entity → tester | TCP/UDP | 1-byte code: `0x00` incorrect pattern/version, `0x01` unknown payload type, `0x02` message too large, `0x04` invalid payload length |
| `0x0001` Vehicle ID request | tester → entity | UDP/TCP | empty; reply `0x0004` |
| `0x0002` Vehicle ID by EID | tester → entity | UDP/TCP | 6-byte EID; reply only if equal |
| `0x0003` Vehicle ID by VIN | tester → entity | UDP/TCP | 17-byte VIN; reply only if equal |
| `0x0004` Vehicle announcement/ID response | entity → tester | UDP/TCP | `VIN[17] \|\| LA[2] \|\| EID[6] \|\| GID[6] \|\| further_action(0x00) \|\| sync(0x00)` = 33 bytes |
| `0x0005` Routing activation request | tester → entity | TCP | 7 bytes (`SA[2] \|\| type(1) \|\| reserved[4]`) or 11 with 4 OEM bytes; type `0x00` supported |
| `0x0006` Routing activation response | entity → tester | TCP | 9 bytes: tester SA[2], entity LA[2], code(1), reserved[4] = zeros. Codes: `0x00` unknown SA (close), `0x01` all sockets active (close), `0x02` SA differs from active socket entry (close), `0x03` SA active on another socket (close), `0x06` unsupported activation type (close), `0x10` success |
| `0x0007` Alive check request | entity → tester | TCP | empty; sent every `--alive-interval-ms` when enabled |
| `0x0008` Alive check response | tester → entity | TCP | 2-byte tester SA; must match activated SA |
| `0x4001` Entity status request | tester → entity | UDP/TCP | empty; reply `0x4002` |
| `0x4002` Entity status response | entity → tester | UDP/TCP | 7 bytes: node type(1)=0x01, max sockets(1)=4, currently open sockets(1), max data size(4)=16384 |
| `0x4003` Power mode request | tester → entity | UDP/TCP | empty; reply `0x4004` |
| `0x4004` Power mode response | entity → tester | UDP/TCP | 1 byte = `0x01` |
| `0x8001` Diagnostic message | bidirectional | TCP | `SA[2] \|\| TA[2] \|\| UDS PDU` (4..4096 UDS bytes). Entity requires active route, `SA == activated tester`, `TA == 0x0100` |
| `0x8002` Diagnostic ACK | entity → tester | TCP | 5 bytes: entity LA[2], tester SA[2], ack code `0x00` |
| `0x8003` Diagnostic NACK | entity → tester | TCP | 5 bytes: entity LA[2], tester SA[2], code: `0x02` invalid source (close), `0x03` unknown target, `0x04` message too large, `0x06` target unreachable |

UDP is limited to discovery/status/power-mode. A diagnostic message or other
TCP-only payload received on UDP gets a generic NACK `0x01`.

### Diagnostic exchange

A valid `0x8001` from an activated tester normally produces:

1. `0x8002` positive ACK (immediately).
2. `0x8001` diagnostic response carrying the UDS response, or
3. for a delayed routine: `0x8001` carrying `7F <SID> 78`, then later a second
   `0x8001` carrying the final UDS response.

If `uds_core` cannot be reached (not running), only `0x8003` code `0x06` is
returned (no ACK).

## 2. UDS (ISO 14229-1)

Addressing: physical requests to `0x0100` from the activated tester address.
Responses are `SID + 0x40` for positive responses, or `7F SID NRC`.

Timing:

| Parameter | Value | Where enforced |
|---|---|---|
| P2Server_max | 50 ms (`0x0032`) | immediate responses; NRC 0x78 is sent immediately when a routine is pending |
| P2*Server_max | 5000 ms (`500 × 10 ms`, encoded `0x01F4`) | delayed self-test completes at 1200 ms |
| S3Server | 5000 ms | `uds_engine_tick()` driven by 100 ms QNX timer pulses |
| SecurityAccess delay | 10000 ms after 3 failed keys | timer pulse / tick |

`suppressPosRspMsgIndicationBit` (bit 7 of the subfunction byte) is honored for
services with subfunctions: a positive response is not sent (DoIP ACK is still
sent); negative responses are never suppressed.

### Services implemented

| SID | Service | Subfunctions / requests | Positive response | Notes / NRCs |
|---|---|---|---|---|
| `0x10` | DiagnosticSessionControl | `01` default, `02` programming, `03` extended | `50 sub 00 32 01 F4` | changing session relocks security; unknown sub → `0x12`; bad len → `0x13` |
| `0x11` | ECUReset | `01` hard, `03` soft | `51 sub` | returns to default session, relocks security, keeps DTCs/VIN/config; other sub → `0x12` |
| `0x14` | ClearDiagnosticInformation | `14 FF FF FF` | `54` | any other group → `0x31`; bad len → `0x13` |
| `0x19` | ReadDTCInformation | `01 mask` count, `02 mask` list, `0A` all | `59 01 avail format count`; `59 02 avail {DTC[3] status}*`; `59 0A avail {DTC[3] status}*` | `avail = 0xFF`, format = `0x01` (ISO 14229-1); other report type → `0x12`; bad len → `0x13` |
| `0x22` | ReadDataByIdentifier | one or more 16-bit DIDs | `62 {DID[2] data}*` | unknown DID → `0x31`; len<3 or odd count → `0x13` |
| `0x27` | SecurityAccess | `01` requestSeed, `02` sendKey + 4-byte key | `67 01 seed[4]` or `67 02` | see SecurityAccess below |
| `0x2E` | WriteDataByIdentifier | DID + data | `6E DID[2]` | see writable DIDs below |
| `0x31` | RoutineControl | `01` start, `02` stop, `03` requestResults + routine ID[2] | `71 sub RID[2] status...` | see routines below |
| `0x3E` | TesterPresent | `00` (or `80` suppressed) | `7E 00` | resets S3; bad sub → `0x12` |
| `0x85` | ControlDTCSetting | `01` on, `02` off | `C5 sub` | while off, `uds_engine_add_dtc()` does not store faults; bad sub → `0x12` |

Any other SID → `7F SID 11` (`serviceNotSupported`).

### Data identifiers

| DID | Name | Length | Read | Write |
|---|---|---|---|---|
| `0xF190` | VIN | 17 ASCII | any session | programming session + security level 1; exactly 17 chars from `0-9`, `A-Z` excluding `I`, `O`, `Q`; wrong session → `0x22`, locked → `0x33`, bad chars/len → `0x31`/`0x13` |
| `0xF18C` | ECU serial number | 16 ASCII | any | read-only → `0x31` |
| `0xF187` | Spare part number (`DOIP-ECU-0001`) | 13 ASCII | any | read-only → `0x31` |
| `0xF195` | Software version (`QNX8.0.1`) | 8 ASCII | any | read-only → `0x31` |
| `0xF186` | Active diagnostic session | 1 byte (`01`/`02`/`03`) | any | read-only |
| `0xD001` | Writable configuration string | 1..32 ASCII | any | extended session + security level 1; wrong session → `0x22`, locked → `0x33`; length outside 1..32 → `0x13` |

`0x22` with several DIDs returns all values in request order; if any DID is
unknown the whole request gets NRC `0x31`. Default configuration string is
`default`.

### Diagnostic trouble codes

Two DTCs are present after engine start:

| DTC (24-bit) | Status byte | Meaning |
|---|---|---|
| `0x010203` | `0x09` | testFailed (bit 0) + confirmed (bit 3) |
| `0xC10001` | `0x08` | confirmed |

Status availability mask is `0xFF`. `0x19 0x01/0x02` return DTCs where
`(status & mask) != 0`. `0x14 FF FF FF` clears all DTCs. `diagctl inject-dtc`
adds a DTC directly via QNX IPC (status defaults to `0x09` or takes an explicit
status byte); it respects `ControlDTCSetting`.

### Routines

| RID | Name | Requirements | Start response |
|---|---|---|---|
| `0x0202` | Quick check | any session | `71 01 02 02 00` (pass, immediate); stop/requestResults → `0x22` |
| `0x0203` | Full self-test | extended session + security level 1 | `7F 31 78` immediately; final `71 01 02 03 00 03` after 1200 ms (pass, 3 checks) |

`0x0203` details:

* Outside extended session → NRC `0x22`; extended but locked → NRC `0x33`.
* While running:
  * `0x31 0x02 0x02 0x03` stops the routine and returns `71 02 02 03 00`;
  * `0x31 0x03 0x02 0x03` (requestResults) returns NRC `0x22`;
  * any other request on the socket gets DoIP ACK + UDS `7F SID 21`
    (`busyRepeatRequest`), except TesterPresent which is answered normally;
  * after completion `0x31 0x03 0x02 0x03` returns `71 03 02 03 00 03`.
* If the original start request had the suppress bit set, the RCRRP is still
  sent (it is a negative response) and the final positive response is
  suppressed.

### SecurityAccess level 1

Seed: 4 random bytes from `/dev/urandom` on QNX (fallback xorshift in host
simulator); never all zero. Key derivation (public, demonstration only):

```c
uint32_t uds_key_from_seed(uint32_t seed) {
    uint32_t x = seed ^ 0xA5C35A3Cu;
    x = (x * 0x9E3779B1u) + 0x7F4A7C15u;
    x ^= x >> 15;
    x *= 0x85EBCA6Bu;
    x ^= x >> 13;
    return x;
}
```

Seed and key are sent big-endian (`27 01` → `67 01 <seed4>`; `27 02 <key4>` →
`67 02`). Behaviour:

* `requestSeed` while unlocked returns the all-zero seed (`67 01 00 00 00 00`).
* `sendKey` without a pending seed → NRC `0x24`.
* Wrong key → NRC `0x35`; after 3 failed keys → NRC `0x36` and 10 s lockout.
* During lockout, `requestSeed`/`sendKey` → NRC `0x37`; after 10 s attempts
  reset.
* Session change or ECU reset relocks security and clears the pending seed.

### Negative response codes used

| NRC | Name | Typical trigger |
|---|---|---|
| `0x11` | serviceNotSupported | unknown SID (except `0x11` itself is valid) |
| `0x12` | subFunctionNotSupported | unknown subfunction / DTC report type / TesterPresent sub |
| `0x13` | incorrectMessageLengthOrInvalidFormat | truncated/oversized UDS request |
| `0x21` | busyRepeatRequest | request while a delayed routine is pending |
| `0x22` | conditionsNotCorrect | write VIN outside programming session; routine in wrong session |
| `0x24` | requestSequenceError | sendKey without requestSeed; stop/result when no routine |
| `0x31` | requestOutOfRange | unknown DID/routine/group; invalid VIN characters |
| `0x33` | securityAccessDenied | protected write/routine while locked |
| `0x35` | invalidKey | wrong key (attempts 1 and 2) |
| `0x36` | exceededNumberOfAttempts | third wrong key (starts lockout) |
| `0x37` | requiredTimeDelayNotExpired | security request during lockout |
| `0x78` | requestCorrectlyReceived-ResponsePending | self-test routine pending |

## 3. Wire examples

Hex bytes on TCP, DoIP header in bold.

```text
Routing activation, tester 0x0E80:
  → 02 FD 00 05 00 00 00 07  0E 80 00 00 00 00 00
  ← 02 FD 00 06 00 00 00 09  0E 80 01 00 10 00 00 00 00

Read VIN (22 F1 90):
  → 02 FD 80 01 00 00 00 07  0E 80 01 00 22 F1 90
  ← 02 FD 80 02 00 00 00 05  01 00 0E 80 00                 (ACK)
  ← 02 FD 80 01 00 00 00 18  01 00 0E 80 62 F1 90 31 4E 58 ... (VIN)

Self-test start (31 01 02 03), extended + unlocked:
  → 02 FD 80 01 00 00 00 08  0E 80 01 00 31 01 02 03
  ← 02 FD 80 02 00 00 00 05  01 00 0E 80 00                 (ACK)
  ← 02 FD 80 01 00 00 00 07  01 00 0E 80 7F 31 78           (RCRRP)
  ... ~1200 ms later ...
  ← 02 FD 80 01 00 00 00 0A  01 00 0E 80 71 01 02 03 00 03 (final)
```
