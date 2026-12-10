/* TCP byte stream in sequence order (see tstream.h). */
#include "tstream.h"
#include <stdlib.h>
#include <string.h>

static int32_t sdiff(uint32_t a, uint32_t b) { return (int32_t)(a - b); }

static void pend_del(struct tstream *s, int i)
{
	s->pbytes -= s->pend[i].len;
	free(s->pend[i].d);
	memmove(s->pend + i, s->pend + i + 1, sizeof *s->pend * (size_t)(s->npend - i - 1));
	s->npend--;
}

static void pend_add(struct tstream *s, uint32_t seq, const unsigned char *p, int len)
{
	for (int i = 0; i < s->npend; i++)
		if (s->pend[i].seq == seq && s->pend[i].len >= (unsigned)len)
			return;   /* a repeat of a kept one */
	while (s->npend && (s->npend >= TS_MAXSEG || s->pbytes + (size_t)len > TS_MAXBYTES))
		pend_del(s, 0);   /* the oldest kept one goes */
	if ((size_t)len > TS_MAXBYTES)
		return;
	struct tseg *g = &s->pend[s->npend];
	g->d = malloc((size_t)len);
	if (!g->d)
		abort();
	memcpy(g->d, p, (size_t)len);
	g->seq = seq;
	g->len = (unsigned)len;
	s->npend++;
	s->pbytes += (size_t)len;
}

/* bytes of [seq, seq+len) at or after next go to out */
static void take(struct tstream *s, uint32_t seq, const unsigned char *p, int len, struct buf *out)
{
	int32_t d = sdiff(s->next, seq);   /* bytes at the front already read */
	if (d < 0 || d >= len)
		return;
	buf_add(out, p + d, (size_t)(len - d));
	s->next = seq + (uint32_t)len;
}

static void drain(struct tstream *s, struct buf *out)
{
	for (;;) {
		int i, f = -1;
		for (i = 0; i < s->npend; i++)
			if (sdiff(s->pend[i].seq, s->next) <= 0) {
				f = i;
				break;
			}
		if (f < 0)
			return;
		take(s, s->pend[f].seq, s->pend[f].d, (int)s->pend[f].len, out);
		pend_del(s, f);
	}
}

/* no start known: the earliest kept segment that may start the stream */
static void anchor_from_pending(struct tstream *s, ts_start_fn can_start, struct buf *out)
{
	int i, b = -1;
	for (i = 0; i < s->npend; i++)
		if ((!can_start || can_start(s->pend[i].d, (int)s->pend[i].len)) &&
		    (b < 0 || sdiff(s->pend[i].seq, s->pend[b].seq) < 0))
			b = i;
	if (b < 0)
		return;
	s->anchored = 1;
	s->next = s->pend[b].seq;
	drain(s, out);
}

void ts_syn(struct tstream *s, uint32_t isn)
{
	while (s->npend)
		pend_del(s, 0);
	s->anchored = 1;
	s->next = isn + 1;
}

int ts_push(struct tstream *s, uint32_t seq, const unsigned char *p, int len, ts_start_fn can_start, struct buf *out)
{
	size_t n0 = out->len;
	if (len <= 0)
		return 0;
	if (!s->anchored) {
		if (!can_start || can_start(p, len)) {
			s->anchored = 1;
			s->next = seq;
		} else {
			pend_add(s, seq, p, len);
			return 0;
		}
	}
	int32_t d = sdiff(seq, s->next);
	if (d > TS_WINDOW)
		return 0;   /* far ahead: not this stream's bytes */
	if (d > 0) {   /* early: kept until the gap fills */
		if (s->npend >= TS_MAXSEG || s->pbytes + (size_t)len > TS_MAXBYTES) {
			/* the gap never filled (bytes lost to the capture): start again at a kept segment that may start it */
			buf_clear(out);
			s->anchored = 0;
			pend_add(s, seq, p, len);
			anchor_from_pending(s, can_start, out);
			return -1;
		}
		pend_add(s, seq, p, len);
		return 0;
	}
	take(s, seq, p, len, out);
	drain(s, out);
	return (int)(out->len - n0);
}

void ts_free(struct tstream *s)
{
	while (s->npend)
		pend_del(s, 0);
	s->anchored = 0;
}
