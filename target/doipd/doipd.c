/*
 * doipd.c - ISO 13400-2 DoIP gateway/entity for QNX 8.0.
 *
 * Single-threaded poll() event loop:
 *   UDP :13400  vehicle identification, entity status, power mode
 *   TCP :13400  routing activation, alive check, diagnostic messages
 *
 * A diagnostic message (0x8001) is forwarded to uds_core over QNX native
 * message passing (see uds_link_qnx.c). If the UDS routine goes pending
 * (NRC 0x78), doipd immediately returns the 0x7F SID 0x78 response and polls
 * uds_core for the final response, which is sent as a second 0x8001 message.
 *
 * The same source builds on Linux with -DDOIP_HOST_SIM, where uds_link_host.c
 * links the UDS engine in-process. That build is only a test harness; the
 * QNX build uses the real two-process IPC path.
 */
#define _POSIX_C_SOURCE 200809L
#include "doip.h"
#include "platform.h"
#include "uds.h"
#include "uds_ipc.h"
#include "uds_link.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#define RX_CAP (DOIP_HEADER_LEN + DOIP_MAX_PAYLOAD)
#define DEFAULT_VIN "1NX8D0ECU00000001"
#define ALIVE_CHECK_TIMEOUT_MS 2000u
#define PENDING_SAFETY_TIMEOUT_MS 10000u
/* ISO 13400-2 keeps one reserve TCP_DATA socket so a fifth connection can be
 * told (code 0x01) that all concurrent sockets are in use. */
#define DOIP_MAX_SLOTS (DOIP_MAX_CONNS + 1u)

typedef struct {
    int fd;
    int routing_active;
    uint8_t version;
    uint16_t tester_sa;
    uint8_t rx[RX_CAP];
    size_t rx_len;
    uint64_t connected_ms;
    uint64_t last_rx_ms;
    /* Diagnostic operation waiting for a delayed UDS final response. */
    int pending;
    uint16_t diag_tester;
    uint64_t pending_since_ms;
    /* Alive check state (enabled with --alive-interval-ms). */
    int alive_outstanding;
    uint64_t alive_sent_ms;
    uint64_t last_alive_check_ms;
} conn_t;

typedef struct {
    int tcp_fd;
    int udp_fd;
    uint16_t port;
    uint16_t entity_addr;
    char vin[UDS_VIN_LEN + 1];
    uint8_t eid[6];
    uint8_t gid[6];
    uint64_t alive_interval_ms;
    uint64_t alive_timeout_ms;
    uds_link_t *uds;
    conn_t conns[DOIP_MAX_SLOTS];
    uint64_t uds_request_count;
    uint64_t uds_pending_count;
    uint64_t diag_rx_count;
    uint64_t diag_tx_count;
} server_t;

static server_t g_srv;

/* ------------------------------------------------------------------------- */
/* Socket helpers                                                            */
/* ------------------------------------------------------------------------- */

static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return -1;
    }
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int send_all(int fd, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, (const char *)buf + sent, len - sent, 0);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            if (poll(&pfd, 1, 200) <= 0) {
                return -1;
            }
            continue;
        }
        return -1;
    }
    return 0;
}

static int send_doip(int fd, uint8_t version, uint16_t payload_type,
                     const uint8_t *payload, size_t payload_len)
{
    uint8_t frame[DOIP_HEADER_LEN + DOIP_MAX_PAYLOAD];
    if (payload_len > DOIP_MAX_PAYLOAD) {
        return -1;
    }
    doip_write_header(frame, version, payload_type, (uint32_t)payload_len);
    if (payload_len > 0u) {
        memcpy(frame + DOIP_HEADER_LEN, payload, payload_len);
    }
    return send_all(fd, frame, DOIP_HEADER_LEN + payload_len);
}

static int send_generic_nack(int fd, uint8_t version, uint8_t code)
{
    uint8_t payload[1] = {code};
    return send_doip(fd, version, DOIP_PT_GENERIC_NACK, payload, 1u);
}

static int send_routing_response(int fd, uint8_t version, uint16_t tester_sa,
                                 uint16_t entity_sa, uint8_t code)
{
    uint8_t payload[9];
    doip_put_be16(payload + 0, tester_sa);
    doip_put_be16(payload + 2, entity_sa);
    payload[4] = code;
    memset(payload + 5, 0, 4u);
    return send_doip(fd, version, DOIP_PT_ROUTING_ACT_RSP, payload, sizeof(payload));
}

static int send_diag_nack(int fd, uint8_t version, uint16_t entity_sa,
                          uint16_t tester_sa, uint8_t nack)
{
    uint8_t payload[5];
    doip_put_be16(payload + 0, entity_sa);
    doip_put_be16(payload + 2, tester_sa);
    payload[4] = nack;
    return send_doip(fd, version, DOIP_PT_DIAG_NACK, payload, sizeof(payload));
}

static int send_diag_ack(int fd, uint8_t version, uint16_t entity_sa,
                         uint16_t tester_sa)
{
    uint8_t payload[5];
    doip_put_be16(payload + 0, entity_sa);
    doip_put_be16(payload + 2, tester_sa);
    payload[4] = 0x00u;
    return send_doip(fd, version, DOIP_PT_DIAG_ACK, payload, sizeof(payload));
}

static int send_diag_message(int fd, uint8_t version, uint16_t entity_sa,
                             uint16_t tester_sa, const uint8_t *uds,
                             size_t uds_len)
{
    uint8_t *payload;
    int rc;
    if (uds_len + 4u > DOIP_MAX_PAYLOAD) {
        return -1;
    }
    payload = malloc(uds_len + 4u);
    if (payload == NULL) {
        return -1;
    }
    doip_put_be16(payload + 0, entity_sa);
    doip_put_be16(payload + 2, tester_sa);
    if (uds_len > 0u) {
        memcpy(payload + 4, uds, uds_len);
    }
    rc = send_doip(fd, version, DOIP_PT_DIAG_MESSAGE, payload, uds_len + 4u);
    free(payload);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Connection table                                                          */
/* ------------------------------------------------------------------------- */

static void conn_close(conn_t *c, const char *why)
{
    if (c->fd < 0) {
        return;
    }
    doip_log("tcp close fd=%d tester=0x%04X (%s)", c->fd, c->tester_sa, why);
    close(c->fd);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

static int count_open_conns(void)
{
    size_t i;
    int n = 0;
    for (i = 0; i < DOIP_MAX_SLOTS; i++) {
        if (g_srv.conns[i].fd >= 0) {
            n++;
        }
    }
    return n;
}

static int count_active_routes(void)
{
    size_t i;
    int n = 0;
    for (i = 0; i < DOIP_MAX_SLOTS; i++) {
        if (g_srv.conns[i].fd >= 0 && g_srv.conns[i].routing_active) {
            n++;
        }
    }
    return n;
}

static conn_t *find_route_by_sa(uint16_t sa)
{
    size_t i;
    for (i = 0; i < DOIP_MAX_SLOTS; i++) {
        if (g_srv.conns[i].fd >= 0 && g_srv.conns[i].routing_active &&
            g_srv.conns[i].tester_sa == sa) {
            return &g_srv.conns[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* Payload builders                                                          */
/* ------------------------------------------------------------------------- */

static size_t build_vehicle_announcement(uint8_t *out, size_t cap)
{
    if (cap < 33u) {
        return 0u;
    }
    memset(out, 0, 33u);
    memcpy(out, g_srv.vin, UDS_VIN_LEN);
    doip_put_be16(out + 17, g_srv.entity_addr);
    memcpy(out + 19, g_srv.eid, 6u);
    memcpy(out + 25, g_srv.gid, 6u);
    out[31] = 0x00u; /* further action required: none */
    out[32] = 0x00u; /* VIN/GID synchronized */
    return 33u;
}

static size_t build_entity_status(uint8_t *out, size_t cap)
{
    int open = count_open_conns();
    if (open > 255) {
        open = 255;
    }
    if (cap < 7u) {
        return 0u;
    }
    out[0] = DOIP_NODETYPE_NODE;
    out[1] = (uint8_t)DOIP_MAX_CONNS;
    out[2] = (uint8_t)open;
    doip_put_be32(out + 3, DOIP_MAX_PAYLOAD);
    return 7u;
}

/* ------------------------------------------------------------------------- */
/* DoIP TCP payload handlers                                                 */
/* ------------------------------------------------------------------------- */

static void handle_vehicle_id_req(int fd, uint8_t version, const uint8_t *payload,
                                  size_t len, uint16_t pt)
{
    int match = 1;
    uint8_t out[40];
    size_t n;
    if (pt == DOIP_PT_VEHICLE_ID_REQ) {
        match = (len == 0u);
    } else if (pt == DOIP_PT_VEHICLE_ID_REQ_EID) {
        match = (len == 6u && memcmp(payload, g_srv.eid, 6u) == 0);
    } else if (pt == DOIP_PT_VEHICLE_ID_REQ_VIN) {
        match = (len == 17u && memcmp(payload, g_srv.vin, 17u) == 0);
    }
    if (!match) {
        return;
    }
    n = build_vehicle_announcement(out, sizeof(out));
    if (n > 0u) {
        (void)send_doip(fd, version, DOIP_PT_VEHICLE_ANNOUNCE, out, n);
    }
}

static int handle_routing_activation(conn_t *c, uint8_t version,
                                     const uint8_t *payload, size_t len)
{
    uint16_t sa;
    uint8_t activation_type;
    conn_t *existing;
    uint16_t tester_sa;

    if (len != 7u && len != 11u) {
        (void)send_generic_nack(c->fd, version, DOIP_NACK_INVALID_LENGTH);
        return 1; /* close */
    }
    tester_sa = doip_get_be16(payload);
    sa = tester_sa;
    activation_type = payload[2];

    if (sa < DOIP_TESTER_ADDR_MIN || sa > DOIP_TESTER_ADDR_MAX) {
        doip_log("routing activation denied: unknown tester SA 0x%04X", sa);
        (void)send_routing_response(c->fd, version, tester_sa, g_srv.entity_addr,
                                    DOIP_RA_UNKNOWN_SOURCE);
        return 1;
    }
    if (activation_type != 0x00u) {
        doip_log("routing activation denied: unsupported type 0x%02X (SA 0x%04X)",
                 activation_type, sa);
        (void)send_routing_response(c->fd, version, tester_sa, g_srv.entity_addr,
                                    DOIP_RA_UNSUPPORTED_TYPE);
        return 1;
    }
    if (c->routing_active) {
        if (c->tester_sa == sa) {
            /* Idempotent re-activation on the same socket. */
            (void)send_routing_response(c->fd, version, tester_sa, g_srv.entity_addr,
                                        DOIP_RA_SUCCESS);
            return 0;
        }
        doip_log("routing activation denied: SA 0x%04X does not match active SA 0x%04X",
                 sa, c->tester_sa);
        (void)send_routing_response(c->fd, version, tester_sa, g_srv.entity_addr,
                                    DOIP_RA_SOURCE_MISMATCH);
        return 1;
    }
    existing = find_route_by_sa(sa);
    if (existing != NULL && existing != c) {
        doip_log("routing activation denied: SA 0x%04X active on another socket", sa);
        (void)send_routing_response(c->fd, version, tester_sa, g_srv.entity_addr,
                                    DOIP_RA_SOURCE_ALREADY_ACTIVE);
        return 1;
    }
    if (count_active_routes() >= (int)DOIP_MAX_CONNS) {
        doip_log("routing activation denied: all TCP_DATA sockets active");
        (void)send_routing_response(c->fd, version, tester_sa, g_srv.entity_addr,
                                    DOIP_RA_ALL_SOCKETS_ACTIVE);
        return 1;
    }
    c->routing_active = 1;
    c->tester_sa = sa;
    c->last_alive_check_ms = doip_now_ms();
    doip_log("routing activated: tester SA=0x%04X -> entity 0x%04X on fd=%d",
             sa, g_srv.entity_addr, c->fd);
    (void)send_routing_response(c->fd, version, tester_sa, g_srv.entity_addr,
                                DOIP_RA_SUCCESS);
    return 0;
}

static int forward_and_respond(conn_t *c, uint8_t version, uint16_t tester_sa,
                               uint16_t target_sa, const uint8_t *uds,
                               size_t uds_len)
{
    uint8_t resp[UDS_IPC_MAX_DATA];
    size_t resp_len = 0;
    int link_rc;

    /* While a delayed routine is pending on this socket, new requests get a
     * UDS busyRepeatRequest (0x21) after the DoIP positive acknowledgement. */
    if (c->pending) {
        uint8_t busy[3] = {0x7Fu, uds[0], UDS_NRC_BUSY_REPEAT_REQUEST};
        (void)send_diag_ack(c->fd, version, g_srv.entity_addr, tester_sa);
        if (send_diag_message(c->fd, version, g_srv.entity_addr, tester_sa,
                              busy, sizeof(busy)) != 0) {
            return 1;
        }
        g_srv.diag_tx_count++;
        return 0;
    }

    link_rc = uds_link_request(g_srv.uds, uds, uds_len, resp, sizeof(resp), &resp_len);
    if (link_rc == UDS_LINK_ERROR) {
        doip_log("uds backend unavailable, NACK target unreachable (SA=0x%04X)", tester_sa);
        (void)send_diag_nack(c->fd, version, g_srv.entity_addr, tester_sa,
                             DOIP_DIAG_NACK_TARGET_UNREACHABLE);
        return 0;
    }
    g_srv.uds_request_count++;
    (void)send_diag_ack(c->fd, version, g_srv.entity_addr, tester_sa);
    if (link_rc == UDS_LINK_NONE || resp_len == 0u) {
        doip_log("diag rx SA=0x%04X TA=0x%04X len=%zu -> positive response suppressed",
                 tester_sa, target_sa, uds_len);
        return 0;
    }
    if (send_diag_message(c->fd, version, g_srv.entity_addr, tester_sa,
                          resp, resp_len) != 0) {
        return 1;
    }
    g_srv.diag_tx_count++;
    if (link_rc == UDS_LINK_PENDING) {
        c->pending = 1;
        c->diag_tester = tester_sa;
        c->pending_since_ms = doip_now_ms();
        g_srv.uds_pending_count++;
        doip_log("diag rx SA=0x%04X UDS=%02X -> 7F %02X 78 (pending, polling uds backend)",
                 tester_sa, uds[0], uds[0]);
    } else {
        uint8_t first = resp[0];
        doip_log("diag rx SA=0x%04X TA=0x%04X UDS=%02X -> %02X len=%zu (final)",
                 tester_sa, target_sa, uds[0], first, resp_len);
    }
    return 0;
}

static int handle_diag_message(conn_t *c, uint8_t version, const uint8_t *payload,
                               size_t len)
{
    uint16_t tester_sa;
    uint16_t target_sa;
    const uint8_t *uds;
    size_t uds_len;

    g_srv.diag_rx_count++;
    if (len < 4u) {
        (void)send_generic_nack(c->fd, version, DOIP_NACK_INVALID_LENGTH);
        return 0;
    }
    tester_sa = doip_get_be16(payload);
    target_sa = doip_get_be16(payload + 2);
    uds = payload + 4;
    uds_len = len - 4u;

    if (!c->routing_active) {
        doip_log("diag rejected: routing not active on fd=%d", c->fd);
        (void)send_diag_nack(c->fd, version, g_srv.entity_addr, tester_sa,
                             DOIP_DIAG_NACK_INVALID_SOURCE);
        return 1; /* ISO 13400-2: close socket on invalid source address */
    }
    if (tester_sa != c->tester_sa) {
        doip_log("diag rejected: SA 0x%04X does not match activated SA 0x%04X",
                 tester_sa, c->tester_sa);
        (void)send_diag_nack(c->fd, version, g_srv.entity_addr, c->tester_sa,
                             DOIP_DIAG_NACK_INVALID_SOURCE);
        return 1;
    }
    if (target_sa != g_srv.entity_addr) {
        doip_log("diag rejected: unknown target 0x%04X", target_sa);
        (void)send_diag_nack(c->fd, version, g_srv.entity_addr, c->tester_sa,
                             DOIP_DIAG_NACK_UNKNOWN_TARGET);
        return 0;
    }
    if (uds_len == 0u) {
        (void)send_generic_nack(c->fd, version, DOIP_NACK_INVALID_LENGTH);
        return 0;
    }
    if (len > 4u + UDS_IPC_MAX_DATA) {
        doip_log("diag rejected: UDS payload %zu exceeds %u", uds_len,
                 (unsigned)UDS_IPC_MAX_DATA);
        (void)send_diag_nack(c->fd, version, g_srv.entity_addr, c->tester_sa,
                             DOIP_DIAG_NACK_TOO_LARGE);
        return 0;
    }
    return forward_and_respond(c, version, tester_sa, target_sa, uds, uds_len);
}

static int handle_entity_status_req(int fd, uint8_t version, const uint8_t *payload,
                                    size_t len)
{
    uint8_t out[8];
    size_t n;
    if (len != 0u) {
        (void)send_generic_nack(fd, version, DOIP_NACK_INVALID_LENGTH);
        return 0;
    }
    (void)payload;
    n = build_entity_status(out, sizeof(out));
    if (n > 0u) {
        (void)send_doip(fd, version, DOIP_PT_ENTITY_STATUS_RSP, out, n);
    }
    return 0;
}

static int handle_power_mode_req(int fd, uint8_t version, const uint8_t *payload,
                                 size_t len)
{
    uint8_t out[1] = {DOIP_POWER_MODE_READY};
    (void)payload;
    if (len != 0u) {
        (void)send_generic_nack(fd, version, DOIP_NACK_INVALID_LENGTH);
        return 0;
    }
    (void)send_doip(fd, version, DOIP_PT_POWER_MODE_RSP, out, 1u);
    return 0;
}

/* Dispatch one validated DoIP frame received on TCP. Returns 1 to close. */
static int dispatch_tcp_frame(conn_t *c, uint8_t version, uint16_t pt,
                              const uint8_t *payload, size_t len)
{
    c->version = version;
    switch (pt) {
    case DOIP_PT_VEHICLE_ID_REQ:
    case DOIP_PT_VEHICLE_ID_REQ_EID:
    case DOIP_PT_VEHICLE_ID_REQ_VIN:
        handle_vehicle_id_req(c->fd, version, payload, len, pt);
        return 0;
    case DOIP_PT_ROUTING_ACT_REQ:
        return handle_routing_activation(c, version, payload, len);
    case DOIP_PT_ALIVE_CHECK_RSP:
        if (len != 2u) {
            (void)send_generic_nack(c->fd, version, DOIP_NACK_INVALID_LENGTH);
            return 0;
        }
        if (c->routing_active && doip_get_be16(payload) == c->tester_sa) {
            if (c->alive_outstanding) {
                doip_log("alive check response from SA=0x%04X after %llu ms",
                         c->tester_sa,
                         (unsigned long long)(doip_now_ms() - c->alive_sent_ms));
            }
            c->alive_outstanding = 0;
        }
        return 0;
    case DOIP_PT_ALIVE_CHECK_REQ:
        /* The entity is the one that sends 0x0007; if a tester sends one,
         * answer with our address as a polite 0x0008. */
        {
            uint8_t out[2];
            doip_put_be16(out, g_srv.entity_addr);
            (void)send_doip(c->fd, version, DOIP_PT_ALIVE_CHECK_RSP, out, 2u);
        }
        return 0;
    case DOIP_PT_ENTITY_STATUS_REQ:
        return handle_entity_status_req(c->fd, version, payload, len);
    case DOIP_PT_POWER_MODE_REQ:
        return handle_power_mode_req(c->fd, version, payload, len);
    case DOIP_PT_DIAG_MESSAGE:
        return handle_diag_message(c, version, payload, len);
    default:
        doip_log("tcp unknown payload type 0x%04X from tester=0x%04X", pt, c->tester_sa);
        (void)send_generic_nack(c->fd, version, DOIP_NACK_UNKNOWN_PAYLOAD);
        return 0;
    }
}

/* ------------------------------------------------------------------------- */
/* TCP / UDP receive paths                                                   */
/* ------------------------------------------------------------------------- */

static void tcp_read_conn(conn_t *c)
{
    for (;;) {
        ssize_t n;
        if (c->rx_len >= sizeof(c->rx)) {
            /* Should not happen: oversized frames are rejected at header parse. */
            conn_close(c, "rx buffer overflow");
            return;
        }
        n = recv(c->fd, c->rx + c->rx_len, sizeof(c->rx) - c->rx_len, 0);
        if (n > 0) {
            c->rx_len += (size_t)n;
            c->last_rx_ms = doip_now_ms();
        } else if (n == 0) {
            conn_close(c, "peer closed");
            return;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        } else {
            conn_close(c, strerror(errno));
            return;
        }
    }

    while (c->rx_len >= DOIP_HEADER_LEN) {
        uint8_t version = c->rx[0];
        uint8_t inverse = c->rx[1];
        uint16_t pt = doip_get_be16(c->rx + 2);
        uint32_t plen = doip_get_be32(c->rx + 4);
        uint8_t nack_version;
        size_t frame_len;

        if (((version ^ inverse) & 0xFFu) != 0xFFu ||
            (version != DOIP_VERSION_2010 && version != DOIP_VERSION_2019)) {
            doip_log("tcp invalid DoIP header version=0x%02X inverse=0x%02X",
                     version, inverse);
            (void)send_generic_nack(c->fd, DOIP_VERSION_2010, DOIP_NACK_INVALID_PATTERN);
            conn_close(c, "invalid pattern format");
            return;
        }
        nack_version = version;
        if (plen > DOIP_MAX_PAYLOAD) {
            doip_log("tcp payload too large: %u > %u", (unsigned)plen,
                     (unsigned)DOIP_MAX_PAYLOAD);
            (void)send_generic_nack(c->fd, nack_version, DOIP_NACK_TOO_LARGE);
            conn_close(c, "payload too large");
            return;
        }
        frame_len = DOIP_HEADER_LEN + (size_t)plen;
        if (c->rx_len < frame_len) {
            break; /* wait for the rest of the payload */
        }
        if (dispatch_tcp_frame(c, version, pt, c->rx + DOIP_HEADER_LEN, (size_t)plen)) {
            conn_close(c, "protocol requested close");
            return;
        }
        if (c->rx_len > frame_len) {
            memmove(c->rx, c->rx + frame_len, c->rx_len - frame_len);
            c->rx_len -= frame_len;
        } else {
            c->rx_len = 0u;
        }
    }
}

static void accept_clients(void)
{
    for (;;) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int fd = accept(g_srv.tcp_fd, (struct sockaddr *)&peer, &peer_len);
        size_t i;
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            doip_log("accept failed: %s", strerror(errno));
            return;
        }
        if (set_nonblocking(fd) != 0) {
            close(fd);
            continue;
        }
        {
            /* Diagnostic ACK and the UDS response are two short writes. Disable
             * Nagle so the second write does not wait for a delayed ACK. */
            int nodelay = 1;
            (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        }
        for (i = 0; i < DOIP_MAX_SLOTS; i++) {
            if (g_srv.conns[i].fd < 0) {
                conn_t *c = &g_srv.conns[i];
                memset(c, 0, sizeof(*c));
                c->fd = fd;
                c->connected_ms = doip_now_ms();
                c->last_rx_ms = c->connected_ms;
                doip_log("tcp connected from %s:%u fd=%d slot=%zu",
                         inet_ntoa(peer.sin_addr), (unsigned)ntohs(peer.sin_port),
                         fd, i);
                break;
            }
        }
        if (i == DOIP_MAX_SLOTS) {
            doip_log("tcp connection refused: all %u slots in use", (unsigned)DOIP_MAX_SLOTS);
            close(fd);
        }
    }
}

static void udp_receive(void)
{
    uint8_t buf[DOIP_MAX_PAYLOAD + 16];
    for (;;) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        ssize_t n = recvfrom(g_srv.udp_fd, (char *)buf, sizeof(buf), 0,
                             (struct sockaddr *)&peer, &peer_len);
        uint8_t version;
        uint8_t inverse;
        uint16_t pt;
        uint32_t plen;
        const uint8_t *payload;
        uint8_t out[64];
        size_t out_len = 0u;
        uint16_t rsp_pt = 0u;
        uint8_t nack = 0u;
        int send_nack = 0;

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            doip_log("udp recv failed: %s", strerror(errno));
            return;
        }
        if (n < (ssize_t)DOIP_HEADER_LEN) {
            continue;
        }
        version = buf[0];
        inverse = buf[1];
        pt = doip_get_be16(buf + 2);
        plen = doip_get_be32(buf + 4);
        payload = buf + DOIP_HEADER_LEN;
        if (((version ^ inverse) & 0xFFu) != 0xFFu ||
            (version != DOIP_VERSION_2010 && version != DOIP_VERSION_2019)) {
            (void)sendto(g_srv.udp_fd, "\x02\xFD\x00\x00\x00\x00\x00\x01\x00", 9, 0,
                         (struct sockaddr *)&peer, peer_len);
            continue;
        }
        if (plen > DOIP_MAX_PAYLOAD || (size_t)n < DOIP_HEADER_LEN + plen) {
            send_nack = 1;
            nack = (plen > DOIP_MAX_PAYLOAD) ? DOIP_NACK_TOO_LARGE : DOIP_NACK_INVALID_LENGTH;
        } else {
            switch (pt) {
            case DOIP_PT_VEHICLE_ID_REQ:
                if (plen == 0u) {
                    out_len = build_vehicle_announcement(out, sizeof(out));
                    rsp_pt = DOIP_PT_VEHICLE_ANNOUNCE;
                } else {
                    send_nack = 1;
                    nack = DOIP_NACK_INVALID_LENGTH;
                }
                break;
            case DOIP_PT_VEHICLE_ID_REQ_EID:
                if (plen == 6u && memcmp(payload, g_srv.eid, 6u) == 0) {
                    out_len = build_vehicle_announcement(out, sizeof(out));
                    rsp_pt = DOIP_PT_VEHICLE_ANNOUNCE;
                } else if (plen != 6u) {
                    send_nack = 1;
                    nack = DOIP_NACK_INVALID_LENGTH;
                }
                break;
            case DOIP_PT_VEHICLE_ID_REQ_VIN:
                if (plen == 17u && memcmp(payload, g_srv.vin, 17u) == 0) {
                    out_len = build_vehicle_announcement(out, sizeof(out));
                    rsp_pt = DOIP_PT_VEHICLE_ANNOUNCE;
                } else if (plen != 17u) {
                    send_nack = 1;
                    nack = DOIP_NACK_INVALID_LENGTH;
                }
                break;
            case DOIP_PT_ENTITY_STATUS_REQ:
                if (plen == 0u) {
                    out_len = build_entity_status(out, sizeof(out));
                    rsp_pt = DOIP_PT_ENTITY_STATUS_RSP;
                } else {
                    send_nack = 1;
                    nack = DOIP_NACK_INVALID_LENGTH;
                }
                break;
            case DOIP_PT_POWER_MODE_REQ:
                if (plen == 0u) {
                    out[0] = DOIP_POWER_MODE_READY;
                    out_len = 1u;
                    rsp_pt = DOIP_PT_POWER_MODE_RSP;
                } else {
                    send_nack = 1;
                    nack = DOIP_NACK_INVALID_LENGTH;
                }
                break;
            default:
                /* TCP-only payload types are not served on UDP. */
                send_nack = 1;
                nack = DOIP_NACK_UNKNOWN_PAYLOAD;
                break;
            }
        }
        if (send_nack) {
            uint8_t frame[9];
            doip_write_header(frame, version, DOIP_PT_GENERIC_NACK, 1u);
            frame[8] = nack;
            (void)sendto(g_srv.udp_fd, frame, sizeof(frame), 0,
                         (struct sockaddr *)&peer, peer_len);
        } else if (out_len > 0u) {
            uint8_t frame[DOIP_HEADER_LEN + sizeof(out)];
            doip_write_header(frame, version, rsp_pt, (uint32_t)out_len);
            memcpy(frame + DOIP_HEADER_LEN, out, out_len);
            (void)sendto(g_srv.udp_fd, frame, DOIP_HEADER_LEN + out_len, 0,
                         (struct sockaddr *)&peer, peer_len);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Timers: pending UDS responses and alive checks                            */
/* ------------------------------------------------------------------------- */

static void poll_pending_responses(uint64_t now_ms)
{
    size_t i;
    for (i = 0; i < DOIP_MAX_SLOTS; i++) {
        conn_t *c = &g_srv.conns[i];
        uint8_t resp[UDS_IPC_MAX_DATA];
        size_t resp_len = 0;
        int rc;
        if (c->fd < 0 || !c->pending) {
            continue;
        }
        if (now_ms >= c->pending_since_ms &&
            now_ms - c->pending_since_ms > PENDING_SAFETY_TIMEOUT_MS) {
            doip_log("pending UDS operation on fd=%d timed out after %llu ms", c->fd,
                     (unsigned long long)(now_ms - c->pending_since_ms));
            c->pending = 0;
            conn_close(c, "pending UDS timeout");
            continue;
        }
        rc = uds_link_poll(g_srv.uds, resp, sizeof(resp), &resp_len);
        if (rc == 1) {
            uint64_t elapsed = now_ms - c->pending_since_ms;
            c->pending = 0;
            if (resp_len > 0u) {
                uint8_t ver = c->version ? c->version : DOIP_VERSION_2010;
                if (send_diag_message(c->fd, ver, g_srv.entity_addr,
                                      c->diag_tester, resp, resp_len) != 0) {
                    conn_close(c, "send final response failed");
                    continue;
                }
                g_srv.diag_tx_count++;
                doip_log("diag delayed final response SA=0x%04X len=%zu after %llu ms (RCRRP was sent)",
                         c->diag_tester, resp_len, (unsigned long long)elapsed);
            } else {
                doip_log("diag delayed positive response suppressed after %llu ms",
                         (unsigned long long)elapsed);
            }
        } else if (rc < 0) {
            doip_log("uds backend lost while polling pending response on fd=%d", c->fd);
            c->pending = 0;
            conn_close(c, "uds backend error");
        }
    }
}

static void run_alive_checks(uint64_t now_ms)
{
    size_t i;
    if (g_srv.alive_interval_ms == 0u) {
        return;
    }
    for (i = 0; i < DOIP_MAX_SLOTS; i++) {
        conn_t *c = &g_srv.conns[i];
        if (c->fd < 0 || !c->routing_active) {
            continue;
        }
        if (c->alive_outstanding) {
            if (now_ms - c->alive_sent_ms >= g_srv.alive_timeout_ms) {
                doip_log("alive check timed out for tester SA=0x%04X on fd=%d",
                         c->tester_sa, c->fd);
                conn_close(c, "alive check timeout");
            }
            continue;
        }
        if (now_ms - c->last_alive_check_ms >= g_srv.alive_interval_ms) {
            c->last_alive_check_ms = now_ms;
            c->alive_sent_ms = now_ms;
            c->alive_outstanding = 1;
            if (send_doip(c->fd, DOIP_VERSION_2010, DOIP_PT_ALIVE_CHECK_REQ, NULL, 0u) != 0) {
                conn_close(c, "alive check send failed");
            } else {
                doip_log("alive check request sent to tester SA=0x%04X on fd=%d",
                         c->tester_sa, c->fd);
            }
        }
    }
}

static int any_pending(void)
{
    size_t i;
    for (i = 0; i < DOIP_MAX_SLOTS; i++) {
        if (g_srv.conns[i].fd >= 0 && g_srv.conns[i].pending) {
            return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Startup                                                                   */
/* ------------------------------------------------------------------------- */

static int open_sockets(uint16_t port)
{
    struct sockaddr_in addr;
    int one = 1;
    int flags;

    g_srv.tcp_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_srv.tcp_fd < 0) {
        doip_log("socket(TCP) failed: %s", strerror(errno));
        return -1;
    }
    (void)setsockopt(g_srv.tcp_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(g_srv.tcp_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        doip_log("bind(TCP %u) failed: %s", (unsigned)port, strerror(errno));
        close(g_srv.tcp_fd);
        g_srv.tcp_fd = -1;
        return -1;
    }
    if (listen(g_srv.tcp_fd, 8) != 0) {
        doip_log("listen failed: %s", strerror(errno));
        close(g_srv.tcp_fd);
        g_srv.tcp_fd = -1;
        return -1;
    }
    flags = fcntl(g_srv.tcp_fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(g_srv.tcp_fd, F_SETFL, flags | O_NONBLOCK);
    }

    g_srv.udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_srv.udp_fd < 0) {
        doip_log("socket(UDP) failed: %s", strerror(errno));
        return -1;
    }
    (void)setsockopt(g_srv.udp_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(g_srv.udp_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        doip_log("bind(UDP %u) failed: %s", (unsigned)port, strerror(errno));
        return -1;
    }
    flags = fcntl(g_srv.udp_fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(g_srv.udp_fd, F_SETFL, flags | O_NONBLOCK);
    }
    return 0;
}

static int valid_vin(const char *vin)
{
    size_t i;
    size_t n = strlen(vin);
    if (n != UDS_VIN_LEN) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        char c = vin[i];
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z' && c != 'I' && c != 'O' && c != 'Q')) {
            continue;
        }
        return 0;
    }
    return 1;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [--port N] [--entity-addr HEX] [--vin VIN]\n"
            "          [--alive-interval-ms N] [--alive-timeout-ms N]\n",
            argv0);
}

static void set_realtime_priority(void)
{
#ifdef __QNX__
    struct sched_param sp;
    int rc;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = 25;
    rc = sched_setscheduler(0, SCHED_FIFO, &sp);
    if (rc == 0) {
        doip_log("scheduler: SCHED_FIFO priority 25");
    } else {
        doip_log("scheduler: staying at default policy (sched_setscheduler: %s)",
                 strerror(errno));
    }
#endif
}

int main(int argc, char **argv)
{
    size_t i;
    uint64_t last_tick;
    int argi;
    const char *host_sim = "no";

    memset(&g_srv, 0, sizeof(g_srv));
    g_srv.tcp_fd = -1;
    g_srv.udp_fd = -1;
    g_srv.port = DOIP_PORT;
    g_srv.entity_addr = DOIP_ENTITY_ADDR;
    strcpy(g_srv.vin, DEFAULT_VIN);
    g_srv.eid[0] = 0x02; g_srv.eid[1] = 0x00; g_srv.eid[2] = 0x00;
    g_srv.eid[3] = 0x00; g_srv.eid[4] = 0x00; g_srv.eid[5] = 0x01;
    g_srv.gid[0] = 0x02; g_srv.gid[1] = 0x00; g_srv.gid[2] = 0x00;
    g_srv.gid[3] = 0x00; g_srv.gid[4] = 0x00; g_srv.gid[5] = 0x02;
    g_srv.alive_interval_ms = 0u;
    g_srv.alive_timeout_ms = ALIVE_CHECK_TIMEOUT_MS;
    for (i = 0; i < DOIP_MAX_SLOTS; i++) {
        g_srv.conns[i].fd = -1;
    }

    for (argi = 1; argi < argc; argi++) {
        if (strcmp(argv[argi], "--port") == 0 && argi + 1 < argc) {
            g_srv.port = (uint16_t)strtoul(argv[++argi], NULL, 10);
        } else if (strcmp(argv[argi], "--entity-addr") == 0 && argi + 1 < argc) {
            g_srv.entity_addr = (uint16_t)strtoul(argv[++argi], NULL, 0);
        } else if (strcmp(argv[argi], "--vin") == 0 && argi + 1 < argc) {
            const char *v = argv[++argi];
            if (!valid_vin(v)) {
                fprintf(stderr, "invalid VIN '%s' (17 chars, no I/O/Q)\n", v);
                return 2;
            }
            strncpy(g_srv.vin, v, UDS_VIN_LEN);
            g_srv.vin[UDS_VIN_LEN] = '\0';
        } else if (strcmp(argv[argi], "--alive-interval-ms") == 0 && argi + 1 < argc) {
            g_srv.alive_interval_ms = strtoull(argv[++argi], NULL, 10);
        } else if (strcmp(argv[argi], "--alive-timeout-ms") == 0 && argi + 1 < argc) {
            g_srv.alive_timeout_ms = strtoull(argv[++argi], NULL, 10);
        } else if (strcmp(argv[argi], "--help") == 0 || strcmp(argv[argi], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 2;
        }
    }

#ifdef DOIP_HOST_SIM
    host_sim = "yes";
#endif
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif
    doip_log_init("doipd");
    g_srv.uds = uds_link_create();
    if (g_srv.uds == NULL) {
        doip_log("failed to create UDS link");
        return 1;
    }
    if (open_sockets(g_srv.port) != 0) {
        uds_link_destroy(g_srv.uds);
        return 1;
    }
    set_realtime_priority();
    doip_log("DoIP entity on port %u: entity=0x%04X VIN=%s max_payload=%u host_sim=%s",
             (unsigned)g_srv.port, g_srv.entity_addr, g_srv.vin,
             (unsigned)DOIP_MAX_PAYLOAD, host_sim);
    last_tick = doip_now_ms();

    for (;;) {
        struct pollfd pfds[2 + DOIP_MAX_SLOTS];
        int map[2 + DOIP_MAX_SLOTS];
        nfds_t nfds = 0;
        int timeout_ms;
        int rc;
        uint64_t now;

        pfds[nfds].fd = g_srv.tcp_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        map[nfds] = -1;
        nfds++;
        pfds[nfds].fd = g_srv.udp_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        map[nfds] = -2;
        nfds++;
        for (i = 0; i < DOIP_MAX_SLOTS; i++) {
            if (g_srv.conns[i].fd >= 0) {
                pfds[nfds].fd = g_srv.conns[i].fd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                map[nfds] = (int)i;
                nfds++;
            }
        }
        timeout_ms = any_pending() ? 5 : 25;
        rc = poll(pfds, nfds, timeout_ms);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            doip_log("poll failed: %s", strerror(errno));
            break;
        }
        now = doip_now_ms();
        if (rc > 0) {
            for (i = 0; i < nfds; i++) {
                if (pfds[i].revents == 0) {
                    continue;
                }
                if (map[i] == -1) {
                    if (pfds[i].revents & POLLIN) {
                        accept_clients();
                    }
                    continue;
                }
                if (map[i] == -2) {
                    if (pfds[i].revents & POLLIN) {
                        udp_receive();
                    }
                    continue;
                }
                {
                    int idx = map[i];
                    conn_t *c = &g_srv.conns[idx];
                    if (c->fd < 0) {
                        continue;
                    }
                    if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                        /* Drain any final bytes before closing on HUP. */
                        if (pfds[i].revents & POLLIN) {
                            tcp_read_conn(c);
                        }
                        if (c->fd >= 0 && !(pfds[i].revents & POLLIN)) {
                            conn_close(c, "socket error/hangup");
                        } else if (c->fd >= 0 && (pfds[i].revents & (POLLERR | POLLNVAL))) {
                            conn_close(c, "socket error");
                        }
                    } else if (pfds[i].revents & POLLIN) {
                        tcp_read_conn(c);
                    }
                }
            }
        }
        /* Refresh the clock: handling an incoming frame may have armed a pending
         * operation with a timestamp later than the pre-dispatch `now`. */
        now = doip_now_ms();
        poll_pending_responses(now);
        if (now - last_tick >= 25u) {
            run_alive_checks(now);
            last_tick = now;
        }
    }

    for (i = 0; i < DOIP_MAX_SLOTS; i++) {
        conn_close(&g_srv.conns[i], "shutdown");
    }
    if (g_srv.tcp_fd >= 0) {
        close(g_srv.tcp_fd);
    }
    if (g_srv.udp_fd >= 0) {
        close(g_srv.udp_fd);
    }
    uds_link_destroy(g_srv.uds);
    return 0;
}
