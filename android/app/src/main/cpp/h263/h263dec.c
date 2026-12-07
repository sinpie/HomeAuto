/*
 * HomePanel: H.263 picture decoder (see h263dec.h for what it covers), written for the app from ITU-T H.263 (1996).
 * The variable-length code tables (MCBPC, CBPY, MVD, TCOEF and its run/level values) and the zigzag order are taken
 * from FFmpeg 7.1 (libavcodec/h263data.c, mathtables.c; LGPL 2.1, ../g723/COPYING.LGPLv2.1).
 */
#include "h263dec.h"
#include <stdlib.h>
#include <string.h>

/* ---------- tables (FFmpeg h263data.c / mathtables.c) ---------- */
/* every table: { code, length in bits } per symbol; length 0 = no code */
static const uint16_t intra_mcbpc_tab[9][2] = {
    { 1, 1 }, { 1, 3 }, { 2, 3 }, { 3, 3 }, { 1, 4 }, { 1, 6 }, { 2, 6 }, { 3, 6 }, { 1, 9 }
};
static const uint16_t inter_mcbpc_tab[28][2] = {
    { 1, 1 }, { 3, 4 }, { 2, 4 }, { 5, 6 }, { 3, 5 }, { 4, 8 }, { 3, 8 }, { 3, 7 }, { 3, 3 }, { 7, 7 }, { 6, 7 }, { 5, 9 },
    { 4, 6 }, { 4, 9 }, { 3, 9 }, { 2, 9 }, { 2, 3 }, { 5, 7 }, { 4, 7 }, { 5, 8 }, { 1, 9 }, { 0, 0 }, { 0, 0 }, { 0, 0 },
    { 2, 11 }, { 12, 13 }, { 14, 13 }, { 15, 13 }
};
static const uint16_t cbpy_tab[16][2] = {
    {  3, 4 }, { 5, 5 }, { 4, 5 }, { 9, 4 }, {  3, 5 }, { 7, 4 }, { 2, 6 },
    { 11, 4 }, { 2, 5 }, { 3, 6 }, { 5, 4 }, { 10, 4 }, { 4, 4 }, { 8, 4 },
    {  6, 4 }, { 3, 2 }
};
static const uint16_t mv_tab[33][2] = {
    {  1,  1 }, {  1,  2 }, {  1,  3 }, {  1,  4 }, {  3,  6 }, {  5,  7 },
    {  4,  7 }, {  3,  7 }, { 11,  9 }, { 10,  9 }, {  9,  9 }, { 17, 10 },
    { 16, 10 }, { 15, 10 }, { 14, 10 }, { 13, 10 }, { 12, 10 }, { 11, 10 },
    { 10, 10 }, {  9, 10 }, {  8, 10 }, {  7, 10 }, {  6, 10 }, {  5, 10 },
    {  4, 10 }, {  7, 11 }, {  6, 11 }, {  5, 11 }, {  4, 11 }, {  3, 11 },
    {  2, 11 }, {  3, 12 }, {  2, 12 }
};
/* TCOEF: entries 0..57 LAST = 0, 58..101 LAST = 1, 102 = ESCAPE */
static const uint16_t tcoef_vlc[103][2] = {
    {  0x2,  2 }, {  0xf,  4 }, { 0x15,  6 }, { 0x17,  7 }, { 0x1f,  8 }, { 0x25,  9 }, { 0x24,  9 }, { 0x21, 10 },
    { 0x20, 10 }, {  0x7, 11 }, {  0x6, 11 }, { 0x20, 11 }, {  0x6,  3 }, { 0x14,  6 }, { 0x1e,  8 }, {  0xf, 10 },
    { 0x21, 11 }, { 0x50, 12 }, {  0xe,  4 }, { 0x1d,  8 }, {  0xe, 10 }, { 0x51, 12 }, {  0xd,  5 }, { 0x23,  9 },
    {  0xd, 10 }, {  0xc,  5 }, { 0x22,  9 }, { 0x52, 12 }, {  0xb,  5 }, {  0xc, 10 }, { 0x53, 12 }, { 0x13,  6 },
    {  0xb, 10 }, { 0x54, 12 }, { 0x12,  6 }, {  0xa, 10 }, { 0x11,  6 }, {  0x9, 10 }, { 0x10,  6 }, {  0x8, 10 },
    { 0x16,  7 }, { 0x55, 12 }, { 0x15,  7 }, { 0x14,  7 }, { 0x1c,  8 }, { 0x1b,  8 }, { 0x21,  9 }, { 0x20,  9 },
    { 0x1f,  9 }, { 0x1e,  9 }, { 0x1d,  9 }, { 0x1c,  9 }, { 0x1b,  9 }, { 0x1a,  9 }, { 0x22, 11 }, { 0x23, 11 },
    { 0x56, 12 }, { 0x57, 12 }, {  0x7,  4 }, { 0x19,  9 }, {  0x5, 11 }, {  0xf,  6 }, {  0x4, 11 }, {  0xe,  6 },
    {  0xd,  6 }, {  0xc,  6 }, { 0x13,  7 }, { 0x12,  7 }, { 0x11,  7 }, { 0x10,  7 }, { 0x1a,  8 }, { 0x19,  8 },
    { 0x18,  8 }, { 0x17,  8 }, { 0x16,  8 }, { 0x15,  8 }, { 0x14,  8 }, { 0x13,  8 }, { 0x18,  9 }, { 0x17,  9 },
    { 0x16,  9 }, { 0x15,  9 }, { 0x14,  9 }, { 0x13,  9 }, { 0x12,  9 }, { 0x11,  9 }, {  0x7, 10 }, {  0x6, 10 },
    {  0x5, 10 }, {  0x4, 10 }, { 0x24, 11 }, { 0x25, 11 }, { 0x26, 11 }, { 0x27, 11 }, { 0x58, 12 }, { 0x59, 12 },
    { 0x5a, 12 }, { 0x5b, 12 }, { 0x5c, 12 }, { 0x5d, 12 }, { 0x5e, 12 }, { 0x5f, 12 }, {  0x3,  7 },
};
static const int8_t tcoef_level[102] = {
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 1, 2, 3, 4, 5, 6, 1, 2, 3, 4, 1, 2, 3, 1, 2, 3, 1, 2, 3, 1,
    2, 3, 1, 2, 1, 2, 1, 2, 1, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 3, 1, 2, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1,
};
static const int8_t tcoef_run[102] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 4, 4, 4, 5, 5, 5, 6,
    6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 0, 0, 0, 1,
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30,
    31, 32, 33, 34, 35, 36, 37, 38, 39, 40,
};
#define TCOEF_LAST0 58
#define TCOEF_ESCAPE 102
static const uint8_t zigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63
};

/* ---------- lookup tables built from the codes: index = next `bits` bits, value = symbol + 1 (0: no code) ---------- */
typedef struct Vlc { int bits; int16_t *sym; uint8_t *len; } Vlc;
static int vlc_build(Vlc *v, int bits, int n, const uint16_t (*tab)[2])
{
    v->bits = bits;
    v->sym = calloc((size_t)1 << bits, sizeof(int16_t));
    v->len = calloc((size_t)1 << bits, 1);
    if (!v->sym || !v->len) return -1;
    for (int s = 0; s < n; s++) {
        int c = tab[s][0], l = tab[s][1];
        if (l == 0 || l > bits) continue;
        int base = c << (bits - l), cnt = 1 << (bits - l);
        for (int k = 0; k < cnt; k++) { v->sym[base + k] = (int16_t)(s + 1); v->len[base + k] = (uint8_t)l; }
    }
    return 0;
}
static void vlc_free(Vlc *v) { free(v->sym); free(v->len); }

/* ---------- bit reader, most significant bit first; reading past the end gives zeros and sets `over` ---------- */
typedef struct Bits { const uint8_t *b; int n; int pos; int over; } Bits;
/* next k bits (1..24) without moving */
static inline unsigned peek(const Bits *r, int k)
{
    int byte = r->pos >> 3, nbytes = r->n >> 3;
    uint32_t v;
    if (byte + 4 <= nbytes) v = (uint32_t)r->b[byte] << 24 | (uint32_t)r->b[byte + 1] << 16 | (uint32_t)r->b[byte + 2] << 8 | r->b[byte + 3];
    else {
        v = 0;
        for (int i = 0; i < 4; i++) v = v << 8 | (byte + i >= 0 && byte + i < nbytes ? r->b[byte + i] : 0);
    }
    return (v << (r->pos & 7)) >> (32 - k);
}
static unsigned get(Bits *r, int k) { unsigned v = peek(r, k); r->pos += k; if (r->pos > r->n) r->over = 1; return v; }
static int get_vlc(Bits *r, const Vlc *v)
{
    unsigned i = peek(r, v->bits);
    if (!v->sym[i]) return -1;
    r->pos += v->len[i];
    if (r->pos > r->n) { r->over = 1; return -1; }
    return v->sym[i] - 1;
}

struct HpH263 {
    int w, h, mbw, mbh;
    uint8_t *cur[3], *ref[3];
    int have_ref;
    int16_t *mvx, *mvy;
    Vlc intra_mcbpc, inter_mcbpc, cbpy, mvd, tcoef;
};

HpH263 *hp_h263_new(void)
{
    HpH263 *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    int bad = vlc_build(&d->intra_mcbpc, 9, 9, intra_mcbpc_tab) | vlc_build(&d->inter_mcbpc, 13, 28, inter_mcbpc_tab) |
              vlc_build(&d->cbpy, 6, 16, cbpy_tab) | vlc_build(&d->mvd, 12, 33, mv_tab) | vlc_build(&d->tcoef, 12, 103, tcoef_vlc);
    if (bad) { hp_h263_free(d); return NULL; }
    return d;
}
static void free_planes(HpH263 *d)
{
    for (int k = 0; k < 3; k++) { free(d->cur[k]); free(d->ref[k]); d->cur[k] = d->ref[k] = NULL; }
    free(d->mvx); free(d->mvy); d->mvx = d->mvy = NULL;
}
void hp_h263_free(HpH263 *d)
{
    if (!d) return;
    free_planes(d);
    vlc_free(&d->intra_mcbpc); vlc_free(&d->inter_mcbpc); vlc_free(&d->cbpy); vlc_free(&d->mvd); vlc_free(&d->tcoef);
    free(d);
}
static int set_size(HpH263 *d, int w, int h)
{
    if (d->w == w && d->h == h && d->cur[0]) return 0;
    free_planes(d);
    d->w = w; d->h = h; d->mbw = w / 16; d->mbh = h / 16; d->have_ref = 0;
    for (int k = 0; k < 3; k++) {
        size_t n = k ? (size_t)(w / 2) * (h / 2) : (size_t)w * h;
        d->cur[k] = malloc(n); d->ref[k] = malloc(n);
        if (!d->cur[k] || !d->ref[k]) { free_planes(d); d->w = d->h = 0; return -1; }
        memset(d->ref[k], 128, n);
    }
    d->mvx = calloc((size_t)d->mbw * d->mbh, sizeof(int16_t));
    d->mvy = calloc((size_t)d->mbw * d->mbh, sizeof(int16_t));
    if (!d->mvx || !d->mvy) { free_planes(d); d->w = d->h = 0; return -1; }
    return 0;
}

/* ---------- reconstruction ---------- */
static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline uint8_t clip8(int v) { return (uint8_t)clampi(v, 0, 255); }

/* 8x8 inverse DCT, integer Chen-Wang algorithm as in the MPEG Software Simulation Group's reference decoder (idct.c,
 * meets IEEE 1180-1990 accuracy), on coefficients in raster order (c is changed). Adds the result to pred, or writes it
 * as is (pred == NULL). */
#define W1 2841 /* 2048 * sqrt(2) * cos(1 * pi / 16) */
#define W2 2676 /* 2048 * sqrt(2) * cos(2 * pi / 16) */
#define W3 2408 /* 2048 * sqrt(2) * cos(3 * pi / 16) */
#define W5 1609 /* 2048 * sqrt(2) * cos(5 * pi / 16) */
#define W6 1108 /* 2048 * sqrt(2) * cos(6 * pi / 16) */
#define W7 565  /* 2048 * sqrt(2) * cos(7 * pi / 16) */
/* (181 * v + 128) >> 8 (v / sqrt(2)); 64-bit: v can pass 2^23 with extreme (damaged) coefficients */
static inline int rot181(int v) { return (int)((181 * (int64_t)v + 128) >> 8); }
static inline int clamp16(int v) { return clampi(v, -32768, 32767); }
static void idct_row(int *b)
{
    int x0, x1 = b[4] * 2048, x2 = b[6], x3 = b[2], x4 = b[1], x5 = b[7], x6 = b[5], x7 = b[3], x8;
    if (!(x1 | x2 | x3 | x4 | x5 | x6 | x7)) {
        b[0] = b[1] = b[2] = b[3] = b[4] = b[5] = b[6] = b[7] = b[0] * 8;
        return;
    }
    x0 = b[0] * 2048 + 128;
    x8 = W7 * (x4 + x5); x4 = x8 + (W1 - W7) * x4; x5 = x8 - (W1 + W7) * x5;
    x8 = W3 * (x6 + x7); x6 = x8 - (W3 - W5) * x6; x7 = x8 - (W3 + W5) * x7;
    x8 = x0 + x1; x0 -= x1;
    x1 = W6 * (x3 + x2); x2 = x1 - (W2 + W6) * x2; x3 = x1 + (W2 - W6) * x3;
    x1 = x4 + x6; x4 -= x6; x6 = x5 + x7; x5 -= x7;
    x7 = x8 + x3; x8 -= x3; x3 = x0 + x2; x0 -= x2;
    x2 = rot181(x4 + x5); x4 = rot181(x4 - x5);
    /* 16-bit results like the reference (its block is short): bounds the column pass for damaged coefficients */
    b[0] = clamp16((x7 + x1) >> 8); b[1] = clamp16((x3 + x2) >> 8); b[2] = clamp16((x0 + x4) >> 8); b[3] = clamp16((x8 + x6) >> 8);
    b[4] = clamp16((x8 - x6) >> 8); b[5] = clamp16((x0 - x4) >> 8); b[6] = clamp16((x3 - x2) >> 8); b[7] = clamp16((x7 - x1) >> 8);
}
static inline int clip_res(int v) { return clampi(v, -256, 255); }
static void idct_col(int *b)
{
    int x0, x1 = b[8 * 4] * 256, x2 = b[8 * 6], x3 = b[8 * 2], x4 = b[8 * 1], x5 = b[8 * 7], x6 = b[8 * 5], x7 = b[8 * 3], x8;
    if (!(x1 | x2 | x3 | x4 | x5 | x6 | x7)) {
        int v = clip_res((b[0] + 32) >> 6);
        for (int i = 0; i < 8; i++) b[8 * i] = v;
        return;
    }
    x0 = b[0] * 256 + 8192;
    x8 = W7 * (x4 + x5) + 4; x4 = (x8 + (W1 - W7) * x4) >> 3; x5 = (x8 - (W1 + W7) * x5) >> 3;
    x8 = W3 * (x6 + x7) + 4; x6 = (x8 - (W3 - W5) * x6) >> 3; x7 = (x8 - (W3 + W5) * x7) >> 3;
    x8 = x0 + x1; x0 -= x1;
    x1 = W6 * (x3 + x2) + 4; x2 = (x1 - (W2 + W6) * x2) >> 3; x3 = (x1 + (W2 - W6) * x3) >> 3;
    x1 = x4 + x6; x4 -= x6; x6 = x5 + x7; x5 -= x7;
    x7 = x8 + x3; x8 -= x3; x3 = x0 + x2; x0 -= x2;
    x2 = rot181(x4 + x5); x4 = rot181(x4 - x5);
    b[8 * 0] = clip_res((x7 + x1) >> 14); b[8 * 1] = clip_res((x3 + x2) >> 14);
    b[8 * 2] = clip_res((x0 + x4) >> 14); b[8 * 3] = clip_res((x8 + x6) >> 14);
    b[8 * 4] = clip_res((x8 - x6) >> 14); b[8 * 5] = clip_res((x0 - x4) >> 14);
    b[8 * 6] = clip_res((x3 - x2) >> 14); b[8 * 7] = clip_res((x7 - x1) >> 14);
}
static void idct_put(int *c, uint8_t *dst, int stride, const uint8_t *pred, int pstride)
{
    for (int i = 0; i < 8; i++) idct_row(c + 8 * i);
    for (int i = 0; i < 8; i++) idct_col(c + i);
    for (int y = 0; y < 8; y++, dst += stride, c += 8) {
        if (pred) { for (int x = 0; x < 8; x++) dst[x] = clip8(pred[x] + c[x]); pred += pstride; }
        else for (int x = 0; x < 8; x++) dst[x] = clip8(c[x]);
    }
}

/* Motion-compensated block (size x size) from plane p (pw x ph) at full-pel (x, y) + half-pel flags; positions outside
 * the picture take the nearest edge pixel (H.263 Annex D; never reached by baseline vectors). */
static void mc_block(const uint8_t *p, int pw, int ph, int x, int y, int hx, int hy, int size, uint8_t *out)
{
    if (x >= 0 && y >= 0 && x + size + 1 <= pw && y + size + 1 <= ph) {
        const uint8_t *s = p + y * pw + x;
        for (int j = 0; j < size; j++, s += pw, out += size) {
            if (!hx && !hy) memcpy(out, s, size);
            else if (hx && !hy) for (int i = 0; i < size; i++) out[i] = (uint8_t)((s[i] + s[i + 1] + 1) >> 1);
            else if (!hx) for (int i = 0; i < size; i++) out[i] = (uint8_t)((s[i] + s[i + pw] + 1) >> 1);
            else for (int i = 0; i < size; i++) out[i] = (uint8_t)((s[i] + s[i + 1] + s[i + pw] + s[i + pw + 1] + 2) >> 2);
        }
        return;
    }
    for (int j = 0; j < size; j++)
        for (int i = 0; i < size; i++) {
            /* the same averages as above, with the four neighbours taken from the nearest edge pixels; a missing
             * half-pel direction repeats the pixel, which gives the same result */
            int xa = clampi(x + i, 0, pw - 1), xb = clampi(x + i + hx, 0, pw - 1);
            int ya = clampi(y + j, 0, ph - 1), yb = clampi(y + j + hy, 0, ph - 1);
            out[j * size + i] = (uint8_t)((p[ya * pw + xa] + p[ya * pw + xb] + p[yb * pw + xa] + p[yb * pw + xb] + 2) >> 2);
        }
}

/* Prediction of macroblock (mbx, mby) with vector (mx, my) in half pels: luma 16x16 into pl, chroma 8x8 into pc[2]. */
static void predict_mb(const HpH263 *d, int mbx, int mby, int mx, int my, uint8_t *pl, uint8_t pc[2][64])
{
    mc_block(d->ref[0], d->w, d->h, mbx * 16 + (mx >> 1), mby * 16 + (my >> 1), mx & 1, my & 1, 16, pl);
    int cx = (mx >> 1) | (mx & 1), cy = (my >> 1) | (my & 1);   /* chroma: luma/2, any fraction -> half pel */
    for (int k = 0; k < 2; k++)
        mc_block(d->ref[k + 1], d->w / 2, d->h / 2, mbx * 8 + (cx >> 1), mby * 8 + (cy >> 1), cx & 1, cy & 1, 8, pc[k]);
}
/* Macroblocks first..last-1 kept from the previous picture (not coded, left out or concealed): zero vectors. */
static void skip_mbs(HpH263 *d, int first, int last)
{
    for (int m = first; m < last; m++) {
        int mbx = m % d->mbw, mby = m / d->mbw;
        d->mvx[m] = d->mvy[m] = 0;
        for (int k = 0; k < 3; k++) {
            int n = k ? 8 : 16, stride = k ? d->w / 2 : d->w;
            size_t off = (size_t)(mby * n) * stride + mbx * n;
            for (int j = 0; j < n; j++) memcpy(d->cur[k] + off + (size_t)j * stride, d->ref[k] + off + (size_t)j * stride, n);
        }
    }
}

/* One block's coefficients (raster order) into c; intra: the DC is already in c[0] and coding starts at 1. */
static int read_block(HpH263 *d, Bits *r, int *c, int quant, int intra)
{
    int i = intra ? 1 : 0;
    for (;;) {
        int s = get_vlc(r, &d->tcoef), last, run, level;
        if (s < 0) return -1;
        if (s == TCOEF_ESCAPE) {
            last = (int)get(r, 1); run = (int)get(r, 6); level = (int8_t)get(r, 8);
            if (level == 0 || level == -128) return -1;
        } else {
            last = s >= TCOEF_LAST0; run = tcoef_run[s]; level = tcoef_level[s];
            if (get(r, 1)) level = -level;
        }
        i += run;
        if (i > 63) return -1;
        int a = level < 0 ? -level : level;
        int v = quant * (2 * a + 1) - ((quant & 1) ? 0 : 1);
        if (level < 0) v = -v;
        if (v < -2048) v = -2048; else if (v > 2047) v = 2047;
        c[zigzag[i]] = v;
        i++;
        if (last) return r->over ? -1 : 0;
    }
}

static int median3(int a, int b, int c)
{
    int mx = a > b ? a : b, mn = a < b ? a : b;
    return c > mx ? mx : c < mn ? mn : c;
}
static int read_mv(HpH263 *d, Bits *r, int pred, int umv)
{
    int code = get_vlc(r, &d->mvd);
    if (code < 0) return 0x7fff;
    int val = code;
    if (code && get(r, 1)) val = -val;
    val += pred;
    if (!umv) val = ((val + 32) & 63) - 32;   /* back into [-32, 31] half pels */
    else {
        if (pred < -31 && val < -63) val += 64;
        if (pred > 32 && val > 63) val -= 64;
    }
    return val;
}


int hp_h263_decode(HpH263 *d, const uint8_t *buf, int len)
{
    static const int sizes[6][2] = { { 0, 0 }, { 128, 96 }, { 176, 144 }, { 352, 288 }, { 704, 576 }, { 1408, 1152 } };
    static const int dquant_tab[4] = { -1, -2, 1, 2 };
    Bits r = { buf, len * 8, 0, 0 };
    if (len < 5 || get(&r, 22) != 0x20) return HP_H263_NOT_PICTURE;
    get(&r, 8);                                          /* TR */
    if (get(&r, 1) != 1 || get(&r, 1) != 0) return HP_H263_NOT_PICTURE;
    get(&r, 3);                                          /* split screen, document camera, freeze release */
    int fmt = (int)get(&r, 3);
    if (fmt == 7) return HP_H263_UNSUPPORTED;            /* PLUSPTYPE (H.263+) */
    if (fmt < 1 || fmt > 5) return HP_H263_NOT_PICTURE;
    int inter = (int)get(&r, 1), umv = (int)get(&r, 1), sac = (int)get(&r, 1), ap = (int)get(&r, 1), pb = (int)get(&r, 1);
    if (sac || ap || pb) return HP_H263_UNSUPPORTED;
    int quant = (int)get(&r, 5);
    int cpm = (int)get(&r, 1);
    if (cpm) get(&r, 2);                                 /* PSBI */
    while (get(&r, 1)) { get(&r, 8); if (r.over) return HP_H263_NOT_PICTURE; }   /* PEI / PSPARE */
    if (quant == 0 || r.over) return HP_H263_NOT_PICTURE;
    if (set_size(d, sizes[fmt][0], sizes[fmt][1])) return HP_H263_NOT_PICTURE;
    if (inter && !d->have_ref) return HP_H263_NO_REFERENCE;

    int rows_per_gob = d->h <= 400 ? 1 : d->h <= 800 ? 2 : 4;
    int gobs = d->mbh / rows_per_gob, damaged = 0, mb = 0;
    for (int g = 0; g < gobs && !damaged; ) {
        int gob_header = 0;
        if (g > 0) {
            /* GBSC (16 zeros, a one; byte-alignment zeros before it), GN, [GSBI], GFID, GQUANT */
            int z = 0;
            while (z < 24 && !peek(&r, 1) && r.pos + z < r.n) { r.pos++; z++; }
            if (z >= 16 && peek(&r, 1) == 1) {
                get(&r, 1);
                int gn = (int)get(&r, 5);
                if (gn == 0 || gn == 31 || gn < g || gn >= gobs) { damaged = 1; break; }
                if (cpm) get(&r, 2);
                get(&r, 2);
                quant = (int)get(&r, 5);
                if (quant == 0) { damaged = 1; break; }
                skip_mbs(d, mb, gn * rows_per_gob * d->mbw);   /* GOBs left out of the picture: keep the previous one */
                mb = gn * rows_per_gob * d->mbw; g = gn;
                gob_header = 1;
            } else r.pos -= z;
        }
        int gob_first_mb = mb;
        for (int k = 0; k < rows_per_gob * d->mbw && !damaged; k++, mb++) {
            int mbx = mb % d->mbw, mby = mb / d->mbw;
            int mcbpc, intra, q;
            for (;;) {
                if (inter && get(&r, 1)) { mcbpc = -1; break; }     /* COD = 1: not coded */
                mcbpc = get_vlc(&r, inter ? &d->inter_mcbpc : &d->intra_mcbpc);
                if (mcbpc == (inter ? 20 : 8)) continue;             /* stuffing */
                break;
            }
            if (r.over) { damaged = 1; break; }
            if (mcbpc == -1 && inter) { skip_mbs(d, mb, mb + 1); continue; }
            if (mcbpc < 0) { damaged = 1; break; }
            if (inter) {
                int type = mcbpc >> 2;
                if (type > 3) { damaged = 1; break; }                /* INTER4V needs Annex F */
                intra = type == 1 || type == 3; q = type >= 2;
            } else { intra = 1; q = mcbpc >= 4; }
            int cbpy = get_vlc(&r, &d->cbpy);
            if (cbpy < 0) { damaged = 1; break; }
            if (!intra) cbpy ^= 15;
            int cbp = (cbpy << 2) | (mcbpc & 3);
            if (q) { quant += dquant_tab[get(&r, 2)]; quant = quant < 1 ? 1 : quant > 31 ? 31 : quant; }
            int mx = 0, my = 0;
            if (!intra) {
                /* prediction: median of left, above and above-right (H.263 6.1.1) */
                /* neighbour index, -1: zero vector. Above / above-right outside the picture or this GOB: the left one. */
                int top = mby == 0 || (gob_header && mb - gob_first_mb < d->mbw);
                int l = mbx > 0 ? mb - 1 : -1;
                int a = top ? l : mb - d->mbw;
                int ar = top ? l : mbx + 1 < d->mbw ? mb - d->mbw + 1 : -1;
#define MV(t, i) ((i) < 0 ? 0 : d->t[i])
                mx = read_mv(d, &r, median3(MV(mvx, l), MV(mvx, a), MV(mvx, ar)), umv);
                my = read_mv(d, &r, median3(MV(mvy, l), MV(mvy, a), MV(mvy, ar)), umv);
#undef MV
                if (mx == 0x7fff || my == 0x7fff) { damaged = 1; break; }
            }
            d->mvx[mb] = (int16_t)mx; d->mvy[mb] = (int16_t)my;
            uint8_t pl[256], pc[2][64];
            if (!intra) predict_mb(d, mbx, mby, mx, my, pl, pc);
            for (int b = 0; b < 6 && !damaged; b++) {
                int c[64];
                memset(c, 0, sizeof(c));
                if (intra) {
                    int dc = (int)get(&r, 8);
                    if (dc == 0 || dc == 128) { damaged = 1; break; }
                    c[0] = (dc == 255 ? 128 : dc) * 8;
                }
                if ((cbp >> (5 - b)) & 1) { if (read_block(d, &r, c, quant, intra)) { damaged = 1; break; } }
                uint8_t *dst; int stride; const uint8_t *pred; int pstride;
                if (b < 4) {
                    stride = d->w;
                    dst = d->cur[0] + (mby * 16 + (b >> 1) * 8) * stride + mbx * 16 + (b & 1) * 8;
                    pred = pl + (b >> 1) * 8 * 16 + (b & 1) * 8; pstride = 16;
                } else {
                    stride = d->w / 2;
                    dst = d->cur[b - 3] + mby * 8 * stride + mbx * 8;
                    pred = pc[b - 4]; pstride = 8;
                }
                if (intra) idct_put(c, dst, stride, NULL, 0);
                else if ((cbp >> (5 - b)) & 1) idct_put(c, dst, stride, pred, pstride);
                else for (int j = 0; j < 8; j++) memcpy(dst + j * stride, pred + j * pstride, 8);
            }
            if (damaged) break;
        }
        if (!damaged) g++;
    }
    if (damaged) {
        if (!d->have_ref && !inter && mb == 0) return HP_H263_NOT_PICTURE;
        skip_mbs(d, mb, d->mbw * d->mbh);
    }
    for (int k = 0; k < 3; k++) { uint8_t *t = d->ref[k]; d->ref[k] = d->cur[k]; d->cur[k] = t; }
    d->have_ref = 1;
    return damaged ? HP_H263_DAMAGED : HP_H263_OK;
}

void hp_h263_size(const HpH263 *d, int *w, int *h) { *w = d->have_ref ? d->w : 0; *h = d->have_ref ? d->h : 0; }
const uint8_t *hp_h263_plane(const HpH263 *d, int k) { return d->have_ref ? d->ref[k] : NULL; }

/* Same fixed-point BT.601 studio-range formula as VideoLink.yuvToArgb (the platform decoder path): keep them equal. */
void hp_h263_argb(const HpH263 *d, uint32_t *out)
{
    if (!d->have_ref) return;
    int w = d->w, h = d->h, cw = w / 2;
    for (int j = 0; j < h; j++) {
        const uint8_t *y = d->ref[0] + j * w, *u = d->ref[1] + (j >> 1) * cw, *v = d->ref[2] + (j >> 1) * cw;
        for (int i = 0; i < w; i++) {
            int yy = (y[i] - 16 < 0 ? 0 : y[i] - 16) * 1192;
            int uu = u[i >> 1] - 128, vv = v[i >> 1] - 128;
            int rr = (yy + 1634 * vv) >> 10, gg = (yy - 833 * vv - 400 * uu) >> 10, bb = (yy + 2066 * uu) >> 10;
            out[j * w + i] = 0xFF000000u | ((uint32_t)clip8(rr) << 16) | ((uint32_t)clip8(gg) << 8) | clip8(bb);
        }
    }
}
