/* Text from the complex server's pages: EUC-KR (CP949) -> UTF-8, cleaned for pad lines, cut into pieces.
 * The table is generated at build time (scripts/gen-euckr.py, Python's cp949 codec; 47,880 bytes). */
#ifndef EV_EUCKR_H
#define EV_EUCKR_H
#include "../common/buf.h"
#include <stddef.h>

/* append the UTF-8 of in[0..n); a byte sequence that is no character becomes '?' */
void euckr_to_utf8(const unsigned char *in, size_t n, struct buf *out);
/* in place: '|' and every control character (C0, DEL, U+0080..U+009F, U+2028, U+2029) -> space, runs of white space
 * collapsed to one space, trimmed; returns the new length */
size_t text_clean(char *s);
/* the next piece of s (from *pos) of at most max bytes, cut on a character boundary; 0 = nothing left */
size_t utf8_piece(const char *s, size_t len, size_t *pos, size_t max);

#endif
