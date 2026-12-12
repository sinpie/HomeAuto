/* HMAC-SHA256 keystream and tag of the LANcap picture/voice link's records (record.c). */
#ifndef HP_RECORD_H
#define HP_RECORD_H
#include <stdint.h>
/* A key's two SHA-256 states (inner, outer) into st. n <= 64. */
void hp_rec_key(const uint8_t *key, int n, uint32_t st[16]);
/* dst = src xor HMAC(key, prefix seq block), 32 bytes per block; src and dst may be the same. */
void hp_rec_xor(const uint32_t st[16], uint8_t prefix, uint32_t seq, const uint8_t *src, uint8_t *dst, int n);
/* HMAC(key, label seq data). */
void hp_rec_tag(const uint32_t st[16], const uint8_t label[4], uint32_t seq, const uint8_t *data, int n, uint8_t out[32]);
#endif
