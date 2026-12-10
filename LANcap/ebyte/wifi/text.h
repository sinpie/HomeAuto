/* text.h: byte buffers and small text helpers for lancap-wifi (byte strings, as Perl sees them). */
#ifndef LW_TEXT_H
#define LW_TEXT_H

#include <stddef.h>

struct buf {          /* always NUL-terminated after the first add (p may hold NUL bytes before len) */
	char *p;
	size_t len, cap;
};

void *xmalloc(size_t n);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xmemdup(const char *s, size_t n);      /* n bytes + NUL */

void buf_add(struct buf *b, const void *s, size_t n);
void buf_adds(struct buf *b, const char *s);
void buf_addc(struct buf *b, char c);
void buf_clear(struct buf *b);
void buf_free(struct buf *b);
const char *buf_str(struct buf *b);          /* "" for an empty, never-used buffer */

int bytes_eq(const char *a, size_t an, const char *b, size_t bn);
int is_word(unsigned char c);                /* Perl \w (ASCII) */
int is_space(unsigned char c);               /* Perl \s (ASCII: space \t \n \v \f \r) */
int is_hex(unsigned char c);

void hex_encode(const char *s, size_t n, struct buf *out);   /* unpack('H*'): lowercase */
void hex_decode(const char *h, size_t n, struct buf *out);   /* pack('H*') of valid hex digits */

/* Perl's "$" without /m: at the end of the string or before a final "\n". */
int at_eol(const char *s, size_t len, size_t pos);

/* Lines as Perl's split /\n/ gives them (no "\n"); *pos starts at 0. Returns 0 at the end. */
int next_line(const char *s, size_t len, size_t *pos, const char **line, size_t *llen);

#endif
