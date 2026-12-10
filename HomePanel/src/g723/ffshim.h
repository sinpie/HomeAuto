/*
 * Stand-ins for the few parts of FFmpeg's libavutil/libavcodec that FFmpeg's G.723.1 code (g723_1*.c, LGPL 2.1, see
 * COPYING.LGPLv2.1) uses, so those files build here almost unchanged. Each helper does what the FFmpeg function of
 * the same name does (FFmpeg 7.1: libavutil/common.h, intmath.h, mem.h, libavcodec/mathops.h, celp_math.c,
 * acelp_vectors.c, celp_filters.c, get_bits.h and put_bits.h with the little-endian bit order G.723.1 uses).
 * This file is part of the HomePanel app's G.723.1 codec and is under the LGPL 2.1 like the code it serves.
 */
#ifndef HOMEPANEL_FFSHIM_H
#define HOMEPANEL_FFSHIM_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <limits.h>

#define av_cold
#define av_const
#define av_always_inline inline __attribute__((always_inline))
#define av_assert2(cond) ((void)0)
#define av_log(...) ((void)0)
#define AVERROR(e) (-(e))
#define AVERROR_INVALIDDATA (-1094995529)

#define FFABS(a) ((a) >= 0 ? (a) : (-(a)))
/* HomePanel: |a| of a 32-bit int with INT_MIN counted as INT_MAX. FFmpeg's encoder takes FFABS of 32-bit values
 * that clipped full-scale input can make INT_MIN (undefined behaviour); used there instead. */
static inline int hp_abs32(int a) { return a == INT_MIN ? INT_MAX : FFABS(a); }
#define FFMAX(a, b) ((a) > (b) ? (a) : (b))
#define FFMIN(a, b) ((a) > (b) ? (b) : (a))
#define FFSWAP(type, a, b) do { type SWAP_tmp = b; b = a; a = SWAP_tmp; } while (0)
#define FASTDIV(a, b) ((uint32_t)(a) / (b))
#define MUL16(ra, rb) ((ra) * (rb))

typedef struct AVClass AVClass;

static inline av_const int16_t av_clip_int16(int a)
{
    if ((a + 0x8000U) & ~0xFFFF) return (a >> 31) ^ 0x7FFF;
    return (int16_t)a;
}
static inline av_const int32_t av_clipl_int32(int64_t a)
{
    if ((a + 0x80000000u) & ~UINT64_C(0xFFFFFFFF)) return (int32_t)((a >> 63) ^ 0x7FFFFFFF);
    return (int32_t)a;
}
static inline av_const int av_clip(int a, int amin, int amax)
{
    if (a < amin) return amin;
    if (a > amax) return amax;
    return a;
}
static inline av_const unsigned av_clip_uintp2(int a, int p)
{
    if (a & ~((1u << p) - 1)) return (~a) >> 31 & ((1u << p) - 1);
    return a;
}
static inline int av_sat_add32(int a, int b) { return av_clipl_int32((int64_t)a + b); }
static inline int av_sat_dadd32(int a, int b) { return av_sat_add32(a, av_sat_add32(b, b)); }
/* floor(log2(v)), 0 for 0 */
static inline av_const int av_log2(unsigned v) { return v ? 31 - __builtin_clz(v) : 0; }
static inline av_const int av_log2_16bit(unsigned v) { return av_log2(v & 0xFFFF); }
/* floor(sqrt(a)), exact (FFmpeg's table version gives the same values) */
static inline av_const unsigned ff_sqrt(unsigned a)
{
    unsigned r = 0, bit = 1u << 30;
    while (bit > a) bit >>= 2;
    while (bit) {
        if (a >= r + bit) { a -= r + bit; r = (r >> 1) + bit; } else r >>= 1;
        bit >>= 2;
    }
    return r;
}
/* Copy cnt bytes to dst from dst - back; when the areas overlap the pattern repeats (like an LZ77 copy). */
static inline void av_memcpy_backptr(uint8_t *dst, int back, int cnt)
{
    const uint8_t *src = dst - back;
    for (int i = 0; i < cnt; i++) dst[i] = src[i];
}

static inline int64_t ff_dot_product(const int16_t *a, const int16_t *b, int length)
{
    int64_t sum = 0;
    for (int i = 0; i < length; i++) sum += MUL16(a[i], b[i]);
    return sum;
}
static inline void ff_acelp_weighted_vector_sum(int16_t *out, const int16_t *in_a, const int16_t *in_b,
                                                int16_t weight_coeff_a, int16_t weight_coeff_b, int16_t rounder,
                                                int shift, int length)
{
    for (int i = 0; i < length; i++)
        out[i] = av_clip_int16((in_a[i] * weight_coeff_a + in_b[i] * weight_coeff_b + rounder) >> shift);
}
static inline int ff_celp_lp_synthesis_filter(int16_t *out, const int16_t *filter_coeffs, const int16_t *in,
                                              int buffer_length, int filter_length, int stop_on_overflow,
                                              int shift, int rounder)
{
    for (int n = 0; n < buffer_length; n++) {
        int sum = rounder, sum1;
        for (int i = 1; i <= filter_length; i++) sum -= (unsigned)(filter_coeffs[i - 1] * out[n - i]);
        sum1 = ((sum >> 12) + in[n]) >> shift;
        sum = av_clip_int16(sum1);
        if (stop_on_overflow && sum != sum1) return 1;
        out[n] = sum;
    }
    return 0;
}

/* Bit reader, least significant bit first (BITSTREAM_READER_LE). Reads past the end give zeros. */
typedef struct GetBitContext { const uint8_t *buf; int size_bits; int index; } GetBitContext;
static inline int init_get_bits8(GetBitContext *s, const uint8_t *buf, int bytes)
{
    if (bytes < 0 || bytes > (1 << 24)) return AVERROR_INVALIDDATA;
    s->buf = buf; s->size_bits = bytes * 8; s->index = 0;
    return 0;
}
static inline unsigned get_bits(GetBitContext *s, int n)
{
    unsigned v = 0;
    for (int i = 0; i < n; i++, s->index++)
        if (s->index < s->size_bits && (s->buf[s->index >> 3] >> (s->index & 7) & 1)) v |= 1u << i;
    return v;
}
static inline unsigned get_bits1(GetBitContext *s) { return get_bits(s, 1); }
static inline void skip_bits1(GetBitContext *s) { s->index++; }

/* Bit writer, least significant bit first (BITSTREAM_WRITER_LE). */
typedef struct PutBitContext { uint8_t *buf; int size_bits; int index; } PutBitContext;
static inline void init_put_bits(PutBitContext *s, uint8_t *buf, int bytes)
{
    s->buf = buf; s->size_bits = bytes * 8; s->index = 0;
    memset(buf, 0, bytes);
}
static inline void put_bits(PutBitContext *s, int n, unsigned value)
{
    for (int i = 0; i < n; i++, s->index++)
        if (s->index < s->size_bits && (value >> i & 1)) s->buf[s->index >> 3] |= 1 << (s->index & 7);
}
static inline void flush_put_bits(PutBitContext *s) { (void)s; }

#endif
