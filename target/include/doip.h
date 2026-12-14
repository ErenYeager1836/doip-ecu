/*
 * doip.h - ISO 13400-2 (DoIP) wire definitions shared by doipd and host tools.
 *
 * All multi-byte integer fields on the wire are big-endian.
 */
#ifndef DOIP_ECU_DOIP_H
#define DOIP_ECU_DOIP_H

#include <stddef.h>
#include <stdint.h>

#define DOIP_PORT 13400u

/* Protocol versions understood by this entity. */
#define DOIP_VERSION_2010 0x02u /* ISO 13400-2:2010 */
#define DOIP_VERSION_2019 0x03u /* ISO 13400-2:2019 */

#define DOIP_HEADER_LEN 8u
#define DOIP_MAX_PAYLOAD 16384u /* largest DoIP payload accepted */
#define DOIP_MAX_DIAG_DATA (DOIP_MAX_PAYLOAD - 4u)

#define DOIP_ENTITY_ADDR 0x0100u   /* logical address of this DoIP node */
#define DOIP_FUNCTIONAL_ADDR 0xE000u
#define DOIP_TESTER_ADDR_MIN 0x0E00u
#define DOIP_TESTER_ADDR_MAX 0x0EFFu
#define DOIP_MAX_CONNS 4u

/* Payload types (ISO 13400-2 Table 17). */
#define DOIP_PT_GENERIC_NACK 0x0000u
#define DOIP_PT_VEHICLE_ID_REQ 0x0001u
#define DOIP_PT_VEHICLE_ID_REQ_EID 0x0002u
#define DOIP_PT_VEHICLE_ID_REQ_VIN 0x0003u
#define DOIP_PT_VEHICLE_ANNOUNCE 0x0004u
#define DOIP_PT_ROUTING_ACT_REQ 0x0005u
#define DOIP_PT_ROUTING_ACT_RSP 0x0006u
#define DOIP_PT_ALIVE_CHECK_REQ 0x0007u
#define DOIP_PT_ALIVE_CHECK_RSP 0x0008u
#define DOIP_PT_ENTITY_STATUS_REQ 0x4001u
#define DOIP_PT_ENTITY_STATUS_RSP 0x4002u
#define DOIP_PT_POWER_MODE_REQ 0x4003u
#define DOIP_PT_POWER_MODE_RSP 0x4004u
#define DOIP_PT_DIAG_MESSAGE 0x8001u
#define DOIP_PT_DIAG_ACK 0x8002u
#define DOIP_PT_DIAG_NACK 0x8003u

/* Generic DoIP header negative acknowledge codes (Table 19). */
#define DOIP_NACK_INVALID_PATTERN 0x00u
#define DOIP_NACK_UNKNOWN_PAYLOAD 0x01u
#define DOIP_NACK_TOO_LARGE 0x02u
#define DOIP_NACK_OUT_OF_MEMORY 0x03u
#define DOIP_NACK_INVALID_LENGTH 0x04u

/* Routing activation response codes (Table 49). */
#define DOIP_RA_UNKNOWN_SOURCE 0x00u
#define DOIP_RA_ALL_SOCKETS_ACTIVE 0x01u
#define DOIP_RA_SOURCE_MISMATCH 0x02u
#define DOIP_RA_SOURCE_ALREADY_ACTIVE 0x03u
#define DOIP_RA_REJECTED_CONFIRMATION 0x05u
#define DOIP_RA_UNSUPPORTED_TYPE 0x06u
#define DOIP_RA_SUCCESS 0x10u

/* Diagnostic message negative acknowledge codes (Table 26). */
#define DOIP_DIAG_NACK_INVALID_SOURCE 0x02u
#define DOIP_DIAG_NACK_UNKNOWN_TARGET 0x03u
#define DOIP_DIAG_NACK_TOO_LARGE 0x04u
#define DOIP_DIAG_NACK_OUT_OF_MEMORY 0x05u
#define DOIP_DIAG_NACK_TARGET_UNREACHABLE 0x06u
#define DOIP_DIAG_NACK_UNKNOWN_NETWORK 0x07u
#define DOIP_DIAG_NACK_TP_ERROR 0x08u

/* DoIP entity node types (Table 21). */
#define DOIP_NODETYPE_GATEWAY 0x00u
#define DOIP_NODETYPE_NODE 0x01u

/* Diagnostic power mode values (Table 24). */
#define DOIP_POWER_MODE_NOT_READY 0x00u
#define DOIP_POWER_MODE_READY 0x01u
#define DOIP_POWER_MODE_NOT_SUPPORTED 0x02u

static inline uint16_t doip_get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline uint32_t doip_get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint64_t doip_get_be64(const uint8_t *p)
{
    return ((uint64_t)doip_get_be32(p) << 32) | doip_get_be32(p + 4);
}

static inline void doip_put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFu);
}

static inline void doip_put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static inline void doip_put_be64(uint8_t *p, uint64_t v)
{
    doip_put_be32(p, (uint32_t)(v >> 32));
    doip_put_be32(p + 4, (uint32_t)(v & 0xFFFFFFFFu));
}

/* Write an 8-byte DoIP header into dst. */
static inline void doip_write_header(uint8_t *dst, uint8_t version,
                                     uint16_t payload_type, uint32_t length)
{
    dst[0] = version;
    dst[1] = (uint8_t)(~version & 0xFFu);
    doip_put_be16(dst + 2, payload_type);
    doip_put_be32(dst + 4, length);
}

#endif /* DOIP_ECU_DOIP_H */
