/* HomePanel: the LANcap picture/voice link's record cipher (VideoLink.RecordCipher): HMAC-SHA256 as keystream and tag.
 * A 20 kB camera picture takes some 640 keystream HMACs; with the key's two SHA-256 states kept, each is two
 * compressions here instead of a javax.crypto.Mac call with nine small updates. */
#include <string.h>
#include "record.h"

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
    0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
    0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
static const uint32_t IV[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

/* One block, given as 16 big-endian words already in host order; w is used up. */
static void compress(uint32_t s[8], uint32_t w[16])
{
    uint32_t a = s[0], b = s[1], c = s[2], d = s[3], e = s[4], f = s[5], g = s[6], h = s[7];
    for (int i = 0; i < 64; i++) {
        if (i >= 16) {
            uint32_t x = w[(i + 1) & 15], y = w[(i + 14) & 15];
            w[i & 15] += (ROR(x, 7) ^ ROR(x, 18) ^ (x >> 3)) + w[(i + 9) & 15] + (ROR(y, 17) ^ ROR(y, 19) ^ (y >> 10));
        }
        uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + (g ^ (e & (f ^ g))) + K[i] + w[i & 15];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) | (c & (a | b)));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s[0] += a; s[1] += b; s[2] += c; s[3] += d; s[4] += e; s[5] += f; s[6] += g; s[7] += h;
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static void compress_bytes(uint32_t s[8], const uint8_t *p)
{
    uint32_t w[16];
    for (int i = 0; i < 16; i++) w[i] = be32(p + 4 * i);
    compress(s, w);
}

/* The outer hash of an HMAC: digest in[8] (words) -> out[8], starting from the key's outer state. */
static void outer(const uint32_t state[8], const uint32_t in[8], uint32_t out[8])
{
    uint32_t w[16];
    memcpy(w, in, 32);
    w[8] = 0x80000000u; memset(w + 9, 0, 24); w[15] = (64 + 32) * 8;
    memcpy(out, state, 32);
    compress(out, w);
}

void hp_rec_key(const uint8_t *key, int n, uint32_t st[16])
{
    uint8_t pad[64];
    for (int k = 0; k < 2; k++) {
        memset(pad, k ? 0x5c : 0x36, 64);
        for (int i = 0; i < n && i < 64; i++) pad[i] ^= key[i];
        memcpy(st + 8 * k, IV, 32);
        compress_bytes(st + 8 * k, pad);
    }
    memset(pad, 0, 64);
}

void hp_rec_xor(const uint32_t st[16], uint8_t prefix, uint32_t seq, const uint8_t *src, uint8_t *dst, int n)
{
    for (int b = 0; b * 32 < n; b++) {
        /* prefix(1) seq(4 BE) b(4 BE): 9 bytes after the key block */
        uint32_t w[16] = {(uint32_t)prefix << 24 | seq >> 8, seq << 24 | (uint32_t)b >> 8, (uint32_t)b << 24 | 0x800000u};
        uint32_t in[8], ks[8];
        uint8_t out[32];
        w[15] = (64 + 9) * 8;
        memcpy(in, st, 32);
        compress(in, w);
        outer(st + 8, in, ks);
        for (int i = 0; i < 8; i++) put32(out + 4 * i, ks[i]);
        int m = n - b * 32 < 32 ? n - b * 32 : 32;
        for (int i = 0; i < m; i++) dst[b * 32 + i] = src[b * 32 + i] ^ out[i];
    }
}

void hp_rec_tag(const uint32_t st[16], const uint8_t label[4], uint32_t seq, const uint8_t *data, int n, uint8_t out[32])
{
    uint32_t s[8], t[8];
    uint8_t buf[128];
    int have = 8, done = 0;
    uint64_t bits = (uint64_t)(64 + 8 + (int64_t)n) * 8;
    memcpy(s, st, 32);
    memcpy(buf, label, 4); put32(buf + 4, seq);
    if (n >= 56) {
        memcpy(buf + 8, data, 56);
        compress_bytes(s, buf);
        for (done = 56; n - done >= 64; done += 64) compress_bytes(s, data + done);
        have = 0;
    }
    memcpy(buf + have, data + done, n - done);
    have += n - done;
    int end = have + 9 <= 64 ? 64 : 128;
    buf[have] = 0x80;
    memset(buf + have + 1, 0, end - have - 1);
    put32(buf + end - 8, (uint32_t)(bits >> 32)); put32(buf + end - 4, (uint32_t)bits);
    for (int p = 0; p < end; p += 64) compress_bytes(s, buf + p);
    outer(st + 8, s, t);
    for (int i = 0; i < 8; i++) put32(out + 4 * i, t[i]);
}
