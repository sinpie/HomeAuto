#pragma once
// One-line Ethernet frame summary (portable C, host-testable).
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Writes e.g. "aa:..:01 > ff:..:ff IPv4 UDP 10.0.0.2:5000 > 10.0.0.1:5000 len=80"
// into out (always NUL-terminated if cap > 0). Returns strlen(out).
size_t lc_pkt_summary(const uint8_t *f, size_t len, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
