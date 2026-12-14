/*
 * uds_core.c - QNX 8.0 diagnostic ECU engine process.
 *
 * A separate, restartable process from doipd. It publishes the QNX name
 * "uds_ecu" with name_attach() and serves UDS requests over native QNX
 * channels:
 *
 *     doipd --MsgSend--> uds_core --MsgReply--> doipd
 *
 * The UDS protocol state machine itself lives in ../common/uds_engine.c (no
 * OS dependencies). This file adds the QNX-specific parts:
 *   - native message receive/reply loop
 *   - CLOCK_MONOTONIC timer pulse (SIGEV_PULSE) that drives S3 session
 *     timeout and SecurityAccess lockout expiry even when no request arrives
 *   - /dev/urandom seed source for SecurityAccess challenges
 *   - SCHED_FIFO priority 30
 *   - slog2 logging
 *   - local maintenance commands for diagctl (status, inject/clear DTC)
 */
#include "platform.h"
#include "uds.h"
#include "uds_ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#define UDS_PULSE_TICK (_PULSE_CODE_MINAVAIL + 1)
#define UDS_TICK_MS 100u
#define UDS_CORE_PRIORITY 30

static uds_engine_t g_engine;
static name_attach_t *g_attach;
static timer_t g_timer;
static int g_timer_armed;

static uds_ipc_req_t g_req;
static uds_ipc_rsp_t g_rsp;

static void seed_from_urandom(uint8_t out[5], void *ctx)
{
    int fd;
    ssize_t n;
    (void)ctx;
    fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        n = read(fd, out, 5u);
        close(fd);
        if (n == 5) {
            return;
        }
    }
    {
        uint64_t x = doip_now_ms() ^ ((uint64_t)getpid() << 32) ^ 0x9E3779B97F4A7C15ull;
        int i;
        for (i = 0; i < 5; i++) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            out[i] = (uint8_t)(x >> 32);
        }
    }
}

static void engine_event(void *ctx, const char *event, int a, int b)
{
    (void)ctx;
    doip_log("uds_engine event: %s (a=0x%X b=0x%X)", event, (unsigned)a, (unsigned)b);
}

static int format_status(char *buf, size_t cap)
{
    int n;
    size_t i;
    size_t pos;
    n = snprintf(buf, cap,
                 "{\"session\":\"%s\",\"security_level\":%u,\"dtc_setting\":%u,"
                 "\"dtc_count\":%zu,\"pending\":%u,\"requests\":%u,"
                 "\"negative_responses\":%u,\"response_pending\":%u,"
                 "\"reset_count\":%llu,\"selftest_done\":%u,\"vin\":\"%s\","
                 "\"config\":\"%s\",\"dtcs\":[",
                 uds_session_name(g_engine.session),
                 (unsigned)g_engine.security_level,
                 (unsigned)g_engine.dtc_setting_on, g_engine.dtc_count,
                 (unsigned)g_engine.pending_active, g_engine.requests_total,
                 g_engine.negative_responses_total,
                 g_engine.response_pending_total,
                 (unsigned long long)g_engine.reset_count,
                 (unsigned)g_engine.selftest_done, g_engine.vin,
                 g_engine.config);
    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    pos = (size_t)n;
    for (i = 0; i < g_engine.dtc_count; i++) {
        int m = snprintf(buf + pos, cap - pos,
                         "%s{\"code\":\"0x%06X\",\"status\":%u}",
                         i == 0u ? "" : ",", (unsigned)g_engine.dtcs[i].code,
                         (unsigned)g_engine.dtcs[i].status);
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

static void handle_request(const uds_ipc_req_t *req, uds_ipc_rsp_t *rsp)
{
    uint64_t now = doip_now_ms();
    memset(rsp, 0, sizeof(*rsp));
    rsp->magic = UDS_IPC_MAGIC;

    switch (req->cmd) {
    case UDS_CMD_REQUEST: {
        uint8_t out[UDS_IPC_MAX_DATA];
        size_t out_len = 0u;
        int rc;
        if (req->len == 0u || req->len > UDS_IPC_MAX_DATA) {
            rsp->status = UDS_IPC_ERROR;
            break;
        }
        rc = uds_engine_process(&g_engine, req->data, req->len, now,
                                out, sizeof(out), &out_len);
        if (out_len > UDS_IPC_MAX_DATA) {
            rsp->status = UDS_IPC_ERROR;
            break;
        }
        if (out_len > 0u) {
            memcpy(rsp->data, out, out_len);
        }
        rsp->len = (uint32_t)out_len;
        if (rc == UDS_RESULT_PENDING) {
            rsp->status = UDS_IPC_PENDING;
        } else if (rc == UDS_RESULT_NONE) {
            rsp->status = UDS_IPC_NONE;
        } else {
            rsp->status = UDS_IPC_FINAL;
        }
        break;
    }
    case UDS_CMD_POLL: {
        uint8_t out[UDS_IPC_MAX_DATA];
        size_t out_len = 0u;
        int rc = uds_engine_poll(&g_engine, now, out, sizeof(out), &out_len);
        if (rc == 1) {
            if (out_len > 0u) {
                memcpy(rsp->data, out, out_len);
            }
            rsp->len = (uint32_t)out_len;
            rsp->status = (out_len == 0u) ? UDS_IPC_NONE : UDS_IPC_FINAL;
            doip_log("pending routine finished: final response len=%zu", out_len);
        } else {
            rsp->status = g_engine.pending_active ? UDS_IPC_STILL_PENDING
                                                  : UDS_IPC_NO_PENDING;
        }
        break;
    }
    case UDS_CMD_STATUS: {
        int n = format_status((char *)rsp->data, UDS_IPC_MAX_DATA - 1u);
        if (n < 0) {
            rsp->status = UDS_IPC_ERROR;
        } else {
            rsp->len = (uint32_t)n;
            rsp->status = UDS_IPC_OK;
        }
        break;
    }
    case UDS_CMD_INJECT_DTC: {
        uint32_t code = req->arg & 0xFFFFFFu;
        uint8_t status = (uint8_t)(req->len & 0xFFu);
        char text[96];
        int n;
        if (status == 0u) {
            status = UDS_DTC_STATUS_TEST_FAILED | UDS_DTC_STATUS_CONFIRMED;
        }
        if (!g_engine.dtc_setting_on) {
            n = snprintf(text, sizeof(text),
                         "DTC setting is OFF (send UDS 0x85 0x01 first)");
            (void)snprintf((char *)rsp->data, UDS_IPC_MAX_DATA, "%s", text);
            rsp->len = (uint32_t)strlen((char *)rsp->data);
            rsp->status = UDS_IPC_ERROR;
            break;
        }
        if (uds_engine_add_dtc(&g_engine, code, status) != 0) {
            rsp->status = UDS_IPC_ERROR;
            break;
        }
        n = snprintf(text, sizeof(text), "injected DTC 0x%06X status 0x%02X",
                     (unsigned)code, (unsigned)status);
        (void)snprintf((char *)rsp->data, UDS_IPC_MAX_DATA, "%s", text);
        rsp->len = (uint32_t)strlen((char *)rsp->data);
        rsp->aux = status;
        rsp->status = UDS_IPC_OK;
        (void)n;
        break;
    }
    case UDS_CMD_CLEAR_DTC: {
        int old = (int)g_engine.dtc_count;
        (void)uds_engine_clear_dtcs(&g_engine);
        (void)snprintf((char *)rsp->data, UDS_IPC_MAX_DATA,
                       "cleared %d stored DTC(s)", old);
        rsp->len = (uint32_t)strlen((char *)rsp->data);
        rsp->status = UDS_IPC_OK;
        break;
    }
    default:
        rsp->status = UDS_IPC_ERROR;
        break;
    }
}

static int start_tick_timer(int chid)
{
    int coid;
    struct sigevent sev;
    struct itimerspec its;

    coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1) {
        doip_log("ConnectAttach for tick pulse failed: %s", strerror(errno));
        return -1;
    }
    SIGEV_PULSE_INIT(&sev, coid, UDS_CORE_PRIORITY, UDS_PULSE_TICK, 0);
    if (timer_create(CLOCK_MONOTONIC, &sev, &g_timer) != 0) {
        doip_log("timer_create failed: %s", strerror(errno));
        return -1;
    }
    memset(&its, 0, sizeof(its));
    its.it_value.tv_sec = 0;
    its.it_value.tv_nsec = (long)UDS_TICK_MS * 1000000L;
    its.it_interval.tv_sec = 0;
    its.it_interval.tv_nsec = (long)UDS_TICK_MS * 1000000L;
    if (timer_settime(g_timer, 0, &its, NULL) != 0) {
        doip_log("timer_settime failed: %s", strerror(errno));
        return -1;
    }
    g_timer_armed = 1;
    return 0;
}

static void set_realtime_priority(void)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = UDS_CORE_PRIORITY;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) == 0) {
        struct sched_param cur;
        memset(&cur, 0, sizeof(cur));
        (void)sched_getparam(0, &cur);
        doip_log("scheduler: SCHED_FIFO policy=%d priority=%d (requested %d)",
                 sched_getscheduler(0), cur.sched_priority, UDS_CORE_PRIORITY);
    } else {
        doip_log("scheduler: default policy (sched_setscheduler: %s)", strerror(errno));
    }
}

int main(int argc, char **argv)
{
    struct _msg_info info;
    int chid;

    (void)argc;
    (void)argv;
    doip_log_init("uds_core");
    uds_engine_init(&g_engine, doip_now_ms());
    uds_engine_set_seed_source(&g_engine, seed_from_urandom, NULL);
    uds_engine_set_event_sink(&g_engine, engine_event, NULL);

    g_attach = name_attach(NULL, UDS_IPC_SERVICE_NAME, 0);
    if (g_attach == NULL) {
        doip_log("name_attach('%s') failed: %s", UDS_IPC_SERVICE_NAME, strerror(errno));
        return 1;
    }
    chid = g_attach->chid;
    if (start_tick_timer(chid) != 0) {
        doip_log("continuing without timer pulses; engine ticks on each request");
    }
    /* Set SCHED_FIFO after channel and timer setup so no setup call can alter
     * the priority of the receive loop. */
    set_realtime_priority();
    doip_log("uds_core ready: channel '%s' chid=%d SCHED_FIFO=%d timer_pulse=%s",
             UDS_IPC_SERVICE_NAME, chid, UDS_CORE_PRIORITY,
             g_timer_armed ? "100ms" : "off");

    for (;;) {
        rcvid_t rcvid;
        uint64_t now;

        memset(&info, 0, sizeof(info));
        rcvid = MsgReceive(chid, &g_req, sizeof(g_req), &info);
        if (rcvid == -1) {
            if (errno == EINTR) {
                continue;
            }
            doip_log("MsgReceive failed: %s", strerror(errno));
            break;
        }
        if (rcvid == 0) {
            /* Pulse: the buffer starts with struct _pulse. */
            struct _pulse *pulse = (struct _pulse *)&g_req;
            now = doip_now_ms();
            uds_engine_tick(&g_engine, now);
            (void)pulse;
            continue;
        }
        if (info.msglen != (long)sizeof(g_req) || g_req.magic != UDS_IPC_MAGIC) {
            doip_log("rejecting malformed IPC message from pid=%d msglen=%lld",
                     (int)info.pid, (long long)info.msglen);
            g_rsp.magic = UDS_IPC_MAGIC;
            g_rsp.status = UDS_IPC_ERROR;
            g_rsp.len = 0u;
            (void)MsgReply(rcvid, 0, &g_rsp, sizeof(g_rsp));
            continue;
        }
        handle_request(&g_req, &g_rsp);
        if (MsgReply(rcvid, 0, &g_rsp, sizeof(g_rsp)) != 0) {
            doip_log("MsgReply failed: %s", strerror(errno));
        }
    }

    if (g_timer_armed) {
        (void)timer_delete(g_timer);
    }
    (void)name_detach(g_attach, 0);
    return 0;
}
