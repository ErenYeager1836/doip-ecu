/*
 * uds_link.h - transport-neutral link from doipd to the UDS engine.
 *
 * On QNX the link is implemented with native message passing to the separate
 * uds_core process (uds_link_qnx.c). The host simulator links the engine
 * in-process (uds_link_host.c) so the DoIP state machine can be tested on any
 * POSIX host.
 */
#ifndef DOIP_ECU_UDS_LINK_H
#define DOIP_ECU_UDS_LINK_H

#include <stddef.h>
#include <stdint.h>

#define UDS_LINK_FINAL 0   /* resp holds final UDS response        */
#define UDS_LINK_PENDING 1 /* resp holds RCRRP (0x7F SID 0x78)     */
#define UDS_LINK_NONE 2    /* suppressed positive: send nothing    */
#define UDS_LINK_ERROR 3   /* backend unavailable                  */

typedef struct uds_link uds_link_t;

uds_link_t *uds_link_create(void);
void uds_link_destroy(uds_link_t *link);

/* Send one UDS request PDU; returns UDS_LINK_* and fills resp/out_len. */
int uds_link_request(uds_link_t *link, const uint8_t *req, size_t req_len,
                     uint8_t *resp, size_t resp_cap, size_t *out_len);

/* Poll a pending routine. Returns 1 when a final response is ready (out_len
 * may be 0 if it was suppressed), 0 while still running, -1 on error. */
int uds_link_poll(uds_link_t *link, uint8_t *resp, size_t resp_cap,
                  size_t *out_len);

/* Host-side/test helpers. On QNX they are implemented as IPC commands. */
int uds_link_inject_dtc(uds_link_t *link, uint32_t code, uint8_t status);
int uds_link_clear_dtcs(uds_link_t *link);
int uds_link_status(uds_link_t *link, char *buf, size_t cap);

#endif /* DOIP_ECU_UDS_LINK_H */
