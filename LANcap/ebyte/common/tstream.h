/* One direction of a TCP connection as seen on the wire, put back in sequence order: segments that come early are
 * kept (bounded) until the gap before them is filled, repeats and overlaps are cut by sequence number.
 * Without the SYN the stream starts at the first segment the caller accepts as the start of a message. */
#ifndef LC_TSTREAM_H
#define LC_TSTREAM_H
#include "buf.h"
#include <stdint.h>

#define TS_MAXSEG 16        /* segments kept ahead of a gap */
#define TS_MAXBYTES 16384   /* bytes kept ahead of a gap */
#define TS_WINDOW 65536     /* a segment further ahead than this is not part of this stream (dropped) */

struct tseg {
	uint32_t seq;
	unsigned len;
	unsigned char *d;
};

struct tstream {
	int anchored;      /* next is known */
	uint32_t next;     /* sequence number of the next byte in order */
	struct tseg pend[TS_MAXSEG];
	int npend;
	size_t pbytes;
};

/* may a segment with these bytes be the start of the stream (no SYN seen)? NULL = any segment */
typedef int (*ts_start_fn)(const unsigned char *p, int len);

void ts_syn(struct tstream *s, uint32_t isn);
/* Appends the bytes now in order to out; returns their count, or -1 when the stream had to start again (a gap that
 * never filled: out was emptied first, then what is in order from the new start was appended). */
int ts_push(struct tstream *s, uint32_t seq, const unsigned char *p, int len, ts_start_fn can_start, struct buf *out);
void ts_free(struct tstream *s);

#endif
