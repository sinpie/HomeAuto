/* Sealing of pad and video links: the same bytes as the Perl (core Digest::SHA) and the pads (mbedtls) make. */
#include "crypto.h"
#include <stdlib.h>
#include <string.h>

unsigned char PANEL_KEY_BYTES[32];
struct hmac_key PANEL_HK;

void session_key(struct hmac_key *out, const char *label, const unsigned char nl[8], const unsigned char np[8])
{
	unsigned char k[SHA256_LEN];
	hmac_key_run3(&PANEL_HK, label, strlen(label), nl, 8, np, 8, k);
	hmac_key_init(out, k, sizeof k);
}

void mac16(const struct hmac_key *k, const void *a, size_t an, const void *b, size_t bn, unsigned char out[16])
{
	unsigned char h[SHA256_LEN];
	hmac_key_run3(k, a, an, b, bn, NULL, 0, h);
	memcpy(out, h, 16);
}

void kxor(const struct hmac_key *k, const unsigned char *pre, size_t pl, const unsigned char *d, size_t n, unsigned char *out)
{
	unsigned char in[16], ks[SHA256_LEN];
	size_t i, j;
	uint32_t b = 0;
	memcpy(in, pre, pl);
	for (i = 0; i < n; i += 32, b++) {
		put32(in + pl, b);
		hmac_key_run3(k, in, pl + 4, NULL, 0, NULL, 0, ks);
		for (j = 0; j < 32 && i + j < n; j++)
			out[i + j] = d[i + j] ^ ks[j];
	}
}

int ct_eq(const unsigned char *a, const unsigned char *b, size_t n)
{
	unsigned d = 0;
	size_t i;
	for (i = 0; i < n; i++)
		d |= (unsigned)(a[i] ^ b[i]);
	return d == 0;
}

void seal_line(const struct hmac_key *kenc, const struct hmac_key *kmac, uint64_t seq, const char *line, struct buf *out)
{
	size_t n = strlen(line);
	unsigned char pre[4], tag[16], m[8];
	unsigned char *ct = malloc(n + 1);
	char *hx = malloc(2 * n + 1), th[33];
	if (!ct || !hx)
		abort();
	put32(pre, (uint32_t)seq);
	kxor(kenc, pre, 4, (const unsigned char *)line, n, ct);
	memcpy(m, "L2P|", 4);
	memcpy(m + 4, pre, 4);
	mac16(kmac, m, 8, ct, n, tag);
	hex_enc(ct, n, hx);
	hex_enc(tag, 16, th);
	buf_addf(out, "E|%llu|%s|%s\n", (unsigned long long)seq, hx, th);
	free(ct);
	free(hx);
}

void seal_video(const struct hmac_key *kenc, const struct hmac_key *kmac, uint64_t seq, const unsigned char *pt, size_t n,
		struct buf *out)
{
	unsigned char hd[8], pre[5], m[8], tag[16];
	size_t at;
	pre[0] = 'V';
	put32(pre + 1, (uint32_t)seq);
	put32(hd, (uint32_t)(4 + n + 16));
	put32(hd + 4, (uint32_t)seq);
	buf_add(out, hd, 8);
	unsigned char *ct = buf_grow(out, n);   /* the ciphertext straight into the queue */
	at = (size_t)(ct - BUF_D(out));
	if (n)
		kxor(kenc, pre, 5, pt, n, ct);
	memcpy(m, "VID|", 4);
	put32(m + 4, (uint32_t)seq);
	mac16(kmac, m, 8, BUF_D(out) + at, n, tag);
	buf_add(out, tag, 16);
}
