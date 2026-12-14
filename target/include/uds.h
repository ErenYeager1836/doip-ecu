/*
 * uds.h - portable ISO 14229-1 UDS diagnostic server engine.
 *
 * The engine has no OS dependencies: callers supply a monotonic time in
 * milliseconds and five bytes of seed material per SecurityAccess challenge.
 * It is compiled unchanged into the QNX uds_core service and into the host
 * test suite / host simulator.
 */
#ifndef DOIP_ECU_UDS_H
#define DOIP_ECU_UDS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Timing parameters (ISO 14229-2). */
#define UDS_P2_SERVER_MS 50u      /* normal response deadline                    */
#define UDS_P2_STAR_SERVER_MS 5000u /* deadline after NRC 0x78                   */
#define UDS_P2_STAR_UNITS 500u    /* P2* is reported in 10 ms units: 500 * 10 ms */
#define UDS_S3_SERVER_MS 5000u    /* non-default session idle timeout            */
#define UDS_SELFTEST_DURATION_MS 1200u
#define UDS_SECURITY_DELAY_MS 10000u
#define UDS_SECURITY_MAX_ATTEMPTS 3u

/* Sessions. */
#define UDS_SESSION_DEFAULT 0x01u
#define UDS_SESSION_PROGRAMMING 0x02u
#define UDS_SESSION_EXTENDED 0x03u

/* Services. */
#define UDS_SID_DIAG_SESSION_CONTROL 0x10u
#define UDS_SID_ECU_RESET 0x11u
#define UDS_SID_CLEAR_DTC 0x14u
#define UDS_SID_READ_DTC_INFO 0x19u
#define UDS_SID_READ_DATA_BY_ID 0x22u
#define UDS_SID_SECURITY_ACCESS 0x27u
#define UDS_SID_WRITE_DATA_BY_ID 0x2Eu
#define UDS_SID_ROUTINE_CONTROL 0x31u
#define UDS_SID_TESTER_PRESENT 0x3Eu
#define UDS_SID_CONTROL_DTC_SETTING 0x85u

/* Negative response codes. */
#define UDS_NRC_SERVICE_NOT_SUPPORTED 0x11u
#define UDS_NRC_SUBFUNCTION_NOT_SUPPORTED 0x12u
#define UDS_NRC_INCORRECT_LENGTH 0x13u
#define UDS_NRC_CONDITIONS_NOT_CORRECT 0x22u
#define UDS_NRC_REQUEST_SEQUENCE_ERROR 0x24u
#define UDS_NRC_REQUEST_OUT_OF_RANGE 0x31u
#define UDS_NRC_SECURITY_ACCESS_DENIED 0x33u
#define UDS_NRC_INVALID_KEY 0x35u
#define UDS_NRC_EXCEEDED_ATTEMPTS 0x36u
#define UDS_NRC_REQUIRED_TIME_DELAY 0x37u
#define UDS_NRC_RESPONSE_PENDING 0x78u
#define UDS_NRC_SUBFUNCTION_NOT_SUPPORTED_IN_SESSION 0x7Eu
#define UDS_NRC_SERVICE_NOT_SUPPORTED_IN_SESSION 0x7Fu
#define UDS_NRC_BUSY_REPEAT_REQUEST 0x21u

/* Data identifiers. */
#define UDS_DID_CONFIG 0xD001u       /* writable ASCII config (extended + L1) */
#define UDS_DID_ACTIVE_SESSION 0xF186u
#define UDS_DID_SPARE_PART 0xF187u
#define UDS_DID_ECU_SERIAL 0xF18Cu
#define UDS_DID_VIN 0xF190u          /* writable in programming + L1        */
#define UDS_DID_SW_VERSION 0xF195u

/* Routines. */
#define UDS_ROUTINE_QUICK_CHECK 0x0202u
#define UDS_ROUTINE_SELF_TEST 0x0203u

/* DTC status bits. */
#define UDS_DTC_STATUS_TEST_FAILED 0x01u
#define UDS_DTC_STATUS_CONFIRMED 0x08u
#define UDS_DTC_STATUS_AVAILABILITY 0xFFu

#define UDS_MAX_DTCS 8u
#define UDS_CONFIG_MAX 32u
#define UDS_VIN_LEN 17u
#define UDS_SERIAL_LEN 16u
#define UDS_SPARE_LEN 13u
#define UDS_SW_LEN 8u

/* Engine return codes for uds_engine_process(). */
#define UDS_RESULT_FINAL 0     /* resp holds a final positive/negative response */
#define UDS_RESULT_PENDING 1   /* resp holds 0x7F SID 0x78; poll for the final   */
#define UDS_RESULT_NONE 2      /* positive response suppressed; send nothing     */

typedef struct {
    uint32_t code;   /* 24-bit DTC, big-endian on the wire */
    uint8_t status;
} uds_dtc_t;

typedef void (*uds_seed_fn)(uint8_t out[5], void *ctx);
typedef void (*uds_event_fn)(void *ctx, const char *event, int a, int b);

typedef struct {
    uint8_t session;
    uint8_t security_level; /* 0 = locked, 1 = level 1 unlocked */
    uint8_t seed[4];
    uint8_t seed_pending;
    uint8_t failed_attempts;
    uint64_t lockout_until_ms;
    uint8_t dtc_setting_on;
    uint8_t pending_active;
    uint8_t pending_routine;
    uint8_t pending_suppress;
    uint64_t pending_due_ms;
    uint64_t pending_started_ms;
    uint64_t last_activity_ms;
    uint64_t reset_count;
    uint32_t pending_final_duration_ms;
    uint8_t selftest_done;
    uint8_t selftest_checks;

    uds_dtc_t dtcs[UDS_MAX_DTCS];
    size_t dtc_count;

    char vin[UDS_VIN_LEN + 1];
    char serial[UDS_SERIAL_LEN + 1];
    char spare[UDS_SPARE_LEN + 1];
    char sw_version[UDS_SW_LEN + 1];
    char config[UDS_CONFIG_MAX + 1];
    size_t config_len;

    uds_seed_fn fill_seed;
    void *seed_ctx;
    uds_event_fn on_event;
    void *event_ctx;

    /* Last request/response telemetry, useful for diagnostics. */
    uint32_t requests_total;
    uint32_t negative_responses_total;
    uint32_t response_pending_total;
} uds_engine_t;

/* UDS SecurityAccess level 1 key derivation. The same function is implemented
 * in tools/doip_ecu_test.py and tools/udsoncan_interop.py. */
uint32_t uds_key_from_seed(uint32_t seed);

void uds_engine_init(uds_engine_t *e, uint64_t now_ms);
void uds_engine_set_seed_source(uds_engine_t *e, uds_seed_fn fn, void *ctx);
void uds_engine_set_event_sink(uds_engine_t *e, uds_event_fn fn, void *ctx);

/* Advance timers: S3 session timeout, SecurityAccess lockout expiry. */
void uds_engine_tick(uds_engine_t *e, uint64_t now_ms);

/* Process one UDS request PDU. Returns UDS_RESULT_*. */
int uds_engine_process(uds_engine_t *e, const uint8_t *req, size_t req_len,
                       uint64_t now_ms, uint8_t *resp, size_t resp_cap,
                       size_t *resp_len);

/* Retrieve the final response of a pending routine. Returns 1 if resp is
 * filled, 0 if the routine is still running or nothing is pending. If the
 * original request suppressed positive responses, *resp_len is set to 0. */
int uds_engine_poll(uds_engine_t *e, uint64_t now_ms, uint8_t *resp,
                    size_t resp_cap, size_t *resp_len);

/* Local maintenance API (used by diagctl on the target). */
int uds_engine_add_dtc(uds_engine_t *e, uint32_t code, uint8_t status);
int uds_engine_clear_dtcs(uds_engine_t *e);
const char *uds_session_name(uint8_t session);
const char *uds_nrc_name(uint8_t nrc);

#ifdef __cplusplus
}
#endif

#endif /* DOIP_ECU_UDS_H */
