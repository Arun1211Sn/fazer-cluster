#include "fzc_protocol.h"

/* Plain CRC-32 (IEEE 802.3, reflected). Table-free: it runs 32 times a second
 * on 28 bytes, so the 1 KB table would cost more than it saves. */
uint32_t fzc_crc32(const void *data, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1)));
        }
    }
    return ~crc;
}
