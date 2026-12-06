#include "frame.h"
#include <string.h>

uint16_t lc_crc16(uint16_t crc, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

size_t lc_frame_encode(uint8_t type, const uint8_t *p1, size_t n1,
                       const uint8_t *p2, size_t n2, uint8_t *out, size_t out_cap)
{
    size_t n = n1 + n2;
    if (n > 0xFFFF || out_cap < n + LC_FRAME_OVERHEAD) {
        return 0;
    }
    out[0] = LC_MAGIC0;
    out[1] = LC_MAGIC1;
    out[2] = type;
    out[3] = (uint8_t)(n & 0xFF);
    out[4] = (uint8_t)(n >> 8);
    if (n1) {
        memcpy(out + 5, p1, n1);
    }
    if (n2) {
        memcpy(out + 5 + n1, p2, n2);
    }
    uint16_t crc = lc_crc16(0xFFFF, out + 2, 3 + n);
    out[5 + n] = (uint8_t)(crc & 0xFF);
    out[6 + n] = (uint8_t)(crc >> 8);
    return n + LC_FRAME_OVERHEAD;
}

void lc_pkt_header(uint8_t hdr[LC_PKT_HDR], uint8_t port, uint8_t flags,
                   int64_t ts_us, uint16_t orig_len)
{
    uint64_t t = (uint64_t)ts_us;
    hdr[0] = port;
    hdr[1] = flags;
    for (int i = 0; i < 8; i++) {
        hdr[2 + i] = (uint8_t)(t >> (8 * i));
    }
    hdr[10] = (uint8_t)(orig_len & 0xFF);
    hdr[11] = (uint8_t)(orig_len >> 8);
}
