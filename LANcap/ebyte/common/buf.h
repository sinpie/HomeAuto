/* Growable byte buffer (queue: appended at the end, consumed from the front) and small string/hex helpers. */
#ifndef LC_BUF_H
#define LC_BUF_H
#include <stddef.h>
#include <stdint.h>

struct buf {
	unsigned char *p;
	size_t off, len, cap;   /* data is p[off .. off+len) */
};

#define BUF_D(b) ((b)->p + (b)->off)
void buf_add(struct buf *b, const void *d, size_t n);
void buf_adds(struct buf *b, const char *s);
void buf_addf(struct buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void buf_addc(struct buf *b, unsigned char c);
unsigned char *buf_grow(struct buf *b, size_t n);   /* n more bytes at the end (not set), their address */
void buf_drop(struct buf *b, size_t n);     /* consume n bytes from the front */
void buf_clear(struct buf *b);              /* empty, memory kept */
void buf_free(struct buf *b);               /* empty, memory given back */
char *buf_cstr(struct buf *b);              /* NUL-terminated view (the NUL is not counted in len) */

/* hex: lower case, out gets 2n chars + NUL */
void hex_enc(const void *d, size_t n, char *out);
/* strict: even length, [0-9a-fA-F] only; returns the byte count or -1 */
long hex_dec(const char *s, size_t sl, unsigned char *out);
int is_hex(const char *s, size_t n);
void put32(unsigned char *p, uint32_t v);
uint32_t get32(const unsigned char *p);
uint16_t get16(const unsigned char *p);
void put16(unsigned char *p, uint16_t v);

/* copy with truncation, always NUL-terminated */
void scopy(char *dst, size_t size, const char *src);

#endif
