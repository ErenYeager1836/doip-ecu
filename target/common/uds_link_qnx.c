/*
 * uds_link_qnx.c - QNX native message-passing link from doipd to uds_core.
 *
 * Every UDS request is a synchronous MsgSend() to the uds_ecu name registered
 * by uds_core with name_attach(). uds_core blocks in MsgReceive(), processes
 * the request, and answers with MsgReply(). If uds_core is restarted, the
 * next call reconnects through the QNX name service automatically.
 */
#include "uds_link.h"
#include "uds_ipc.h"
#include "platform.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

struct uds_link {
    int coid;
};

static uds_ipc_req_t g_req;
static uds_ipc_rsp_t g_rsp;

static int ensure_connected(uds_link_t *link)
{
    if (link->coid >= 0) {
        return 0;
    }
    link->coid = name_open(UDS_IPC_SERVICE_NAME, 0);
    if (link->coid < 0) {
        return -1;
    }
    return 0;
}

static void drop_connection(uds_link_t *link)
{
    if (link->coid >= 0) {
        name_close(link->coid);
        link->coid = -1;
    }
}

static int uds_rpc(uds_link_t *link, uds_ipc_req_t *req, uds_ipc_rsp_t *rsp)
{
    int attempt;
    if (link == NULL) {
        return -1;
    }
    req->magic = UDS_IPC_MAGIC;
    for (attempt = 0; attempt < 2; attempt++) {
        long rc;
        if (ensure_connected(link) != 0) {
            return -1;
        }
        memset(rsp, 0, sizeof(*rsp));
        rc = MsgSend(link->coid, req, sizeof(*req), rsp, sizeof(*rsp));
        if (rc == -1) {
            int saved = errno;
            if (saved == ESRCH || saved == EBADF || saved == ENOTCONN) {
                /* uds_core may have been restarted; resolve the name again. */
                drop_connection(link);
                continue;
            }
            doip_log("MsgSend to uds_core failed: %s", strerror(saved));
            return -1;
        }
        if (rsp->magic != UDS_IPC_MAGIC) {
            doip_log("uds_core reply has bad magic 0x%08X", rsp->magic);
            return -1;
        }
        return 0;
    }
    return -1;
}

uds_link_t *uds_link_create(void)
{
    uds_link_t *link = calloc(1, sizeof(*link));
    if (link == NULL) {
        return NULL;
    }
    link->coid = -1;
    (void)ensure_connected(link);
    return link;
}

void uds_link_destroy(uds_link_t *link)
{
    if (link == NULL) {
        return;
    }
    drop_connection(link);
    free(link);
}

int uds_link_request(uds_link_t *link, const uint8_t *req, size_t req_len,
                     uint8_t *resp, size_t resp_cap, size_t *out_len)
{
    int rc;
    *out_len = 0u;
    if (req_len > UDS_IPC_MAX_DATA) {
        return UDS_LINK_ERROR;
    }
    memset(&g_req, 0, sizeof(g_req));
    g_req.cmd = UDS_CMD_REQUEST;
    g_req.len = (uint32_t)req_len;
    if (req_len > 0u) {
        memcpy(g_req.data, req, req_len);
    }
    rc = uds_rpc(link, &g_req, &g_rsp);
    if (rc != 0) {
        return UDS_LINK_ERROR;
    }
    if (g_rsp.len > UDS_IPC_MAX_DATA) {
        return UDS_LINK_ERROR;
    }
    switch (g_rsp.status) {
    case UDS_IPC_FINAL:
        if (g_rsp.len > resp_cap) {
            return UDS_LINK_ERROR;
        }
        if (g_rsp.len > 0u) {
            memcpy(resp, g_rsp.data, g_rsp.len);
        }
        *out_len = g_rsp.len;
        return UDS_LINK_FINAL;
    case UDS_IPC_PENDING:
        if (g_rsp.len > resp_cap) {
            return UDS_LINK_ERROR;
        }
        if (g_rsp.len > 0u) {
            memcpy(resp, g_rsp.data, g_rsp.len);
        }
        *out_len = g_rsp.len;
        return UDS_LINK_PENDING;
    case UDS_IPC_NONE:
        *out_len = 0u;
        return UDS_LINK_NONE;
    default:
        doip_log("uds_core request failed, status=%u", g_rsp.status);
        return UDS_LINK_ERROR;
    }
}

int uds_link_poll(uds_link_t *link, uint8_t *resp, size_t resp_cap,
                  size_t *out_len)
{
    int rc;
    *out_len = 0u;
    memset(&g_req, 0, sizeof(g_req));
    g_req.cmd = UDS_CMD_POLL;
    rc = uds_rpc(link, &g_req, &g_rsp);
    if (rc != 0) {
        return -1;
    }
    if (g_rsp.status == UDS_IPC_STILL_PENDING || g_rsp.status == UDS_IPC_NO_PENDING) {
        return 0;
    }
    if (g_rsp.status == UDS_IPC_FINAL || g_rsp.status == UDS_IPC_NONE) {
        if (g_rsp.len > resp_cap || g_rsp.len > UDS_IPC_MAX_DATA) {
            return -1;
        }
        if (g_rsp.len > 0u) {
            memcpy(resp, g_rsp.data, g_rsp.len);
        }
        *out_len = g_rsp.len;
        return 1;
    }
    return -1;
}

int uds_link_inject_dtc(uds_link_t *link, uint32_t code, uint8_t status)
{
    int rc;
    memset(&g_req, 0, sizeof(g_req));
    g_req.cmd = UDS_CMD_INJECT_DTC;
    g_req.arg = code & 0xFFFFFFu;
    g_req.len = status;
    rc = uds_rpc(link, &g_req, &g_rsp);
    if (rc != 0) {
        return -1;
    }
    return g_rsp.status == UDS_IPC_OK ? 0 : -1;
}

int uds_link_clear_dtcs(uds_link_t *link)
{
    int rc;
    memset(&g_req, 0, sizeof(g_req));
    g_req.cmd = UDS_CMD_CLEAR_DTC;
    rc = uds_rpc(link, &g_req, &g_rsp);
    if (rc != 0) {
        return -1;
    }
    return g_rsp.status == UDS_IPC_OK ? 0 : -1;
}

int uds_link_status(uds_link_t *link, char *buf, size_t cap)
{
    int rc;
    size_t n;
    if (buf == NULL || cap == 0u) {
        return -1;
    }
    memset(&g_req, 0, sizeof(g_req));
    g_req.cmd = UDS_CMD_STATUS;
    rc = uds_rpc(link, &g_req, &g_rsp);
    if (rc != 0 || g_rsp.status != UDS_IPC_OK) {
        return -1;
    }
    n = g_rsp.len;
    if (n >= cap) {
        n = cap - 1u;
    }
    if (n > UDS_IPC_MAX_DATA) {
        n = UDS_IPC_MAX_DATA;
    }
    memcpy(buf, g_rsp.data, n);
    buf[n] = '\0';
    return (int)n;
}
