/* Host-side unit tests for the portable UDS engine. */
#include "uds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                            \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                      \
    } while (0)

static size_t req(uds_engine_t *e, uint64_t now, int *rc, uint8_t *out,
                  size_t cap, const uint8_t *in, size_t in_len)
{
    size_t out_len = 0;
    *rc = uds_engine_process(e, in, in_len, now, out, cap, &out_len);
    return out_len;
}

static int is_neg(const uint8_t *out, size_t n, uint8_t sid, uint8_t nrc)
{
    return n == 3 && out[0] == 0x7F && out[1] == sid && out[2] == nrc;
}

static void deterministic_seed(uint8_t out[5], void *ctx)
{
    static uint8_t counter = 0;
    (void)ctx;
    counter++;
    out[0] = 0x11;
    out[1] = 0x22;
    out[2] = 0x33;
    out[3] = counter;
    out[4] = 0xEE;
}

static void test_did_reads(uds_engine_t *e)
{
    uint8_t out[64];
    size_t n;
    int rc;
    const uint8_t read_vin[] = {0x22, 0xF1, 0x90};
    const uint8_t read_multi[] = {0x22, 0xF1, 0x95, 0xF1, 0x86};
    const uint8_t read_bad[] = {0x22, 0x12, 0x34};
    const uint8_t read_short[] = {0x22, 0xF1};

    n = req(e, 1000, &rc, out, sizeof(out), read_vin, sizeof(read_vin));
    CHECK(rc == UDS_RESULT_FINAL);
    CHECK(n == 20 && out[0] == 0x62 && out[1] == 0xF1 && out[2] == 0x90);
    CHECK(memcmp(out + 3, "1NX8D0ECU00000001", 17) == 0);

    n = req(e, 1000, &rc, out, sizeof(out), read_multi, sizeof(read_multi));
    CHECK(rc == UDS_RESULT_FINAL);
    CHECK(n == 14);
    CHECK(out[0] == 0x62 && out[1] == 0xF1 && out[2] == 0x95);
    CHECK(memcmp(out + 3, "QNX8.0.1", 8) == 0);
    CHECK(out[11] == 0xF1 && out[12] == 0x86 && out[13] == 0x01);

    n = req(e, 1000, &rc, out, sizeof(out), read_bad, sizeof(read_bad));
    CHECK(is_neg(out, n, 0x22, UDS_NRC_REQUEST_OUT_OF_RANGE));

    n = req(e, 1000, &rc, out, sizeof(out), read_short, sizeof(read_short));
    CHECK(is_neg(out, n, 0x22, UDS_NRC_INCORRECT_LENGTH));
}

static void test_sessions_and_security(uds_engine_t *e, uint64_t *now)
{
    uint8_t out[64];
    uint8_t in[16];
    size_t n;
    int rc;
    uint32_t seed;
    uint32_t key;

    /* Active session DID first: 62 F1 86 01 (4 bytes). */
    {
        const uint8_t r[] = {0x22, 0xF1, 0x86};
        n = req(e, *now, &rc, out, sizeof(out), r, sizeof(r));
        CHECK(n == 4 && out[0] == 0x62 && out[1] == 0xF1 && out[2] == 0x86 && out[3] == 0x01);
    }

    /* Extended session. */
    {
        const uint8_t r[] = {0x10, 0x03};
        n = req(e, *now, &rc, out, sizeof(out), r, sizeof(r));
        CHECK(n == 6 && out[0] == 0x50 && out[1] == 0x03);
        CHECK(out[2] == 0x00 && out[3] == 0x32 && out[4] == 0x01 && out[5] == 0xF4);
        CHECK(e->session == UDS_SESSION_EXTENDED);
    }

    /* Write config while locked -> NRC 0x33. */
    {
        const uint8_t r[] = {0x2E, 0xD0, 0x01, 'a', 'b', 'c'};
        n = req(e, *now, &rc, out, sizeof(out), r, sizeof(r));
        CHECK(is_neg(out, n, 0x2E, UDS_NRC_SECURITY_ACCESS_DENIED));
    }

    /* requestSeed */
    {
        const uint8_t r[] = {0x27, 0x01};
        n = req(e, *now, &rc, out, sizeof(out), r, sizeof(r));
        CHECK(n == 6 && out[0] == 0x67 && out[1] == 0x01);
        seed = ((uint32_t)out[2] << 24) | ((uint32_t)out[3] << 16) |
               ((uint32_t)out[4] << 8) | out[5];
        CHECK(seed != 0);
    }

    /* Bad key #1 -> 0x35. */
    key = uds_key_from_seed(seed) ^ 1u;
    in[0] = 0x27; in[1] = 0x02;
    in[2] = (uint8_t)(key >> 24); in[3] = (uint8_t)(key >> 16);
    in[4] = (uint8_t)(key >> 8); in[5] = (uint8_t)key;
    n = req(e, *now, &rc, out, sizeof(out), in, 6);
    CHECK(is_neg(out, n, 0x27, UDS_NRC_INVALID_KEY));
    CHECK(e->failed_attempts == 1);

    /* sendKey without a pending seed -> 0x24. */
    n = req(e, *now, &rc, out, sizeof(out), in, 6);
    CHECK(is_neg(out, n, 0x27, UDS_NRC_REQUEST_SEQUENCE_ERROR));

    /* Fresh seed, good key. */
    {
        const uint8_t r[] = {0x27, 0x01};
        n = req(e, *now, &rc, out, sizeof(out), r, sizeof(r));
        CHECK(n == 6 && out[0] == 0x67);
        seed = ((uint32_t)out[2] << 24) | ((uint32_t)out[3] << 16) |
               ((uint32_t)out[4] << 8) | out[5];
        key = uds_key_from_seed(seed);
        in[0] = 0x27; in[1] = 0x02;
        in[2] = (uint8_t)(key >> 24); in[3] = (uint8_t)(key >> 16);
        in[4] = (uint8_t)(key >> 8); in[5] = (uint8_t)key;
        n = req(e, *now, &rc, out, sizeof(out), in, 6);
        CHECK(n == 2 && out[0] == 0x67 && out[1] == 0x02);
        CHECK(e->security_level == 1);
    }

    /* Already unlocked: requestSeed returns the all-zero seed. */
    {
        const uint8_t r[] = {0x27, 0x01};
        n = req(e, *now, &rc, out, sizeof(out), r, sizeof(r));
        CHECK(n == 6 && out[0] == 0x67 && out[1] == 0x01);
        CHECK(out[2] == 0 && out[3] == 0 && out[4] == 0 && out[5] == 0);
    }

    /* Write config now succeeds. */
    {
        const uint8_t r[] = {0x2E, 0xD0, 0x01, 'v', 'e', 'h', '-', 'm', 'o', 'd', 'e'};
        n = req(e, *now, &rc, out, sizeof(out), r, sizeof(r));
        CHECK(n == 3 && out[0] == 0x6E && out[1] == 0xD0 && out[2] == 0x01);
        CHECK(strcmp(e->config, "veh-mode") == 0);
    }
    {
        const uint8_t r[] = {0x22, 0xD0, 0x01};
        n = req(e, *now, &rc, out, sizeof(out), r, sizeof(r));
        CHECK(n == 3 + 8 && out[0] == 0x62 && memcmp(out + 3, "veh-mode", 8) == 0);
    }

    /* VIN write in extended session -> conditionsNotCorrect even when unlocked. */
    {
        const uint8_t r[] = {0x2E, 0xF1, 0x90, '1', 'H', 'G', 'C', 'M', '8', '2', '6',
                             '3', '3', 'A', '0', '0', '0', '0', '0', '1'};
        n = req(e, *now, &rc, out, sizeof(out), r, sizeof(r));
        CHECK(is_neg(out, n, 0x2E, UDS_NRC_CONDITIONS_NOT_CORRECT));
    }

    /* Programming session relocks security. */
    {
        const uint8_t r[] = {0x10, 0x02};
        n = req(e, *now, &rc, out, sizeof(out), r, sizeof(r));
        CHECK(n == 6 && out[0] == 0x50 && out[1] == 0x02);
        CHECK(e->session == UDS_SESSION_PROGRAMMING && e->security_level == 0);
    }

    /* VIN write locked -> 0x33. */
    {
        const uint8_t r[] = {0x2E, 0xF1, 0x90, '1', 'H', 'G', 'C', 'M', '8', '2', '6',
                             '3', '3', 'A', '0', '0', '0', '0', '0', '1'};
        n = req(e, *now, &rc, out, sizeof(out), r, sizeof(r));
        CHECK(is_neg(out, n, 0x2E, UDS_NRC_SECURITY_ACCESS_DENIED));
    }

    /* Unlock in programming session and write a valid VIN. */
    {
        const uint8_t rs[] = {0x27, 0x01};
        n = req(e, *now, &rc, out, sizeof(out), rs, sizeof(rs));
        CHECK(n == 6 && out[0] == 0x67);
        seed = ((uint32_t)out[2] << 24) | ((uint32_t)out[3] << 16) |
               ((uint32_t)out[4] << 8) | out[5];
        key = uds_key_from_seed(seed);
        in[0] = 0x27; in[1] = 0x02;
        in[2] = (uint8_t)(key >> 24); in[3] = (uint8_t)(key >> 16);
        in[4] = (uint8_t)(key >> 8); in[5] = (uint8_t)key;
        n = req(e, *now, &rc, out, sizeof(out), in, 6);
        CHECK(n == 2 && out[0] == 0x67 && out[1] == 0x02);
    }
    {
        const uint8_t good[] = {0x2E, 0xF1, 0x90, '1', 'H', 'G', 'C', 'M', '8', '2', '6',
                                '3', '3', 'A', '0', '0', '0', '0', '0', '1'};
        const uint8_t bad[] = {0x2E, 0xF1, 0x90, '1', 'H', 'G', 'C', 'M', '8', '2', '6',
                               '3', '3', 'A', '0', '0', '0', 'O', '0', '1'};
        n = req(e, *now, &rc, out, sizeof(out), good, sizeof(good));
        CHECK(n == 3 && out[0] == 0x6E && out[1] == 0xF1 && out[2] == 0x90);
        CHECK(memcmp(e->vin, "1HGCM82633A000001", 17) == 0);
        n = req(e, *now, &rc, out, sizeof(out), bad, sizeof(bad));
        CHECK(is_neg(out, n, 0x2E, UDS_NRC_REQUEST_OUT_OF_RANGE));
    }

    /* Back to extended; security must be locked again. */
    {
        const uint8_t r[] = {0x10, 0x03};
        n = req(e, *now, &rc, out, sizeof(out), r, sizeof(r));
        CHECK(n == 6 && out[1] == 0x03 && e->security_level == 0);
    }
}

static void test_lockout(uds_engine_t *e, uint64_t *now)
{
    uint8_t out[64];
    uint8_t in[6];
    size_t n;
    int rc;
    uint32_t seed;
    int i;
    const uint8_t seed_req[] = {0x27, 0x01};
    const uint8_t default_session[] = {0x10, 0x01};

    /* The lockout delay is independent of S3; run this in the default session
     * so the 10 s S3 timeout does not interleave with it. */
    n = req(e, *now, &rc, out, sizeof(out), default_session, sizeof(default_session));
    CHECK(n == 6 && out[1] == 0x01);

    for (i = 0; i < 3; i++) {
        n = req(e, *now, &rc, out, sizeof(out), seed_req, sizeof(seed_req));
        CHECK(n == 6 && out[0] == 0x67);
        seed = ((uint32_t)out[2] << 24) | ((uint32_t)out[3] << 16) |
               ((uint32_t)out[4] << 8) | out[5];
        /* Wrong key: increment then invert. */
        seed = uds_key_from_seed(seed) ^ 0x12345678u;
        in[0] = 0x27; in[1] = 0x02;
        in[2] = (uint8_t)(seed >> 24); in[3] = (uint8_t)(seed >> 16);
        in[4] = (uint8_t)(seed >> 8); in[5] = (uint8_t)seed;
        n = req(e, *now, &rc, out, sizeof(out), in, 6);
        if (i < 2) {
            CHECK(is_neg(out, n, 0x27, UDS_NRC_INVALID_KEY));
        } else {
            CHECK(is_neg(out, n, 0x27, UDS_NRC_EXCEEDED_ATTEMPTS));
        }
    }
    CHECK(e->lockout_until_ms == *now + UDS_SECURITY_DELAY_MS);

    n = req(e, *now + 100, &rc, out, sizeof(out), seed_req, sizeof(seed_req));
    CHECK(is_neg(out, n, 0x27, UDS_NRC_REQUIRED_TIME_DELAY));
    uds_engine_tick(e, *now + UDS_SECURITY_DELAY_MS - 1);
    CHECK(e->failed_attempts == 3);
    uds_engine_tick(e, *now + UDS_SECURITY_DELAY_MS);
    CHECK(e->failed_attempts == 0 && e->lockout_until_ms == 0);
    n = req(e, *now + UDS_SECURITY_DELAY_MS, &rc, out, sizeof(out), seed_req, sizeof(seed_req));
    CHECK(n == 6 && out[0] == 0x67);
    *now += UDS_SECURITY_DELAY_MS;
}

static void unlock_extended(uds_engine_t *e, uint64_t now)
{
    uint8_t out[64];
    int rc;
    size_t n;
    uint32_t seed, key;
    uint8_t in[6];
    const uint8_t ext[] = {0x10, 0x03};
    const uint8_t rs[] = {0x27, 0x01};
    n = req(e, now, &rc, out, sizeof(out), ext, sizeof(ext));
    CHECK(n == 6);
    n = req(e, now, &rc, out, sizeof(out), rs, sizeof(rs));
    CHECK(n == 6 && out[0] == 0x67);
    seed = ((uint32_t)out[2] << 24) | ((uint32_t)out[3] << 16) |
           ((uint32_t)out[4] << 8) | out[5];
    key = uds_key_from_seed(seed);
    in[0] = 0x27; in[1] = 0x02;
    in[2] = (uint8_t)(key >> 24); in[3] = (uint8_t)(key >> 16);
    in[4] = (uint8_t)(key >> 8); in[5] = (uint8_t)key;
    n = req(e, now, &rc, out, sizeof(out), in, 6);
    CHECK(n == 2 && out[0] == 0x67 && out[1] == 0x02);
}

static void test_dtcs(uds_engine_t *e, uint64_t now)
{
    uint8_t out[64];
    size_t n;
    int rc;
    const uint8_t num_all[] = {0x19, 0x01, 0xFF};
    const uint8_t num_failed[] = {0x19, 0x01, 0x01};
    const uint8_t by_mask[] = {0x19, 0x02, 0x01};
    const uint8_t all[] = {0x19, 0x0A};
    const uint8_t bad_report[] = {0x19, 0x04, 0xFF};
    const uint8_t clear_all[] = {0x14, 0xFF, 0xFF, 0xFF};
    const uint8_t clear_bad[] = {0x14, 0x00, 0x00, 0x01};
    const uint8_t dtc_off[] = {0x85, 0x02};
    const uint8_t dtc_on[] = {0x85, 0x01};

    n = req(e, now, &rc, out, sizeof(out), num_all, sizeof(num_all));
    CHECK(n == 6 && out[0] == 0x59 && out[1] == 0x01 && out[3] == 0x01);
    CHECK(out[4] == 0x00 && out[5] == 0x02);
    n = req(e, now, &rc, out, sizeof(out), num_failed, sizeof(num_failed));
    CHECK(n == 6 && out[4] == 0x00 && out[5] == 0x01);
    n = req(e, now, &rc, out, sizeof(out), by_mask, sizeof(by_mask));
    CHECK(n == 7 && out[0] == 0x59 && out[1] == 0x02 && out[2] == 0xFF);
    CHECK(out[3] == 0x01 && out[4] == 0x02 && out[5] == 0x03 && out[6] == 0x09);
    n = req(e, now, &rc, out, sizeof(out), all, sizeof(all));
    CHECK(n == 11 && out[0] == 0x59 && out[1] == 0x0A);
    n = req(e, now, &rc, out, sizeof(out), bad_report, sizeof(bad_report));
    CHECK(is_neg(out, n, 0x19, UDS_NRC_SUBFUNCTION_NOT_SUPPORTED));
    n = req(e, now, &rc, out, sizeof(out), clear_bad, sizeof(clear_bad));
    CHECK(is_neg(out, n, 0x14, UDS_NRC_REQUEST_OUT_OF_RANGE));
    n = req(e, now, &rc, out, sizeof(out), clear_all, sizeof(clear_all));
    CHECK(n == 1 && out[0] == 0x54);
    n = req(e, now, &rc, out, sizeof(out), num_all, sizeof(num_all));
    CHECK(n == 6 && out[4] == 0 && out[5] == 0);

    n = req(e, now, &rc, out, sizeof(out), dtc_off, sizeof(dtc_off));
    CHECK(n == 2 && out[0] == 0xC5 && out[1] == 0x02);
    CHECK(uds_engine_add_dtc(e, 0x123456, 0x09) == 0);
    CHECK(e->dtc_count == 0); /* DTC setting off: fault not stored */
    n = req(e, now, &rc, out, sizeof(out), dtc_on, sizeof(dtc_on));
    CHECK(n == 2 && out[0] == 0xC5 && out[1] == 0x01);
    CHECK(uds_engine_add_dtc(e, 0x123456, 0x09) == 0);
    CHECK(e->dtc_count == 1);
    n = req(e, now, &rc, out, sizeof(out), by_mask, sizeof(by_mask));
    CHECK(n == 7 && out[3] == 0x12 && out[4] == 0x34 && out[5] == 0x56 && out[6] == 0x09);
}

static void test_routines_and_pending(uds_engine_t *e, uint64_t *now)
{
    uint8_t out[64];
    size_t n;
    int rc;
    uint64_t t0 = *now;
    const uint8_t quick[] = {0x31, 0x01, 0x02, 0x02};
    const uint8_t self_start[] = {0x31, 0x01, 0x02, 0x03};
    const uint8_t self_results[] = {0x31, 0x03, 0x02, 0x03};
    const uint8_t unknown[] = {0x31, 0x01, 0x12, 0x34};
    const uint8_t read_vin[] = {0x22, 0xF1, 0x90};
    const uint8_t tp[] = {0x3E, 0x00};

    n = req(e, t0, &rc, out, sizeof(out), quick, sizeof(quick));
    CHECK(rc == UDS_RESULT_FINAL && n == 5 && out[0] == 0x71 && out[1] == 0x01);
    CHECK(out[2] == 0x02 && out[3] == 0x02 && out[4] == 0x00);
    n = req(e, t0, &rc, out, sizeof(out), unknown, sizeof(unknown));
    CHECK(is_neg(out, n, 0x31, UDS_NRC_REQUEST_OUT_OF_RANGE));
    n = req(e, t0, &rc, out, sizeof(out), self_results, sizeof(self_results));
    CHECK(is_neg(out, n, 0x31, UDS_NRC_CONDITIONS_NOT_CORRECT));

    /* Start self-test in the default session -> conditionsNotCorrect. */
    n = req(e, t0, &rc, out, sizeof(out), self_start, sizeof(self_start));
    CHECK(is_neg(out, n, 0x31, UDS_NRC_CONDITIONS_NOT_CORRECT));

    unlock_extended(e, t0);
    n = req(e, t0, &rc, out, sizeof(out), self_start, sizeof(self_start));
    CHECK(rc == UDS_RESULT_PENDING && n == 3);
    CHECK(is_neg(out, n, 0x31, UDS_NRC_RESPONSE_PENDING));
    CHECK(e->pending_active == 1);

    /* A second request while pending gets NRC 0x21; TesterPresent is allowed. */
    n = req(e, t0 + 10, &rc, out, sizeof(out), read_vin, sizeof(read_vin));
    CHECK(is_neg(out, n, 0x22, UDS_NRC_BUSY_REPEAT_REQUEST));
    n = req(e, t0 + 20, &rc, out, sizeof(out), tp, sizeof(tp));
    CHECK(n == 2 && out[0] == 0x7E && out[1] == 0x00);

    /* Poll before deadline returns nothing; after deadline returns result. */
    {
        size_t poll_len = 0;
        CHECK(uds_engine_poll(e, t0 + 100, out, sizeof(out), &poll_len) == 0);
        CHECK(e->pending_active == 1);
        CHECK(uds_engine_poll(e, t0 + UDS_SELFTEST_DURATION_MS - 1, out, sizeof(out), &poll_len) == 0);
        CHECK(uds_engine_poll(e, t0 + UDS_SELFTEST_DURATION_MS, out, sizeof(out), &poll_len) == 1);
        CHECK(poll_len == 6 && out[0] == 0x71 && out[1] == 0x01 && out[2] == 0x02 && out[3] == 0x03);
        CHECK(out[4] == 0x00 && out[5] == 0x03);
        CHECK(e->pending_active == 0);
    }
    *now = t0 + UDS_SELFTEST_DURATION_MS;

    /* requestResults now returns the stored outcome. */
    n = req(e, *now, &rc, out, sizeof(out), self_results, sizeof(self_results));
    CHECK(n == 6 && out[0] == 0x71 && out[1] == 0x03 && out[4] == 0x00 && out[5] == 0x03);
}

static void test_suppress_and_s3_and_reset(uds_engine_t *e, uint64_t *now)
{
    uint8_t out[64];
    size_t n;
    int rc;
    const uint8_t tp_suppress[] = {0x3E, 0x80};
    const uint8_t sess_default_suppress[] = {0x10, 0x81};
    const uint8_t bad_sid_suppress[] = {0x99, 0x80};
    const uint8_t ext[] = {0x10, 0x03};
    const uint8_t tp[] = {0x3E, 0x00};
    const uint8_t tp_bad[] = {0x3E, 0x01};
    const uint8_t tp_short[] = {0x3E};
    const uint8_t reset_hard[] = {0x11, 0x01};

    /* Open extended session with a fresh clock. */
    *now += 10000;
    n = req(e, *now, &rc, out, sizeof(out), ext, sizeof(ext));
    CHECK(n == 6 && out[1] == 0x03);
    CHECK(e->session == UDS_SESSION_EXTENDED);

    /* Suppressed positive response returns no bytes. */
    n = req(e, *now, &rc, out, sizeof(out), tp_suppress, sizeof(tp_suppress));
    CHECK(rc == UDS_RESULT_NONE && n == 0);
    n = req(e, *now, &rc, out, sizeof(out), sess_default_suppress, sizeof(sess_default_suppress));
    CHECK(rc == UDS_RESULT_NONE && n == 0);
    CHECK(e->session == UDS_SESSION_DEFAULT);
    /* Negative responses are never suppressed. */
    n = req(e, *now, &rc, out, sizeof(out), bad_sid_suppress, sizeof(bad_sid_suppress));
    CHECK(is_neg(out, n, 0x99, UDS_NRC_SERVICE_NOT_SUPPORTED));

    /* Malformed TesterPresent. */
    n = req(e, *now, &rc, out, sizeof(out), tp_bad, sizeof(tp_bad));
    CHECK(is_neg(out, n, 0x3E, UDS_NRC_SUBFUNCTION_NOT_SUPPORTED));
    n = req(e, *now, &rc, out, sizeof(out), tp_short, sizeof(tp_short));
    CHECK(is_neg(out, n, 0x3E, UDS_NRC_INCORRECT_LENGTH));

    /* S3 timeout: 4999 ms idle keeps extended, 5000 ms reverts to default. */
    n = req(e, *now, &rc, out, sizeof(out), ext, sizeof(ext));
    CHECK(n == 6);
    uds_engine_tick(e, *now + UDS_S3_SERVER_MS - 1);
    CHECK(e->session == UDS_SESSION_EXTENDED);
    uds_engine_tick(e, *now + UDS_S3_SERVER_MS);
    CHECK(e->session == UDS_SESSION_DEFAULT && e->security_level == 0);

    /* Keep-alive with TesterPresent prevents S3 timeout. */
    *now += UDS_S3_SERVER_MS + 1000;
    n = req(e, *now, &rc, out, sizeof(out), ext, sizeof(ext));
    CHECK(n == 6);
    *now += 4000;
    n = req(e, *now, &rc, out, sizeof(out), tp, sizeof(tp));
    CHECK(n == 2);
    uds_engine_tick(e, *now + 4999);
    CHECK(e->session == UDS_SESSION_EXTENDED);

    /* ECU reset returns to default and relocks but keeps DTCs. */
    n = req(e, *now + 10, &rc, out, sizeof(out), reset_hard, sizeof(reset_hard));
    CHECK(n == 2 && out[0] == 0x51 && out[1] == 0x01);
    CHECK(e->session == UDS_SESSION_DEFAULT && e->security_level == 0);
    CHECK(e->reset_count == 1);
}

int main(void)
{
    uds_engine_t engine;
    uint64_t now = 1000;
    int i;

    uds_engine_init(&engine, now);
    uds_engine_set_seed_source(&engine, deterministic_seed, NULL);
    test_did_reads(&engine);

    /* Fix the multi-DID length assertion precisely: 62 F195(8) F186(1). */
    test_sessions_and_security(&engine, &now);
    test_lockout(&engine, &now);
    test_dtcs(&engine, now);
    test_routines_and_pending(&engine, &now);
    test_suppress_and_s3_and_reset(&engine, &now);

    /* Fuzz-ish sanity: every single-byte SID and truncated payload must not
     * crash or overrun the output buffer. */
    for (i = 0; i < 256; i++) {
        uint8_t in[4] = {(uint8_t)i, 0x00, 0x00, 0x00};
        uint8_t out[16];
        size_t out_len = 0;
        int rc = uds_engine_process(&engine, in, (size_t)(i % 5), now + 100,
                                    out, sizeof(out), &out_len);
        CHECK(rc >= 0 && rc <= 2 && out_len <= sizeof(out));
    }

    /* Small output buffers must not overflow. */
    {
        uint8_t in[] = {0x22, 0xF1, 0x90};
        uint8_t out[2];
        size_t out_len = 0;
        int rc = uds_engine_process(&engine, in, sizeof(in), now + 100,
                                    out, sizeof(out), &out_len);
        CHECK(rc == UDS_RESULT_FINAL && out_len == 0);
    }

    printf("uds_engine tests: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
