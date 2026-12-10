/* lancap-relay: call takeover by lancap-events between two messages (TPKT framing of the call bytes) */
#include "state.h"
#include "tcp.h"
#include "take.h"
#include "ctl.h"

/* ---- call takeover (lancap-events: a panel answers the lobby call; INTERCOM_RELAY.md §10) ---- */
static void tpk_done(struct tpk *t)   /* a message is complete: INFORMATION (Q.931 type 0x7b)? */
{
	int crl = t->mn >= 2 ? (t->m[1] & 15) : 99;
	if (t->m[0] == 0x08 && crl <= 4 && 2 + crl < t->mn && t->m[2 + crl] == 0x7b)
		t->info++;
}
static void tpk_feed(struct tpk *t, const unsigned char *d, size_t n)
{
	for (size_t i = 0; i < n;) {
		if (t->left) {
			size_t k = n - i < t->left ? n - i : t->left;
			for (size_t j = 0; j < k && t->mn < 8; j++)
				t->m[t->mn++] = d[i + j];
			t->left -= (uint32_t)k;
			i += k;
			if (!t->left)
				tpk_done(t);
			continue;
		}
		t->h[t->hn++] = d[i++];
		if (t->hn == 1 && t->h[0] != 3) {   /* not TPKT: no takeover on this connection */
			t->bad = 1;
			t->hn = 0;
		} else if (t->hn == 4) {
			size_t len = (size_t)(t->h[2] << 8 | t->h[3]);
			if (len < 4)
				t->bad = 1;
			t->left = len >= 4 ? (uint32_t)(len - 4) : 0;
			t->hn = 0;
			t->mn = 0;
		}
	}
}
void tp_feed(struct leg *l, const unsigned char *d, size_t n) { tpk_feed(&l->tp, d, n); }
static int tp_between(struct leg *l) { return !l->tp.left && !l->tp.hn; }
size_t tp_to_end(struct leg *l, const unsigned char *d, size_t n)   /* bytes of d that finish the current message */
{
	struct tpk t = l->tp;   /* a copy of the parser */
	size_t i = 0;
	while (i < n && (t.left || t.hn)) {
		tpk_feed(&t, d + i, 1);
		i++;
	}
	return i;
}

/* lancap-events wants to know when the caller has the bytes queued so far (plus a FIN): told at once if it has */
int take_ack_track(struct flow *fl, int id, int fin)
{
	uint32_t end = fl->c.bseq + (uint32_t)fl->c.len + (fin ? 1 : 0);
	if (seq_le(end, fl->c.snd_una) && !fin) {
		char k[32];
		call_key(fl, k);
		ctl_event("ACK %s %d", k, id);
		return 1;
	}
	if (fl->nacks >= 8)
		return 0;
	fl->acks[fl->nacks].end = end;
	fl->acks[fl->nacks].id = id;
	fl->nacks++;
	return 1;
}

/* both sides between messages: the caller gets lancap-events' bytes (CONNECT), the wallpad its RELEASE + FIN */
void take_try(struct flow *fl)
{
	if (fl->take != T_PENDING)
		return;
	char k[32];
	call_key(fl, k);
	if (fl->c.tp.bad || fl->r.tp.bad || fl->c.fin_rcvd || fl->r.fin_rcvd || !fl->r_open || fl->r.tp.info != fl->take_info) {
		fl->take = 0;
		ctl_event("TAKEFAIL %s %s", k, fl->c.tp.bad || fl->r.tp.bad ? "format" :
		          fl->r.tp.info != fl->take_info ? "wallpad" : "closing");   /* the wallpad answered meanwhile */
		send_ack(fl, &fl->c);   /* the held-back bytes may come now */
		send_ack(fl, &fl->r);
		return;
	}
	if (!tp_between(&fl->c) || !tp_between(&fl->r))
		return;
	if (fl->c.len + fl->take_cn > BUFSZ || fl->r.len + fl->take_wn > BUFSZ) {
		fl->take = 0;
		ctl_event("TAKEFAIL %s full", k);
		send_ack(fl, &fl->c);   /* the held-back bytes may come now (as after the other TAKEFAILs) */
		send_ack(fl, &fl->r);
		return;
	}
	fl->take = T_TAKEN;
	memcpy(fl->c.buf + fl->c.len, fl->take_c, fl->take_cn);
	fl->c.len += fl->take_cn;
	take_ack_track(fl, fl->take_id, 0);
	memcpy(fl->r.buf + fl->r.len, fl->take_w, fl->take_wn);
	fl->r.len += fl->take_wn;
	fl->r.fin_pending = 1;
	rs.media_ip = fl->cip;
	cnt.n_taken++;
	flow_log(fl, "taken over by lancap-events (the wallpad gets the caller's RELEASE)");
	ctl_event("TAKEN %s", k);
	output(fl, &fl->c);
	output(fl, &fl->r);
}
