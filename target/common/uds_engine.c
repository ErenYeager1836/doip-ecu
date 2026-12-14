/*
 * uds_engine.c - portable ISO 14229-1 UDS diagnostic server engine.
 *
 * Implemented services:
 *   0x10 DiagnosticSessionControl        0x11 ECUReset
 *   0x14 ClearDiagnosticInformation      0x19 ReadDTCInformation (0x01/0x02/0x0A)
 *   0x22 ReadDataByIdentifier            0x27 SecurityAccess (level 1)
 *   0x2E WriteDataByIdentifier           0x31 RoutineControl (0x0202, 0x0203)
 *   0x3E TesterPresent                   0x85 ControlDTCSetting
 *
 * The engine never allocates memory and never calls an OS API. All timing is
 * supplied by the caller so it can be driven by QNX timer pulses on target or
 * by a virtual clock in unit tests.
 */
#include "uds.h"

#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

static uint32_t get_be24(const uint8_t *p)
{
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2];
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void put_be24(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 16) & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)(v & 0xFFu);
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static void emit_event(uds_engine_t *e, const char *event, int a, int b)
{
    if (e->on_event != NULL) {
        e->on_event(e->event_ctx, event, a, b);
    }
}

static size_t make_negative(uint8_t *resp, size_t cap, uint8_t sid, uint8_t nrc)
{
    if (cap < 3u) {
        return 0u;
    }
    resp[0] = 0x7Fu;
    resp[1] = sid;
    resp[2] = nrc;
    return 3u;
}

static int valid_vin_char(uint8_t c)
{
    if (c >= '0' && c <= '9') {
        return 1;
    }
    if (c >= 'A' && c <= 'Z') {
        return c != 'I' && c != 'O' && c != 'Q';
    }
    return 0;
}

static uds_seed_fn seed_fn_of(const uds_engine_t *e)
{
    return e->fill_seed;
}

static uint32_t default_next_random(uds_engine_t *e)
{
    /* Callers that do not install a seed source get a small xorshift stream
     * seeded from the first clock value seen. On QNX uds_core always installs
     * a /dev/urandom-backed source; this fallback is for unit tests. */
    static uint64_t x = 0x9E3779B97F4A7C15ull;
    if (x == 0x9E3779B97F4A7C15ull) {
        x ^= e->last_activity_ms + 0x2545F4914F6CDD1Dull;
    }
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return (uint32_t)(x >> 16);
}

static void next_seed(uds_engine_t *e, uint8_t out[4])
{
    if (seed_fn_of(e) != NULL) {
        uint8_t material[5] = {0};
        e->fill_seed(material, e->seed_ctx);
        memcpy(out, material, 4u);
        return;
    }
    put_be32(out, default_next_random(e));
    if ((out[0] | out[1] | out[2] | out[3]) == 0u) {
        out[3] = 0x01u;
    }
}

/* ------------------------------------------------------------------------- */
/* SecurityAccess key derivation                                             */
/* ------------------------------------------------------------------------- */

uint32_t uds_key_from_seed(uint32_t seed)
{
    uint32_t x = seed ^ 0xA5C35A3Cu;
    x = (x * 0x9E3779B1u) + 0x7F4A7C15u;
    x ^= x >> 15;
    x *= 0x85EBCA6Bu;
    x ^= x >> 13;
    return x;
}

/* ------------------------------------------------------------------------- */
/* Engine lifecycle and timers                                               */
/* ------------------------------------------------------------------------- */

static void copy_field(char *dst, size_t dst_size, const char *src)
{
    size_t n = strlen(src);
    if (n >= dst_size) {
        n = dst_size - 1u;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int add_dtc_raw(uds_engine_t *e, uint32_t code, uint8_t status)
{
    size_t i;
    code &= 0xFFFFFFu;
    for (i = 0; i < e->dtc_count; i++) {
        if (e->dtcs[i].code == code) {
            e->dtcs[i].status |= status;
            return 0;
        }
    }
    if (e->dtc_count >= UDS_MAX_DTCS) {
        return -1;
    }
    e->dtcs[e->dtc_count].code = code;
    e->dtcs[e->dtc_count].status = status;
    e->dtc_count++;
    return 0;
}

void uds_engine_init(uds_engine_t *e, uint64_t now_ms)
{
    memset(e, 0, sizeof(*e));
    e->session = UDS_SESSION_DEFAULT;
    e->dtc_setting_on = 1u;
    e->last_activity_ms = now_ms;
    copy_field(e->vin, sizeof(e->vin), "1NX8D0ECU00000001");
    copy_field(e->serial, sizeof(e->serial), "QNXDOIP000000001");
    copy_field(e->spare, sizeof(e->spare), "DOIP-ECU-0001");
    copy_field(e->sw_version, sizeof(e->sw_version), "QNX8.0.1");
    copy_field(e->config, sizeof(e->config), "default");
    e->config_len = strlen(e->config);
    e->selftest_done = 0u;
    e->selftest_checks = 0u;
    /* Two stored faults so ReadDTCInformation / ClearDTC have something real
     * to operate on out of the box. */
    (void)add_dtc_raw(e, 0x010203u, UDS_DTC_STATUS_TEST_FAILED | UDS_DTC_STATUS_CONFIRMED);
    (void)add_dtc_raw(e, 0xC10001u, UDS_DTC_STATUS_CONFIRMED);
}

void uds_engine_set_seed_source(uds_engine_t *e, uds_seed_fn fn, void *ctx)
{
    e->fill_seed = fn;
    e->seed_ctx = ctx;
}

void uds_engine_set_event_sink(uds_engine_t *e, uds_event_fn fn, void *ctx)
{
    e->on_event = fn;
    e->event_ctx = ctx;
}

const char *uds_session_name(uint8_t session)
{
    switch (session) {
    case UDS_SESSION_DEFAULT:
        return "default";
    case UDS_SESSION_PROGRAMMING:
        return "programming";
    case UDS_SESSION_EXTENDED:
        return "extended";
    default:
        return "unknown";
    }
}

const char *uds_nrc_name(uint8_t nrc)
{
    switch (nrc) {
    case UDS_NRC_SERVICE_NOT_SUPPORTED:
        return "serviceNotSupported";
    case UDS_NRC_SUBFUNCTION_NOT_SUPPORTED:
        return "subFunctionNotSupported";
    case UDS_NRC_INCORRECT_LENGTH:
        return "incorrectMessageLengthOrInvalidFormat";
    case UDS_NRC_BUSY_REPEAT_REQUEST:
        return "busyRepeatRequest";
    case UDS_NRC_CONDITIONS_NOT_CORRECT:
        return "conditionsNotCorrect";
    case UDS_NRC_REQUEST_SEQUENCE_ERROR:
        return "requestSequenceError";
    case UDS_NRC_REQUEST_OUT_OF_RANGE:
        return "requestOutOfRange";
    case UDS_NRC_SECURITY_ACCESS_DENIED:
        return "securityAccessDenied";
    case UDS_NRC_INVALID_KEY:
        return "invalidKey";
    case UDS_NRC_EXCEEDED_ATTEMPTS:
        return "exceededNumberOfAttempts";
    case UDS_NRC_REQUIRED_TIME_DELAY:
        return "requiredTimeDelayNotExpired";
    case UDS_NRC_RESPONSE_PENDING:
        return "requestCorrectlyReceived-ResponsePending";
    case UDS_NRC_SUBFUNCTION_NOT_SUPPORTED_IN_SESSION:
        return "subFunctionNotSupportedInActiveSession";
    case UDS_NRC_SERVICE_NOT_SUPPORTED_IN_SESSION:
        return "serviceNotSupportedInActiveSession";
    default:
        return "unknownNrc";
    }
}

static void enter_session(uds_engine_t *e, uint8_t session)
{
    if (e->session != session) {
        uint8_t old = e->session;
        e->session = session;
        /* Moving between sessions always relocks SecurityAccess. */
        e->security_level = 0u;
        e->seed_pending = 0u;
        e->failed_attempts = 0u;
        e->lockout_until_ms = 0u;
        emit_event(e, "session", (int)session, (int)old);
    }
}

void uds_engine_tick(uds_engine_t *e, uint64_t now_ms)
{
    if (e->lockout_until_ms != 0u && now_ms >= e->lockout_until_ms) {
        e->lockout_until_ms = 0u;
        e->failed_attempts = 0u;
        emit_event(e, "security_lockout_expired", 0, 0);
    }
    if (e->session != UDS_SESSION_DEFAULT &&
        now_ms >= e->last_activity_ms &&
        now_ms - e->last_activity_ms >= UDS_S3_SERVER_MS) {
        emit_event(e, "s3_timeout", (int)e->session, (int)UDS_SESSION_DEFAULT);
        e->session = UDS_SESSION_DEFAULT;
        e->security_level = 0u;
        e->seed_pending = 0u;
        e->failed_attempts = 0u;
        e->lockout_until_ms = 0u;
        e->last_activity_ms = now_ms;
    }
}

int uds_engine_add_dtc(uds_engine_t *e, uint32_t code, uint8_t status)
{
    if (!e->dtc_setting_on) {
        return 0; /* DTC setting is off: new faults are not stored */
    }
    if (add_dtc_raw(e, code, status) != 0) {
        return -1;
    }
    emit_event(e, "dtc_added", (int)(code & 0xFFFFFFu), (int)status);
    return 0;
}

int uds_engine_clear_dtcs(uds_engine_t *e)
{
    size_t old = e->dtc_count;
    e->dtc_count = 0u;
    emit_event(e, "dtc_cleared", (int)old, 0);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Service handlers. Each returns 0 on success (fills resp/out_len), or an   */
/* NRC byte. The pending routine path sets *pending and returns -1.          */
/* ------------------------------------------------------------------------- */

static int svc_session_control(uds_engine_t *e, uint8_t sid, uint8_t sub,
                               const uint8_t *req, size_t len, uint64_t now_ms,
                               uint8_t *resp, size_t cap, size_t *out_len)
{
    (void)sub;
    (void)req;
    (void)now_ms;
    if (len != 2u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    if (sub < UDS_SESSION_DEFAULT || sub > UDS_SESSION_EXTENDED) {
        return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED;
    }
    enter_session(e, sub);
    if (cap < 6u) {
        return UDS_NRC_CONDITIONS_NOT_CORRECT;
    }
    resp[0] = (uint8_t)(sid + 0x40u);
    resp[1] = sub;
    put_be16(resp + 2, UDS_P2_SERVER_MS);
    put_be16(resp + 4, UDS_P2_STAR_UNITS);
    *out_len = 6u;
    return 0;
}

static int svc_ecu_reset(uds_engine_t *e, uint8_t sid, uint8_t sub,
                         const uint8_t *req, size_t len, uint64_t now_ms,
                         uint8_t *resp, size_t cap, size_t *out_len)
{
    (void)req;
    (void)now_ms;
    if (len != 2u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    if (sub != 0x01u && sub != 0x03u) {
        return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED;
    }
    if (cap < 2u) {
        return UDS_NRC_CONDITIONS_NOT_CORRECT;
    }
    resp[0] = (uint8_t)(sid + 0x40u);
    resp[1] = sub;
    *out_len = 2u;

    /* Simulate the ECU reset after the positive response is prepared. DTCs,
     * VIN and configuration persist across a reset, as on a real ECU. */
    e->session = UDS_SESSION_DEFAULT;
    e->security_level = 0u;
    e->seed_pending = 0u;
    e->failed_attempts = 0u;
    e->lockout_until_ms = 0u;
    e->pending_active = 0u;
    e->pending_suppress = 0u;
    e->dtc_setting_on = 1u;
    e->selftest_done = 0u;
    e->selftest_checks = 0u;
    e->reset_count++;
    emit_event(e, "ecu_reset", (int)sub, (int)e->reset_count);
    return 0;
}

static int svc_clear_dtc(uds_engine_t *e, uint8_t sid, const uint8_t *req,
                         size_t len, uint8_t *resp, size_t cap, size_t *out_len)
{
    uint32_t group;
    if (len != 4u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    group = get_be24(req + 1);
    if (group != 0xFFFFFFu) {
        return UDS_NRC_REQUEST_OUT_OF_RANGE;
    }
    (void)uds_engine_clear_dtcs(e);
    if (cap < 1u) {
        return UDS_NRC_CONDITIONS_NOT_CORRECT;
    }
    resp[0] = (uint8_t)(sid + 0x40u);
    *out_len = 1u;
    return 0;
}

static int svc_read_dtc_info(uds_engine_t *e, uint8_t sid, uint8_t report,
                             const uint8_t *req, size_t len, uint8_t *resp,
                             size_t cap, size_t *out_len)
{
    size_t pos = 3u;
    size_t i;
    if (report == 0x01u || report == 0x02u) {
        uint8_t mask;
        if (len != 3u) {
            return UDS_NRC_INCORRECT_LENGTH;
        }
        mask = req[2];
        if (report == 0x01u) {
            uint16_t count = 0u;
            for (i = 0; i < e->dtc_count; i++) {
                if ((e->dtcs[i].status & mask) != 0u) {
                    count++;
                }
            }
            if (cap < 6u) {
                return UDS_NRC_CONDITIONS_NOT_CORRECT;
            }
            resp[0] = (uint8_t)(sid + 0x40u);
            resp[1] = 0x01u;
            resp[2] = UDS_DTC_STATUS_AVAILABILITY;
            resp[3] = 0x01u; /* DTCFormatIdentifier: ISO 14229-1 */
            put_be16(resp + 4, count);
            *out_len = 6u;
            return 0;
        }
        if (cap < 3u) {
            return UDS_NRC_CONDITIONS_NOT_CORRECT;
        }
        resp[0] = (uint8_t)(sid + 0x40u);
        resp[1] = 0x02u;
        resp[2] = UDS_DTC_STATUS_AVAILABILITY;
        for (i = 0; i < e->dtc_count; i++) {
            if ((e->dtcs[i].status & mask) != 0u) {
                if (pos + 4u > cap) {
                    return UDS_NRC_CONDITIONS_NOT_CORRECT;
                }
                put_be24(resp + pos, e->dtcs[i].code);
                resp[pos + 3u] = e->dtcs[i].status;
                pos += 4u;
            }
        }
        *out_len = pos;
        return 0;
    }
    if (report == 0x0Au) {
        if (len != 2u) {
            return UDS_NRC_INCORRECT_LENGTH;
        }
        if (cap < 3u) {
            return UDS_NRC_CONDITIONS_NOT_CORRECT;
        }
        resp[0] = (uint8_t)(sid + 0x40u);
        resp[1] = 0x0Au;
        resp[2] = UDS_DTC_STATUS_AVAILABILITY;
        for (i = 0; i < e->dtc_count; i++) {
            if (pos + 4u > cap) {
                return UDS_NRC_CONDITIONS_NOT_CORRECT;
            }
            put_be24(resp + pos, e->dtcs[i].code);
            resp[pos + 3u] = e->dtcs[i].status;
            pos += 4u;
        }
        *out_len = pos;
        return 0;
    }
    return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED;
}

static int read_single_did(const uds_engine_t *e, uint16_t did,
                           const uint8_t **data, size_t *data_len,
                           uint8_t *scratch)
{
    switch (did) {
    case UDS_DID_VIN:
        *data = (const uint8_t *)e->vin;
        *data_len = UDS_VIN_LEN;
        return 1;
    case UDS_DID_ECU_SERIAL:
        *data = (const uint8_t *)e->serial;
        *data_len = UDS_SERIAL_LEN;
        return 1;
    case UDS_DID_SPARE_PART:
        *data = (const uint8_t *)e->spare;
        *data_len = UDS_SPARE_LEN;
        return 1;
    case UDS_DID_SW_VERSION:
        *data = (const uint8_t *)e->sw_version;
        *data_len = UDS_SW_LEN;
        return 1;
    case UDS_DID_ACTIVE_SESSION:
        scratch[0] = e->session;
        *data = scratch;
        *data_len = 1u;
        return 1;
    case UDS_DID_CONFIG:
        *data = (const uint8_t *)e->config;
        *data_len = e->config_len;
        return 1;
    default:
        return 0;
    }
}

static int svc_read_data(uds_engine_t *e, uint8_t sid, const uint8_t *req,
                         size_t len, uint8_t *resp, size_t cap, size_t *out_len)
{
    size_t pos = 1u;
    size_t off;
    if (len < 3u || ((len - 1u) % 2u) != 0u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    if (cap < 3u) {
        return UDS_NRC_CONDITIONS_NOT_CORRECT;
    }
    resp[0] = (uint8_t)(sid + 0x40u);
    for (off = 1u; off < len; off += 2u) {
        uint16_t did = (uint16_t)(((uint16_t)req[off] << 8) | req[off + 1u]);
        const uint8_t *data = NULL;
        size_t dlen = 0u;
        uint8_t scratch[1];
        if (!read_single_did(e, did, &data, &dlen, scratch)) {
            return UDS_NRC_REQUEST_OUT_OF_RANGE;
        }
        if (pos + 2u + dlen > cap) {
            return UDS_NRC_CONDITIONS_NOT_CORRECT;
        }
        resp[pos++] = req[off];
        resp[pos++] = req[off + 1u];
        memcpy(resp + pos, data, dlen);
        pos += dlen;
    }
    *out_len = pos;
    return 0;
}

static int svc_security_access(uds_engine_t *e, uint8_t sid, uint8_t sub,
                               const uint8_t *req, size_t len, uint64_t now_ms,
                               uint8_t *resp, size_t cap, size_t *out_len)
{
    if (len < 2u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    if (sub == 0x01u) {
        /* requestSeed */
        uint8_t seed[4];
        if (len != 2u) {
            return UDS_NRC_INCORRECT_LENGTH;
        }
        if (e->lockout_until_ms != 0u && now_ms < e->lockout_until_ms) {
            return UDS_NRC_REQUIRED_TIME_DELAY;
        }
        if (cap < 6u) {
            return UDS_NRC_CONDITIONS_NOT_CORRECT;
        }
        resp[0] = (uint8_t)(sid + 0x40u);
        resp[1] = 0x01u;
        if (e->security_level >= 1u) {
            memset(seed, 0, sizeof(seed));
        } else {
            next_seed(e, seed);
            memcpy(e->seed, seed, sizeof(seed));
            e->seed_pending = 1u;
        }
        memcpy(resp + 2, seed, sizeof(seed));
        *out_len = 6u;
        return 0;
    }
    if (sub == 0x02u) {
        /* sendKey */
        uint32_t got;
        uint32_t want;
        if (len != 6u) {
            return UDS_NRC_INCORRECT_LENGTH;
        }
        if (e->lockout_until_ms != 0u && now_ms < e->lockout_until_ms) {
            return UDS_NRC_REQUIRED_TIME_DELAY;
        }
        if (!e->seed_pending) {
            return UDS_NRC_REQUEST_SEQUENCE_ERROR;
        }
        if (cap < 2u) {
            return UDS_NRC_CONDITIONS_NOT_CORRECT;
        }
        got = get_be32(req + 2);
        want = uds_key_from_seed(get_be32(e->seed));
        e->seed_pending = 0u;
        if (got != want) {
            e->failed_attempts++;
            if (e->failed_attempts >= UDS_SECURITY_MAX_ATTEMPTS) {
                e->lockout_until_ms = now_ms + UDS_SECURITY_DELAY_MS;
                emit_event(e, "security_lockout", (int)e->failed_attempts, 0);
                return UDS_NRC_EXCEEDED_ATTEMPTS;
            }
            emit_event(e, "security_invalid_key", (int)e->failed_attempts, 0);
            return UDS_NRC_INVALID_KEY;
        }
        e->failed_attempts = 0u;
        e->lockout_until_ms = 0u;
        e->security_level = 1u;
        emit_event(e, "security_unlocked", 1, 0);
        resp[0] = (uint8_t)(sid + 0x40u);
        resp[1] = 0x02u;
        *out_len = 2u;
        return 0;
    }
    return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED;
}

static int svc_write_data(uds_engine_t *e, uint8_t sid, const uint8_t *req,
                          size_t len, uint8_t *resp, size_t cap, size_t *out_len)
{
    uint16_t did;
    const uint8_t *data;
    size_t dlen;
    if (len < 4u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    did = (uint16_t)(((uint16_t)req[1] << 8) | req[2]);
    data = req + 3;
    dlen = len - 3u;
    if (did == UDS_DID_VIN) {
        size_t i;
        if (dlen != UDS_VIN_LEN) {
            return UDS_NRC_INCORRECT_LENGTH;
        }
        if (e->session != UDS_SESSION_PROGRAMMING) {
            return UDS_NRC_CONDITIONS_NOT_CORRECT;
        }
        if (e->security_level < 1u) {
            return UDS_NRC_SECURITY_ACCESS_DENIED;
        }
        for (i = 0; i < UDS_VIN_LEN; i++) {
            if (!valid_vin_char(data[i])) {
                return UDS_NRC_REQUEST_OUT_OF_RANGE;
            }
        }
        memcpy(e->vin, data, UDS_VIN_LEN);
        e->vin[UDS_VIN_LEN] = '\0';
    } else if (did == UDS_DID_CONFIG) {
        if (dlen < 1u || dlen > UDS_CONFIG_MAX) {
            return UDS_NRC_INCORRECT_LENGTH;
        }
        if (e->session != UDS_SESSION_EXTENDED) {
            return UDS_NRC_CONDITIONS_NOT_CORRECT;
        }
        if (e->security_level < 1u) {
            return UDS_NRC_SECURITY_ACCESS_DENIED;
        }
        memcpy(e->config, data, dlen);
        e->config[dlen] = '\0';
        e->config_len = dlen;
    } else {
        /* Unknown or read-only identifiers are both out of range for 0x2E. */
        return UDS_NRC_REQUEST_OUT_OF_RANGE;
    }
    if (cap < 3u) {
        return UDS_NRC_CONDITIONS_NOT_CORRECT;
    }
    resp[0] = (uint8_t)(sid + 0x40u);
    resp[1] = req[1];
    resp[2] = req[2];
    *out_len = 3u;
    emit_event(e, "did_written", (int)did, (int)dlen);
    return 0;
}

static int svc_routine_control(uds_engine_t *e, uint8_t sid, uint8_t sub,
                               const uint8_t *req, size_t len, uint64_t now_ms,
                               uint8_t *resp, size_t cap, size_t *out_len,
                               int suppress, int *pending)
{
    uint16_t rid;
    if (len < 4u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    if (sub < 0x01u || sub > 0x03u) {
        return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED;
    }
    rid = (uint16_t)(((uint16_t)req[2] << 8) | req[3]);
    if (rid == UDS_ROUTINE_QUICK_CHECK) {
        if (sub != 0x01u) {
            return UDS_NRC_CONDITIONS_NOT_CORRECT;
        }
        if (cap < 5u) {
            return UDS_NRC_CONDITIONS_NOT_CORRECT;
        }
        resp[0] = (uint8_t)(sid + 0x40u);
        resp[1] = 0x01u;
        resp[2] = req[2];
        resp[3] = req[3];
        resp[4] = 0x00u; /* routineStatusRecord: pass */
        *out_len = 5u;
        return 0;
    }
    if (rid == UDS_ROUTINE_SELF_TEST) {
        if (sub == 0x01u) {
            if (e->session != UDS_SESSION_EXTENDED) {
                return UDS_NRC_CONDITIONS_NOT_CORRECT;
            }
            if (e->security_level < 1u) {
                return UDS_NRC_SECURITY_ACCESS_DENIED;
            }
            if (e->pending_active) {
                return UDS_NRC_BUSY_REPEAT_REQUEST;
            }
            e->pending_active = 1u;
            e->pending_routine = 0x03u;
            e->pending_suppress = (uint8_t)suppress;
            e->pending_started_ms = now_ms;
            e->pending_due_ms = now_ms + UDS_SELFTEST_DURATION_MS;
            e->selftest_done = 0u;
            e->selftest_checks = 0u;
            e->response_pending_total++;
            if (cap < 3u) {
                return UDS_NRC_CONDITIONS_NOT_CORRECT;
            }
            resp[0] = 0x7Fu;
            resp[1] = sid;
            resp[2] = UDS_NRC_RESPONSE_PENDING;
            *out_len = 3u;
            *pending = 1;
            emit_event(e, "selftest_started", (int)rid, (int)UDS_SELFTEST_DURATION_MS);
            return 0;
        }
        if (sub == 0x02u) {
            if (!e->pending_active || e->pending_routine != 0x03u) {
                return UDS_NRC_REQUEST_SEQUENCE_ERROR;
            }
            e->pending_active = 0u;
            emit_event(e, "selftest_cancelled", (int)rid, 0);
            if (cap < 5u) {
                return UDS_NRC_CONDITIONS_NOT_CORRECT;
            }
            resp[0] = (uint8_t)(sid + 0x40u);
            resp[1] = 0x02u;
            resp[2] = req[2];
            resp[3] = req[3];
            resp[4] = 0x00u;
            *out_len = 5u;
            return 0;
        }
        /* requestResults */
        if (e->pending_active) {
            return UDS_NRC_CONDITIONS_NOT_CORRECT;
        }
        if (!e->selftest_done) {
            return UDS_NRC_CONDITIONS_NOT_CORRECT;
        }
        if (cap < 6u) {
            return UDS_NRC_CONDITIONS_NOT_CORRECT;
        }
        resp[0] = (uint8_t)(sid + 0x40u);
        resp[1] = 0x03u;
        resp[2] = req[2];
        resp[3] = req[3];
        resp[4] = 0x00u;
        resp[5] = e->selftest_checks;
        *out_len = 6u;
        return 0;
    }
    return UDS_NRC_REQUEST_OUT_OF_RANGE;
}

static int svc_tester_present(uds_engine_t *e, uint8_t sid, uint8_t sub,
                              const uint8_t *req, size_t len,
                              uint8_t *resp, size_t cap, size_t *out_len)
{
    (void)e;
    (void)req;
    if (len != 2u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    if (sub != 0x00u) {
        return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED;
    }
    if (cap < 2u) {
        return UDS_NRC_CONDITIONS_NOT_CORRECT;
    }
    resp[0] = (uint8_t)(sid + 0x40u);
    resp[1] = 0x00u;
    *out_len = 2u;
    return 0;
}

static int svc_control_dtc_setting(uds_engine_t *e, uint8_t sid, uint8_t sub,
                                   const uint8_t *req, size_t len,
                                   uint8_t *resp, size_t cap, size_t *out_len)
{
    (void)req;
    if (len != 2u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    if (sub != 0x01u && sub != 0x02u) {
        return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED;
    }
    e->dtc_setting_on = (sub == 0x01u) ? 1u : 0u;
    emit_event(e, "dtc_setting", (int)sub, 0);
    if (cap < 2u) {
        return UDS_NRC_CONDITIONS_NOT_CORRECT;
    }
    resp[0] = (uint8_t)(sid + 0x40u);
    resp[1] = sub;
    *out_len = 2u;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Public request entry points                                               */
/* ------------------------------------------------------------------------- */

int uds_engine_process(uds_engine_t *e, const uint8_t *req, size_t req_len,
                       uint64_t now_ms, uint8_t *resp, size_t resp_cap,
                       size_t *resp_len)
{
    uint8_t sid;
    uint8_t sub = 0u;
    int has_subfn = 0;
    int suppress = 0;
    int pending = 0;
    int rc = 0;
    size_t out_len = 0u;

    *resp_len = 0u;
    if (req == NULL || req_len < 1u || resp == NULL || resp_cap < 3u) {
        return UDS_RESULT_FINAL;
    }
    sid = req[0];
    uds_engine_tick(e, now_ms);
    e->requests_total++;
    e->last_activity_ms = now_ms;

    switch (sid) {
    case UDS_SID_DIAG_SESSION_CONTROL:
    case UDS_SID_ECU_RESET:
    case UDS_SID_READ_DTC_INFO:
    case UDS_SID_SECURITY_ACCESS:
    case UDS_SID_ROUTINE_CONTROL:
    case UDS_SID_TESTER_PRESENT:
    case UDS_SID_CONTROL_DTC_SETTING:
        has_subfn = 1;
        break;
    default:
        has_subfn = 0;
        break;
    }
    if (has_subfn && req_len >= 2u) {
        suppress = (req[1] & 0x80u) != 0u;
        sub = (uint8_t)(req[1] & 0x7Fu);
    }

    if (e->pending_active && sid != UDS_SID_TESTER_PRESENT) {
        uint8_t nrc = UDS_NRC_BUSY_REPEAT_REQUEST;
        if (sid == UDS_SID_ROUTINE_CONTROL && sub == 0x02u) {
            /* Stop the running self-test. */
            e->pending_active = 0u;
            e->pending_suppress = 0u;
            resp[0] = (uint8_t)(sid + 0x40u);
            resp[1] = 0x02u;
            if (req_len >= 4u) {
                resp[2] = req[2];
                resp[3] = req[3];
                resp[4] = 0x00u;
                *resp_len = 5u;
            } else {
                *resp_len = make_negative(resp, resp_cap, sid, UDS_NRC_INCORRECT_LENGTH);
            }
            emit_event(e, "selftest_cancelled", UDS_ROUTINE_SELF_TEST, 0);
            return UDS_RESULT_FINAL;
        }
        *resp_len = make_negative(resp, resp_cap, sid, nrc);
        e->negative_responses_total++;
        return UDS_RESULT_FINAL;
    }

    switch (sid) {
    case UDS_SID_DIAG_SESSION_CONTROL:
        if (req_len < 2u) {
            rc = UDS_NRC_INCORRECT_LENGTH;
            break;
        }
        rc = svc_session_control(e, sid, sub, req, req_len, now_ms, resp, resp_cap, &out_len);
        break;
    case UDS_SID_ECU_RESET:
        if (req_len < 2u) {
            rc = UDS_NRC_INCORRECT_LENGTH;
            break;
        }
        rc = svc_ecu_reset(e, sid, sub, req, req_len, now_ms, resp, resp_cap, &out_len);
        break;
    case UDS_SID_CLEAR_DTC:
        rc = svc_clear_dtc(e, sid, req, req_len, resp, resp_cap, &out_len);
        break;
    case UDS_SID_READ_DTC_INFO:
        if (req_len < 2u) {
            rc = UDS_NRC_INCORRECT_LENGTH;
            break;
        }
        rc = svc_read_dtc_info(e, sid, sub, req, req_len, resp, resp_cap, &out_len);
        break;
    case UDS_SID_READ_DATA_BY_ID:
        rc = svc_read_data(e, sid, req, req_len, resp, resp_cap, &out_len);
        break;
    case UDS_SID_SECURITY_ACCESS:
        if (req_len < 2u) {
            rc = UDS_NRC_INCORRECT_LENGTH;
            break;
        }
        rc = svc_security_access(e, sid, sub, req, req_len, now_ms, resp, resp_cap, &out_len);
        break;
    case UDS_SID_WRITE_DATA_BY_ID:
        rc = svc_write_data(e, sid, req, req_len, resp, resp_cap, &out_len);
        break;
    case UDS_SID_ROUTINE_CONTROL:
        if (req_len < 2u) {
            rc = UDS_NRC_INCORRECT_LENGTH;
            break;
        }
        rc = svc_routine_control(e, sid, sub, req, req_len, now_ms, resp, resp_cap,
                                 &out_len, suppress, &pending);
        break;
    case UDS_SID_TESTER_PRESENT:
        if (req_len < 2u) {
            rc = UDS_NRC_INCORRECT_LENGTH;
            break;
        }
        rc = svc_tester_present(e, sid, sub, req, req_len, resp, resp_cap, &out_len);
        break;
    case UDS_SID_CONTROL_DTC_SETTING:
        if (req_len < 2u) {
            rc = UDS_NRC_INCORRECT_LENGTH;
            break;
        }
        rc = svc_control_dtc_setting(e, sid, sub, req, req_len, resp, resp_cap, &out_len);
        break;
    default:
        rc = UDS_NRC_SERVICE_NOT_SUPPORTED;
        break;
    }

    if (rc != 0) {
        *resp_len = make_negative(resp, resp_cap, sid, (uint8_t)rc);
        e->negative_responses_total++;
        return UDS_RESULT_FINAL;
    }
    if (pending) {
        *resp_len = out_len;
        return UDS_RESULT_PENDING;
    }
    if (suppress) {
        /* Suppress a positive response; negative responses above are never
         * suppressed. */
        *resp_len = 0u;
        return UDS_RESULT_NONE;
    }
    *resp_len = out_len;
    return UDS_RESULT_FINAL;
}

int uds_engine_poll(uds_engine_t *e, uint64_t now_ms, uint8_t *resp,
                    size_t resp_cap, size_t *resp_len)
{
    *resp_len = 0u;
    if (!e->pending_active) {
        return 0;
    }
    if (now_ms < e->pending_due_ms) {
        return 0;
    }
    e->pending_active = 0u;
    e->pending_final_duration_ms =
        (uint32_t)(now_ms - e->pending_started_ms);
    e->selftest_done = 1u;
    e->selftest_checks = 3u;
    emit_event(e, "selftest_finished", (int)e->pending_final_duration_ms, (int)e->selftest_checks);
    if (e->pending_suppress) {
        e->pending_suppress = 0u;
        *resp_len = 0u;
        return 1;
    }
    if (resp == NULL || resp_cap < 6u) {
        return 0;
    }
    resp[0] = 0x71u;
    resp[1] = 0x01u;
    resp[2] = (uint8_t)(UDS_ROUTINE_SELF_TEST >> 8);
    resp[3] = (uint8_t)(UDS_ROUTINE_SELF_TEST & 0xFFu);
    resp[4] = 0x00u; /* pass */
    resp[5] = e->selftest_checks;
    *resp_len = 6u;
    return 1;
}
