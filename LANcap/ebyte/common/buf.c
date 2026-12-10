#define _POSIX_C_SOURCE 200809L
#include "buf.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void reserve(struct buf *b, size_t n)
{
	if (b->off + b->len + n + 1 <= b->cap)
		return;
	if (b->off) {   /* consumed space at the front first */
		memmove(b->p, b->p + b->off, b->len);
		b->off = 0;
		if (b->len + n + 1 <= b->cap)
			return;
	}
	size_t c = b->cap ? b->cap : 64;
	while (c < b->len + n + 1)
		c *= 2;
	unsigned char *q = realloc(b->p, c);
	if (!q)
		abort();
	b->p = q;
	b->cap = c;
}

void buf_add(struct buf *b, const void *d, size_t n)
{
	if (!n)
		return;
	reserve(b, n);
	memcpy(b->p + b->off + b->len, d, n);
	b->len += n;
}

unsigned char *buf_grow(struct buf *b, size_t n)
{
	reserve(b, n);
	b->len += n;
	return b->p + b->off + b->len - n;
}

void buf_adds(struct buf *b, const char *s)
{
	buf_add(b, s, strlen(s));
}

void buf_addc(struct buf *b, unsigned char c)
{
	buf_add(b, &c, 1);
}

void buf_addf(struct buf *b, const char *fmt, ...)
{
	va_list ap;
	char st[512];
	va_start(ap, fmt);
	int n = vsnprintf(st, sizeof st, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if ((size_t)n < sizeof st) {
		buf_add(b, st, (size_t)n);
		return;
	}
	reserve(b, (size_t)n);
	va_start(ap, fmt);
	vsnprintf((char *)b->p + b->off + b->len, (size_t)n + 1, fmt, ap);
	va_end(ap);
	b->len += (size_t)n;
}

void buf_drop(struct buf *b, size_t n)
{
	if (n >= b->len) {
		b->off = b->len = 0;
		return;
	}
	b->off += n;
	b->len -= n;
}

void buf_clear(struct buf *b)
{
	b->off = b->len = 0;
}

void buf_free(struct buf *b)
{
	free(b->p);
	b->p = NULL;
	b->off = b->len = b->cap = 0;
}

char *buf_cstr(struct buf *b)
{
	reserve(b, 0);
	b->p[b->off + b->len] = 0;
	return (char *)b->p + b->off;
}

void hex_enc(const void *d, size_t n, char *out)
{
	static const char x[] = "0123456789abcdef";
	const unsigned char *p = d;
	size_t i;
	for (i = 0; i < n; i++) {
		out[2 * i] = x[p[i] >> 4];
		out[2 * i + 1] = x[p[i] & 15];
	}
	out[2 * n] = 0;
}

static int hv(int c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

int is_hex(const char *s, size_t n)
{
	size_t i;
	for (i = 0; i < n; i++)
		if (hv((unsigned char)s[i]) < 0)
			return 0;
	return 1;
}

long hex_dec(const char *s, size_t sl, unsigned char *out)
{
	size_t i;
	if (sl % 2)
		return -1;
	for (i = 0; i < sl / 2; i++) {
		int a = hv((unsigned char)s[2 * i]), b = hv((unsigned char)s[2 * i + 1]);
		if (a < 0 || b < 0)
			return -1;
		out[i] = (unsigned char)(a << 4 | b);
	}
	return (long)(sl / 2);
}

void put32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)(v >> 24);
	p[1] = (unsigned char)(v >> 16);
	p[2] = (unsigned char)(v >> 8);
	p[3] = (unsigned char)v;
}

uint32_t get32(const unsigned char *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

uint16_t get16(const unsigned char *p)
{
	return (uint16_t)(p[0] << 8 | p[1]);
}

void put16(unsigned char *p, uint16_t v)
{
	p[0] = (unsigned char)(v >> 8);
	p[1] = (unsigned char)v;
}

void scopy(char *dst, size_t size, const char *src)
{
	size_t n = strlen(src);
	if (n >= size)
		n = size - 1;
	memcpy(dst, src, n);
	dst[n] = 0;
}
