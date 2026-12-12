/* lancap-relay: broker links (TCP ended on both sides, see main.c): the connection table and its segments */
#include "state.h"
#include <stddef.h>
#include <sys/mman.h>
#include <unistd.h>
#include "tcp.h"
#include "take.h"
#include "elev.h"
#include "cctv.h"
#include "ep.h"
#include "ctl.h"

static const char *mode_name(int m)
{
	return m == M_THROUGH ? "through" : m == M_ELEV ? "elevator" : m == M_ELEV_CACHED ? "elevator (cached)" : m == M_CCTV ? "cctv" : "cctv (answered)";
}

void flow_log(struct flow *fl, const char *what)
{
	char a[16], b[16];
	ip_str(fl->cip, a);
	ip_str(fl->rip, b);
	logm("link %s:%u > %s:%u (%s): %s", a, fl->cport, b, fl->rport, mode_name(fl->mode), what);
}

void call_key(struct flow *fl, char *k)
{
	char a[16];
	ip_str(fl->cip, a);
	snprintf(k, 32, "%s:%u", a, fl->cport);
}

void flow_finish(struct flow *fl)
{
	if (!fl->done) {
		fl->done = 1;
		fl->done_at = now();
		fl->c.rto_at = fl->r.rto_at = 0;
		cctv_flow_free(fl);
		if (fl->cx)
			ep_finish(fl);
		if (fl->call && fl->take) {
			char k[32];
			call_key(fl, k);
			if (fl->take == T_PENDING)
				ctl_event("TAKEFAIL %s over", k);
			else
				ctl_event("END %s %s", k, rs.finish_why);
			if (fl->take == T_TAKEN && rs.media_ip == fl->cip)
				rs.media_ip = 0;
		}
	}
	rs.finish_why = "closed";
}

void flow_abort(struct flow *fl, const char *why)
{
	if (fl->done)
		return;
	rst_leg(&fl->c);
	if (fl->r_open)
		rst_leg(&fl->r);
	cnt.n_abort++;
	flow_log(fl, why);
	rs.finish_why = "aborted";
	flow_finish(fl);
}

static int leg_closed(struct leg *l) { return l->fin_rcvd && l->fin_sent && l->fin_acked; }

static void check_done(struct flow *fl)
{
	if (fl->done)
		return;
	/* a taken call: the released wallpad may stay half-closed; its side is over once our RELEASE + FIN were acknowledged */
	int r_over = fl->take == T_TAKEN || fl->own_c ? fl->r_dead || (fl->r.fin_sent && fl->r.fin_acked) || leg_closed(&fl->r)
	                                               : leg_closed(&fl->r);
	if (leg_closed(&fl->c) && (!fl->r_open || r_over))
		flow_finish(fl);
}

/* a segment from the peer of leg l */
void on_seg(struct flow *fl, struct leg *l, uint8_t flags, uint32_t seq, uint32_t ack, uint16_t win,
                   const unsigned char *d, size_t n, int mss)
{
	struct leg *o = other(fl, l);
	fl->last = now();
	if (fl->done) {   /* late retransmissions: acknowledge, nothing else */
		/* the peer's own FIN after we finished (the wallpad closes its end of a car notice about 9 s after ours):
		 * take it, so the acknowledgement covers it and it is not sent again */
		if ((flags & (F_FIN | F_RST)) == F_FIN && l->syn_rcvd && !l->fin_rcvd && seq + (uint32_t)n == l->rcv_nxt) {
			l->rcv_nxt++;
			l->fin_rcvd = 1;
		}
		if ((flags & (F_FIN | F_RST)) == F_FIN || n)
			send_ack(fl, l);
		return;
	}
	if (flags & F_RST) {
		if (!l->syn_rcvd || (seq_le(l->rcv_nxt, seq) && seq_lt(seq, l->rcv_nxt + 65536))) {
			if ((fl->take == T_TAKEN || fl->own_c) && l == &fl->r) {   /* the wallpad's side is over, the rest goes on */
				fl->r_dead = 1;
				l->fin_rcvd = l->fin_sent = l->fin_acked = 1;
				l->rto_at = 0;
				l->len = 0;
				check_done(fl);
				return;
			}
			if (fl->take == T_TAKEN)
				rs.finish_why = "caller reset";
			else if (l == &fl->r || fl->r_open)
				rst_leg(o);
			flow_log(fl, l == &fl->c ? "RST from the connecting side" : "RST from the other side");
			flow_finish(fl);
		}
		return;
	}
	if (flags & F_SYN) {
		if (!(flags & F_ACK)) {   /* the connecting side again: our SYN+ACK went missing */
			if (l == &fl->c && l->synsent)
				send_syn(fl, l);
			return;
		}
		/* SYN+ACK: the answer to our SYN */
		if (!l->synsent || l->synack || ack != l->iss + 1)
			return;
		if (!l->syn_rcvd) {
			l->syn_rcvd = 1;
			l->irs = seq;
			l->rcv_nxt = seq + 1;
			l->mss = mss ? (uint16_t)(mss < MSS_MAX ? (mss < 128 ? 128 : mss) : MSS_MAX) : 536;
		}
		l->peer_win = win;
		if (!l->syn_acked) {
			l->syn_acked = 1;
			l->snd_una = ack;
		}
		arm(l);
		send_ack(fl, l);
		if (fl->mode == M_THROUGH && l == &fl->r && !fl->c.synsent)   /* the wallpad accepted: now the server */
			open_leg(fl, &fl->c, seq, 1);   /* the same initial sequence number on both sides */
		output(fl, l);
		return;
	}
	if (!(flags & F_ACK))
		return;
	/* acknowledgement */
	if (l->synsent && seq_lt(l->snd_una, ack) && seq_le(ack, l->snd_nxt)) {
		if (!l->syn_acked)
			l->syn_acked = 1;
		if (seq_lt(l->bseq, ack)) {
			uint32_t k = ack - l->bseq;
			if (k > l->len)
				k = (uint32_t)l->len;
			if (k) {
				memmove(l->buf, l->buf + k, l->len - k);
				l->len -= k;
				l->bseq += k;
			}
		}
		if (l->fin_sent && ack == l->snd_nxt)
			l->fin_acked = 1;
		l->snd_una = ack;
		l->rto_at = 0;
		l->tries = 0;
		arm(l);
		if (l == &fl->c && fl->nacks) {   /* lancap-events' bytes the caller acknowledged */
			char k[32];
			call_key(fl, k);
			int j = 0;
			for (int i = 0; i < fl->nacks; i++) {
				if (seq_le(fl->acks[i].end, ack))
					ctl_event("ACK %s %d", k, fl->acks[i].id);
				else
					fl->acks[j++] = fl->acks[i];
			}
			fl->nacks = j;
		}
		/* room again in this leg's buffer: the other peer may send more */
		if (o->syn_rcvd && o->adv < BUFSZ / 2 && window_for(fl, o) >= BUFSZ / 2)
			send_ack(fl, o);
	}
	if (l->syn_acked)
		l->peer_win = win;
	if (!l->syn_rcvd)
		return;
	int need_ack = 0;
	if (n && l->fin_rcvd)   /* data past the peer's own FIN: acknowledged, never copied (review 2026-12-11) */
		n = 0, need_ack = 1;
	if (n) {
		need_ack = 1;
		uint32_t skip = l->rcv_nxt - seq;   /* bytes we have already */
		if (seq_le(seq, l->rcv_nxt) && skip < n) {
			size_t take = n - skip, room = BUFSZ - o->len;
			/* no copy: after a takeover (the caller's bytes are lancap-events' business, it reads them on the apartment
			 * port; the released wallpad's go nowhere); on an accepted link, the wallpad's bytes (the caller expects
			 * nothing from it) and the caller's once the wallpad's side is over. All are acknowledged. */
			int nocopy = fl->take == T_TAKEN || fl->cx || (fl->own_c && (l == &fl->r || fl->r_dead));
			int ep = fl->cx;   /* the broker is the call's endpoint: the bytes are its messages */
			if (nocopy) {
				room = take;
			} else if (fl->take == T_PENDING) {
				/* up to the end of the current message only; then this side waits (not acknowledged) */
				size_t e = tp_to_end(l, d + skip, take);
				if (take > e)
					take = e;
			}
			if (take > room) {
				take = room;
				cnt.n_full++;
			}
			if (!nocopy) {
				memcpy(o->buf + o->len, d + skip, take);
				o->len += take;
				if (fl->call)
					tp_feed(l, d + skip, take);
			}
			l->rcv_nxt += (uint32_t)take;
			if (take < n - skip)
				flags &= (uint8_t)~F_FIN;   /* its FIN comes after bytes we did not take */
			if (ep)
				ep_bytes(fl, l, d + skip, take);
		}
	}
	if ((flags & F_FIN) && seq + (uint32_t)n == l->rcv_nxt && !l->fin_rcvd) {
		l->fin_rcvd = 1;
		l->rcv_nxt++;
		need_ack = 1;
		if (fl->cx)
			ep_fin(fl, l);
		else if (fl->take == T_TAKEN) {   /* lancap-events closes the caller's side itself (SEND ... 1) */
			if (l == &fl->c) {
				char k[32];
				call_key(fl, k);
				ctl_event("FIN %s", k);
				fl->cfin_at = now();
				if (rs.media_ip == fl->cip)
					rs.media_ip = 0;   /* the call is ending: nothing more to hold back */
			}
		} else if (fl->own_c) {      /* the caller closes: the broker (as the wallpad) closes too, and tells the wallpad */
			if (l == &fl->c) {
				fl->c.fin_pending = 1;
				if (!fl->r_dead)
					fl->r.fin_pending = 1;
			}
		} else if (fl->mode == M_ELEV_CACHED || fl->mode == M_CCTV_CACHED) {
			if (!fl->src)
				fl->c.fin_pending = 1;     /* the broker answered as the server: it closes too (after the whole picture) */
		}
		else
			o->fin_pending = 1;
	} else if ((flags & F_FIN) && l->fin_rcvd)
		need_ack = 1;
	if (need_ack)
		send_ack(fl, l);
	if (fl->take == T_PENDING)
		take_try(fl);
	if (fl->mode == M_ELEV && !fl->r_open && l == &fl->c)
		elev_decide(fl);
	if (fl->mode == M_CCTV && !fl->r_open && l == &fl->c)
		cctv_decide(fl);
	if (fl->mode != M_ELEV_CACHED && fl->mode != M_CCTV_CACHED && ((fl->mode != M_ELEV && fl->mode != M_CCTV) || fl->r_open))
		output(fl, o);
	output(fl, l);
	check_done(fl);
}

void leg_hdr(struct leg *l, int port, const unsigned char *dmac, const unsigned char *smac, uint32_t sip, uint32_t dip,
                    uint16_t sport, uint16_t dport, unsigned char ttl, int df, uint16_t ipid)
{
	l->port = port;
	memcpy(l->dmac, dmac, 6);
	memcpy(l->smac, smac, 6);
	l->sip = sip; l->dip = dip;
	l->sport = sport; l->dport = dport;
	l->ttl = ttl; l->df = df; l->ipid = ipid;
}

struct flow *flow_find(uint32_t sip, uint16_t sp, uint32_t dip, uint16_t dpt, struct leg **lp)
{
	for (int i = 0; i < MAXFLOW; i++) {
		struct flow *fl = &flows[i];
		if (!fl->used)
			continue;
		if (fl->cip == sip && fl->cport == sp && fl->rip == dip && fl->rport == dpt) {
			*lp = &fl->c;
			return fl;
		}
		if (fl->rip == sip && fl->rport == sp && fl->cip == dip && fl->cport == dpt) {
			*lp = &fl->r;
			return fl;
		}
	}
	return NULL;
}

/* Connections the broker ended and forgot: a late segment of one (the wallpad's FIN after more than WP_LINGER, a server
 * retransmission) is not passed on, the broker was its end on both sides. Only these: a connection that went through
 * before the broker links came on (nothing learned yet) is not the broker's and keeps going through. */
#define ENDED_N 32
#define ENDED_SEC 300.0
static struct { uint32_t cip, rip; uint16_t cport, rport; double at; } ended[ENDED_N];
static int ended_i;
static void ended_add(const struct flow *fl)
{
	if (fl->mode != M_THROUGH)
		return;
	ended[ended_i].cip = fl->cip; ended[ended_i].rip = fl->rip;
	ended[ended_i].cport = fl->cport; ended[ended_i].rport = fl->rport;
	ended[ended_i].at = now();
	ended_i = (ended_i + 1) % ENDED_N;
}
int ended_recently(uint32_t sip, uint16_t sp, uint32_t dip, uint16_t dpt)
{
	double t = now();
	for (int i = 0; i < ENDED_N; i++) {
		if (!ended[i].at || t - ended[i].at > ENDED_SEC)
			continue;
		if ((ended[i].cip == sip && ended[i].cport == sp && ended[i].rip == dip && ended[i].rport == dpt) ||
		    (ended[i].cip == dip && ended[i].cport == dpt && ended[i].rip == sip && ended[i].rport == sp))
			return 1;
	}
	return 0;
}

/* Memory: the two 16 KB buffers of a slot are given back to the kernel when the slot ends, and a new slot clears everything
 * but them (their bytes are never read before written). So only buffers in use stay resident, not every slot ever used
 * (2026-12-12: 64 slots x 2 x 16 KB = 2.3 MB resident after the wallpad's CCTV, one connection per picture). */
static void buf_give_back(unsigned char *b, size_t n)
{
	uintptr_t pg = (uintptr_t)sysconf(_SC_PAGESIZE), s = ((uintptr_t)b + pg - 1) & ~(pg - 1), e = ((uintptr_t)b + n) & ~(pg - 1);
	if (e > s)
		madvise((void *)s, e - s, MADV_DONTNEED);   /* the contents do not matter: zero (or old) bytes come back */
}

void flow_release(struct flow *fl)
{
	fl->used = 0;
	buf_give_back(fl->c.buf, sizeof fl->c.buf);
	buf_give_back(fl->r.buf, sizeof fl->r.buf);
}

void flow_clear(struct flow *fl)
{
	unsigned char *p = (unsigned char *)fl, *cb = fl->c.buf, *rb = fl->r.buf, *end = p + sizeof *fl;
	memset(p, 0, (size_t)(cb - p));
	memset(cb + BUFSZ, 0, (size_t)(rb - (cb + BUFSZ)));
	memset(rb + BUFSZ, 0, (size_t)(end - (rb + BUFSZ)));
}

struct flow *flow_new(void)
{
	struct flow *best = NULL;
	for (int i = 0; i < MAXFLOW; i++)
		if (!flows[i].used)
			return &flows[i];
	for (int i = 0; i < MAXFLOW; i++)   /* full: the oldest finished one, else the longest idle (not a lobby call) */
		if (flows[i].done && (!best || flows[i].done_at < best->done_at))
			best = &flows[i];
	for (int pass = 0; !best && pass < 2; pass++)
		for (int i = 0; i < MAXFLOW; i++)
			if ((pass || !flows[i].cx) && (!best || flows[i].last < best->last))
				best = &flows[i];
	if (best->done)
		ended_add(best);   /* its late segments are still the broker's to drop */
	else
		flow_abort(best, "dropped: too many connections");
	return best;
}

void broker_tick(void)
{
	double t = now();
	for (int i = 0; i < MAXFLOW; i++) {
		struct flow *fl = &flows[i];
		if (!fl->used)
			continue;
		if (fl->done) {
			struct leg *w = fl->mode == M_THROUGH ? &fl->r : &fl->c;   /* the wallpad's side */
			int wp_open = fl->r_open && w->syn_rcvd && !w->fin_rcvd && !fl->r_dead;
			if (t - fl->done_at > (wp_open ? WP_LINGER : LINGER)) {
				ended_add(fl);
				flow_release(fl);
			}
			continue;
		}
		if (t - fl->last > IDLE_MAX) {
			flow_abort(fl, "idle too long");
			continue;
		}
		if (fl->mode == M_ELEV && !fl->r_open)
			elev_decide(fl);
		if (fl->mode == M_CCTV && !fl->r_open)
			cctv_decide(fl);
		if (fl->take == T_TAKEN && fl->c.fin_rcvd && !fl->c.fin_pending && t - fl->cfin_at > 3) {
			fl->c.fin_pending = 1;   /* the caller closed and lancap-events did not: close our side too */
			output(fl, &fl->c);
		}
		if (fl->take == T_PENDING && t > fl->take_until) {   /* a side stayed in the middle of a message */
			char k[32];
			call_key(fl, k);
			fl->take = 0;
			ctl_event("TAKEFAIL %s busy", k);
			send_ack(fl, &fl->c);   /* the held-back bytes may come now */
			send_ack(fl, &fl->r);
		}
		for (struct leg *l = &fl->c; l; l = l == &fl->c ? &fl->r : NULL) {
			if (!l->synsent || !l->rto_at || t < l->rto_at)
				continue;
			/* the peer's window is closed: these are window probes, not lost segments. A peer that is alive but busy
			 * is not reset for it (the idle limit still ends a dead one). */
			if (l->syn_acked && !l->peer_win && l->tries)
				l->tries--;
			if (++l->tries > TRIES_MAX && (fl->take == T_TAKEN || fl->own_c) && l == &fl->r) {   /* the wallpad is silent: */
				fl->r_dead = 1;                                                                  /* its side is over */
				l->fin_rcvd = l->fin_sent = l->fin_acked = 1;
				l->rto_at = 0;
				l->len = 0;
				continue;
			}
			if (l->tries > TRIES_MAX) {
				flow_abort(fl, l == &fl->c ? "no answer from the connecting side" : "no answer from the other side");
				break;
			}
			l->rto = l->rto * 2 > RTO_MAX ? RTO_MAX : l->rto * 2;
			l->rto_at = t + l->rto;
			if (!l->syn_acked) {
				send_syn(fl, l);
				continue;
			}
			/* go back to the first unacknowledged byte */
			l->snd_nxt = l->snd_una;
			if (seq_lt(l->snd_nxt, l->bseq))
				l->snd_nxt = l->bseq;
			l->fin_sent = 0;   /* sent again by output() after the data */
			output(fl, l);
		}
		check_done(fl);
	}
	ep_tick();
}
