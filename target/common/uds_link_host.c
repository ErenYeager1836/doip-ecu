/*
 * uds_link_host.c - in-process UDS link for the Linux host simulator and tests.
 * Not used in the QNX target build (see uds_link_qnx.c).
 */
#include "uds_link.h"
#include "uds.h"
#include "uds_ipc.h"
#include "platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct uds_link {
    uds_engine_t engine;
};

static void host_seed(uint8_t out[5], void *ctx)
{
    (void)ctx;
    FILE *f = fopen("/dev/urandom", "rb");
    if (f != NULL) {
        if (fread(out, 1, 5, f) == 5) {
            fclose(f);
            return;
        }
        fclose(f);
    }
    /* Fallback for constrained environments. */
    {
        uint64_t x = doip_now_ms() ^ 0xA5A5A5A5DEADBEEFull;
        int i;
        for (i = 0; i < 5; i++) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            out[i] = (uint8_t)(x >> 24);
        }
    }
}

static void host_event(void *ctx, const char *event, int a, int b)
{
    (void)ctx;
    doip_log("uds_engine event=%s a=0x%x b=0x%x", event, a, b);
}

uds_link_t *uds_link_create(void)
{
    uds_link_t *link = calloc(1, sizeof(*link));
    if (link == NULL) {
        return NULL;
    }
    uds_engine_init(&link->engine, doip_now_ms());
    uds_engine_set_seed_source(&link->engine, host_seed, NULL);
    uds_engine_set_event_sink(&link->engine, host_event, NULL);
    return link;
}

void uds_link_destroy(uds_link_t *link)
{
    free(link);
}

int uds_link_request(uds_link_t *link, const uint8_t *req, size_t req_len,
                     uint8_t *resp, size_t resp_cap, size_t *out_len)
{
    uint64_t now = doip_now_ms();
    int rc;
    if (link == NULL || req_len > UDS_IPC_MAX_DATA) {
        return UDS_LINK_ERROR;
    }
    rc = uds_engine_process(&link->engine, req, req_len, now, resp, resp_cap, out_len);
    if (rc == UDS_RESULT_PENDING) {
        return UDS_LINK_PENDING;
    }
    if (rc == UDS_RESULT_NONE) {
        *out_len = 0;
        return UDS_LINK_NONE;
    }
    return UDS_LINK_FINAL;
}

int uds_link_poll(uds_link_t *link, uint8_t *resp, size_t resp_cap,
                  size_t *out_len)
{
    if (link == NULL) {
        return -1;
    }
    return uds_engine_poll(&link->engine, doip_now_ms(), resp, resp_cap, out_len);
}

int uds_link_inject_dtc(uds_link_t *link, uint32_t code, uint8_t status)
{
    if (link == NULL) {
        return -1;
    }
    return uds_engine_add_dtc(&link->engine, code, status);
}

int uds_link_clear_dtcs(uds_link_t *link)
{
    if (link == NULL) {
        return -1;
    }
    return uds_engine_clear_dtcs(&link->engine);
}

int uds_link_status(uds_link_t *link, char *buf, size_t cap)
{
    uds_engine_t *e;
    int n;
    size_t i;
    size_t pos;
    if (link == NULL || buf == NULL || cap == 0) {
        return -1;
    }
    e = &link->engine;
    n = snprintf(buf, cap,
                 "{\"session\":\"%s\",\"security_level\":%u,\"dtc_setting\":%u,"
                 "\"dtc_count\":%zu,\"pending\":%u,\"requests\":%u,"
                 "\"negative_responses\":%u,\"response_pending\":%u,"
                 "\"reset_count\":%llu,\"vin\":\"%s\",\"config\":\"%s\",\"dtcs\":[",
                 uds_session_name(e->session), (unsigned)e->security_level,
                 (unsigned)e->dtc_setting_on, e->dtc_count,
                 (unsigned)e->pending_active, e->requests_total,
                 e->negative_responses_total, e->response_pending_total,
                 (unsigned long long)e->reset_count, e->vin, e->config);
    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    pos = (size_t)n;
    for (i = 0; i < e->dtc_count; i++) {
        int m = snprintf(buf + pos, cap - pos, "%s{\"code\":\"0x%06X\",\"status\":%u}",
                         i == 0 ? "" : ",", (unsigned)e->dtcs[i].code,
                         (unsigned)e->dtcs[i].status);
        if (m < 0 || (size_t)m >= cap - pos) {
            return -1;
        }
        pos += (size_t)m;
    }
    n = snprintf(buf + pos, cap - pos, "]}");
    if (n < 0 || (size_t)n >= cap - pos) {
        return -1;
    }
    return (int)(pos + (size_t)n);
}
