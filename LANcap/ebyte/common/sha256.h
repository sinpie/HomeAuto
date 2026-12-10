/* SHA-256 (FIPS 180-4) and HMAC-SHA256 (RFC 2104), no external library. */
#ifndef LC_SHA256_H
#define LC_SHA256_H
#include <stddef.h>
#include <stdint.h>

#define SHA256_LEN 32

struct sha256 {
	uint32_t h[8];
	uint64_t len;          /* bytes hashed so far */
	unsigned char blk[64];
	size_t n;              /* bytes waiting in blk */
};

void sha256_init(struct sha256 *s);
void sha256_update(struct sha256 *s, const void *d, size_t n);
void sha256_final(struct sha256 *s, unsigned char out[SHA256_LEN]);
void sha256(const void *d, size_t n, unsigned char out[SHA256_LEN]);

/* A key with its inner and outer pad blocks already hashed: one HMAC of a short message then costs two compressions. */
struct hmac_key {
	struct sha256 in, out;
};
void hmac_key_init(struct hmac_key *k, const void *key, size_t klen);
/* HMAC of the concatenation of up to three parts (any may be NULL with length 0). */
void hmac_key_run3(const struct hmac_key *k, const void *a, size_t an, const void *b, size_t bn, const void *c, size_t cn,
		   unsigned char out[SHA256_LEN]);
void hmac_sha256(const void *key, size_t klen, const void *d, size_t n, unsigned char out[SHA256_LEN]);

#endif
