#include "wsn_proto.h"
#include <stdio.h>

/* CRC-32/ISO-HDLC ("zlib"): reflected polynomial 0xEDB88320, init 0xFFFFFFFF,
 * final XOR 0xFFFFFFFF. Implemented bitwise (no 1 KiB table) because it is
 * only used for OTA images and the per-chunk cost is negligible.
 */
#define WSN_CRC32_POLY_REFLECTED 0xEDB88320U

uint32_t wsn_crc32_begin(void)
{
    return 0xFFFFFFFFU;
}

uint32_t wsn_crc32_update(uint32_t crc, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (uint8_t b = 0; b < 8; b++) {
            if (crc & 1U) {
                crc = (crc >> 1) ^ WSN_CRC32_POLY_REFLECTED;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}

uint32_t wsn_crc32_end(uint32_t crc)
{
    return crc ^ 0xFFFFFFFFU;
}

uint8_t wsn_crc8(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint8_t crc = 0x00U;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (uint8_t b = 0; b < 8; b++) {
            if (crc & 0x80U) {
                crc = (uint8_t)((crc << 1) ^ 0x31U);
            } else {
                crc <<= 1;
            }
        }
    }
    return crc;
}

void wsn_pkt_finalize(void *pkt, size_t total_len)
{
    if (!pkt || total_len < 3) {
        return;
    }
    uint8_t *b = (uint8_t *)pkt;
    b[0] = WSN_PROTO_MAGIC;
    b[1] = WSN_PROTO_VERSION;
    b[total_len - 1] = wsn_crc8(b, total_len - 1);
}

bool wsn_pkt_validate(const void *pkt, size_t actual_len, size_t expected_len)
{
    if (!pkt || actual_len != expected_len || expected_len < 3) {
        return false;
    }
    const uint8_t *b = (const uint8_t *)pkt;
    if (b[0] != WSN_PROTO_MAGIC || b[1] != WSN_PROTO_VERSION) {
        return false;
    }
    uint8_t calc = wsn_crc8(b, expected_len - 1);
    return calc == b[expected_len - 1];
}

void wsn_ieee_to_str(const uint8_t ieee_le[8], char out_str[24])
{
    if (!ieee_le || !out_str) {
        return;
    }
    snprintf(out_str, 24, "%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x",
             ieee_le[7], ieee_le[6], ieee_le[5], ieee_le[4],
             ieee_le[3], ieee_le[2], ieee_le[1], ieee_le[0]);
}
