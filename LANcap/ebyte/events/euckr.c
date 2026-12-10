/* EUC-KR -> UTF-8 and the cleaning of page text for pad lines (see euckr.h). */
#include "euckr.h"
#include "euckr_table.h"   /* generated: scripts/gen-euckr.py */
#include <string.h>

static void put_utf8(struct buf *o, unsigned u)
{
	if (u < 0x80) {
		buf_addc(o, (unsigned char)u);
	} else if (u < 0x800) {
		buf_addc(o, (unsigned char)(0xc0 | u >> 6));
		buf_addc(o, (unsigned char)(0x80 | (u & 0x3f)));
	} else {
		buf_addc(o, (unsigned char)(0xe0 | u >> 12));
		buf_addc(o, (unsigned char)(0x80 | ((u >> 6) & 0x3f)));
		buf_addc(o, (unsigned char)(0x80 | (u & 0x3f)));
	}
}

void euckr_to_utf8(const unsigned char *in, size_t n, struct buf *out)
{
	size_t i = 0;
	while (i < n) {
		unsigned char c = in[i];
		if (c < 0x80) {
			buf_addc(out, c);
			i++;
			continue;
		}
		if (c >= EUCKR_LEAD0 && c <= EUCKR_LEAD1 && i + 1 < n && in[i + 1] >= EUCKR_TRAIL0 && in[i + 1] <= EUCKR_TRAIL1) {
			unsigned u = EUCKR_TAB[(c - EUCKR_LEAD0) * (EUCKR_TRAIL1 - EUCKR_TRAIL0 + 1) + (in[i + 1] - EUCKR_TRAIL0)];
			if (u) {
				put_utf8(out, u);
				i += 2;
				continue;
			}
		}
		buf_addc(out, '?');   /* not a character: one byte is skipped (the next may start one) */
		i++;
	}
}

/* length of the UTF-8 character at s (1 for a byte that does not start a valid one), its code point */
static size_t u8len(const unsigned char *s, size_t left, unsigned *cp)
{
	unsigned char c = s[0];
	if (c < 0x80) {
		*cp = c;
		return 1;
	}
	size_t n = c >= 0xf0 && c < 0xf8 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 0;
	if (!n || n > left) {
		*cp = 0xfffd;
		return 1;
	}
	unsigned v = c & (0x7f >> n);
	for (size_t i = 1; i < n; i++) {
		if ((s[i] & 0xc0) != 0x80) {
			*cp = 0xfffd;
			return 1;
		}
		v = v << 6 | (s[i] & 0x3f);
	}
	*cp = v;
	return n;
}

size_t text_clean(char *s)
{
	unsigned char *r = (unsigned char *)s, *w = (unsigned char *)s;
	size_t left = strlen(s);
	int sp = 1;   /* at the start: leading white space goes */
	while (left) {
		unsigned cp;
		size_t n = u8len(r, left, &cp);
		int blank = cp == '|' || cp < 0x20 || cp == ' ' || cp == 0x7f || (cp >= 0x80 && cp <= 0x9f) || cp == 0x2028 ||
			    cp == 0x2029 || cp == 0xa0 || cp == 0x3000;
		if (blank) {
			if (!sp)
				*w++ = ' ';
			sp = 1;
		} else if (cp == 0xfffd && n == 1) {   /* a broken byte: '?' (never half a character on a line) */
			*w++ = '?';
			sp = 0;
		} else {
			memmove(w, r, n);
			w += n;
			sp = 0;
		}
		r += n;
		left -= n;
	}
	if (w > (unsigned char *)s && w[-1] == ' ')
		w--;
	*w = 0;
	return (size_t)(w - (unsigned char *)s);
}

size_t utf8_piece(const char *s, size_t len, size_t *pos, size_t max)
{
	const unsigned char *u = (const unsigned char *)s;
	size_t p = *pos, e = p;
	while (e < len) {
		unsigned cp;
		size_t n = u8len(u + e, len - e, &cp);
		if (e + n - p > max)
			break;
		e += n;
	}
	*pos = e;
	return e - p;
}
