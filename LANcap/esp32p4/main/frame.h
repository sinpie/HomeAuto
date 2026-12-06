#pragma once
// Device -> PC stream framing (portable C, no ESP-IDF dependency; host-testable).
//
//   A5 5A | type(1) | len(2, LE) | payload(len) | crc16(2, LE)
//   crc16 = CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF) over type, len, payload.
//
// type LC_T_PKT payload:
//   port(1) | flags(1) | ts_us(8, LE, since boot) | orig_len(2, LE) | frame bytes
// type LC_T_TEXT payload: UTF-8 text (one log/summary line, no trailing NUL)
//
// Decoder: tools/lancap_rx.py. Bytes outside valid frames (ROM boot log, panic
// output) are shown as raw text by the decoder.
#include <stddef.h>
#include <stdint.h>

#define LC_MAGIC0 0xA5
#define LC_MAGIC1 0x5A
#define LC_T_PKT 0x01
#define LC_T_TEXT 0x02
#define LC_FRAME_OVERHEAD 7u   // magic(2) + type(1) + len(2) + crc(2)
#define LC_PKT_HDR 12u         // port, flags, ts_us(8), orig_len(2)

// flags (LC_T_PKT)
#define LC_F_FWD_OK 0x01       // forwarded to the other port (esp_eth_transmit OK)
#define LC_F_FWD_FAIL 0x02     // transmit to the other port failed
#define LC_F_NO_LINK 0x04      // other port link down, not forwarded

#ifdef __cplusplus
extern "C" {
#endif

uint16_t lc_crc16(uint16_t crc, const uint8_t *data, size_t len);

// Encodes one frame whose payload is p1[0..n1) followed by p2[0..n2).
// Returns bytes written to out, or 0 if it does not fit / payload > 65535.
size_t lc_frame_encode(uint8_t type, const uint8_t *p1, size_t n1,
                       const uint8_t *p2, size_t n2, uint8_t *out, size_t out_cap);

// Fills the 12-byte LC_T_PKT header.
void lc_pkt_header(uint8_t hdr[LC_PKT_HDR], uint8_t port, uint8_t flags,
                   int64_t ts_us, uint16_t orig_len);

#ifdef __cplusplus
}
#endif
