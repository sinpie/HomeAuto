/* The pad link's sealing (header of lancap-events "Security" and "Video"): HMAC-SHA256 keystream and tags. */
#ifndef EV_CRYPTO_H
#define EV_CRYPTO_H
#include "../common/buf.h"
#include "../common/sha256.h"
#include <stddef.h>
#include <stdint.h>

extern unsigned char PANEL_KEY_BYTES[32];
extern struct hmac_key PANEL_HK;   /* HMAC with PANEL_KEY, pads precomputed */

/* HMAC(key, label . nl . np) as a precomputed key (kenc/kmac of one connection) */
void session_key(struct hmac_key *out, const char *label, const unsigned char nl[8], const unsigned char np[8]);
/* first 16 bytes of HMAC(k, a . b) */
void mac16(const struct hmac_key *k, const void *a, size_t an, const void *b, size_t bn, unsigned char out[16]);
/* d XOR keystream; block i = HMAC(k, pre . i(4B,BE)); pre is 4 or 5 bytes (direction letter and sequence number) */
void kxor(const struct hmac_key *k, const unsigned char *pre, size_t pl, const unsigned char *d, size_t n, unsigned char *out);
int ct_eq(const unsigned char *a, const unsigned char *b, size_t n);
/* "E|<seq>|<hex ct>|<hex tag>\n" appended to out (seq = the new sequence number) */
void seal_line(const struct hmac_key *kenc, const struct hmac_key *kmac, uint64_t seq, const char *line, struct buf *out);
/* video record length(4) seq(4) ciphertext tag(16) appended to out */
void seal_video(const struct hmac_key *kenc, const struct hmac_key *kmac, uint64_t seq, const unsigned char *pt, size_t n,
		struct buf *out);

#endif
