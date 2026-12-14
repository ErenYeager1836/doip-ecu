/*
 * uds_ipc.h - private QNX native message-passing protocol between doipd and
 * uds_core. These two processes are separate address spaces; all diagnostic
 * requests cross a QNX channel as synchronous messages (MsgSend/MsgReceive/
 * MsgReply).
 */
#ifndef DOIP_ECU_UDS_IPC_H
#define DOIP_ECU_UDS_IPC_H

#include <stdint.h>

#define UDS_IPC_MAGIC 0x55445331u /* "UDS1" */
#define UDS_IPC_MAX_DATA 4096u
#define UDS_IPC_SERVICE_NAME "uds_ecu"

/* Commands sent by doipd / diagctl. */
#define UDS_CMD_REQUEST 1u
#define UDS_CMD_POLL 2u
#define UDS_CMD_STATUS 3u
#define UDS_CMD_INJECT_DTC 4u
#define UDS_CMD_CLEAR_DTC 5u

/* Response status values. */
#define UDS_IPC_FINAL 0u        /* data[] holds a final UDS response            */
#define UDS_IPC_PENDING 1u      /* data[] holds 0x7F SID 0x78; poll for final  */
#define UDS_IPC_NONE 2u         /* positive response suppressed (len == 0)     */
#define UDS_IPC_STILL_PENDING 3u /* poll: routine still running                 */
#define UDS_IPC_NO_PENDING 4u   /* poll: nothing pending                       */
#define UDS_IPC_OK 5u           /* command succeeded, data[] holds text        */
#define UDS_IPC_ERROR 6u        /* command failed                              */

typedef struct {
    uint32_t magic;
    uint32_t cmd;
    uint32_t arg;  /* INJECT_DTC: 24-bit DTC code */
    uint32_t len;  /* REQUEST: UDS request length  */
    uint8_t data[UDS_IPC_MAX_DATA];
} uds_ipc_req_t;

typedef struct {
    uint32_t magic;
    uint32_t status;
    uint32_t len;
    uint32_t aux; /* INJECT_DTC: status byte, or auxiliary info */
    uint8_t data[UDS_IPC_MAX_DATA];
} uds_ipc_rsp_t;

#endif /* DOIP_ECU_UDS_IPC_H */
