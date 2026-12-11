/* The intercom relay's call life (header of lancap-events "Intercom relay"). Every device rings; the FIRST to answer
 * gets the call. A panel that answers first makes LANcap take that one call over on the wire (tc drops the caller <->
 * wallpad frames, LANcap sends the wallpad's CONNECT to the caller and the caller's RELEASE COMPLETE to the wallpad),
 * or asks lancap-relay to (broker link). Kill switch and unconfirmed port roles stop all of it. */
#include "irelay.h"
#include "door.h"
#include "ev.h"
#include "itpl.h"
#include "padlink.h"
#include "pkt.h"
#include "rlink.h"
#include "sides.h"
#include "video.h"
#include "wallpad.h"
#include "../common/proc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct relay *RL;

const char *state_name(int s)
{
	return s == RL_WATCH ? "watch" : s == RL_TAKING ? "taking" : s == RL_RELAY ? "relay" : "closing";
}

void relay_init(void) {}

int relay_busy(void)   /* the relay holds a call: no slow shell commands in the loop meanwhile */
{
	return RL && RL->state != RL_WATCH;
}

void relay_res(struct conn *c, const char *line, const char *why)   /* a result for the panel that asked */
{
	if (why && *why)
		logmsg("relay: %s to %s (%s)", line, c->peer, why);
	else
		logmsg("relay: %s to %s", line, c->peer);
	send_to(c, line);
}

static void set_panel(struct conn *c)
{
	RL->panel = c ? c->id : 0;
	snprintf(RL->panel_peer, sizeof RL->panel_peer, "%s", c ? c->peer : "");
}

void relay_new(const char *ck, struct seg *t)   /* a call rings: watch it (nothing is sent) */
{
	relay_cleanup();
	RL = calloc(1, sizeof *RL);
	if (!RL)
		abort();
	snprintf(RL->ck, sizeof RL->ck, "%s", ck);
	snprintf(RL->cip, sizeof RL->cip, "%s", t->sa);
	snprintf(RL->wip, sizeof RL->wip, "%s", t->da);
	RL->cport = t->sp;
	RL->state = RL_WATCH;
	RL->at = mono_f();
	wcap_start();
}

static void free_q(void)
{
	int i;
	for (i = 0; i < RL->nq; i++)
		free(RL->q[i].d);
	free(RL->q);
	RL->q = NULL;
	RL->nq = 0;
}

void relay_cleanup(void)
{
	if (!RL)
		return;
	if (RL->filters)
		relay_filters_off();
	if (RL->state != RL_WATCH)
		logmsg("relay: call finished (%ld frames sent by the relay since start)", ST.relay_frames);
	wcap_stop();
	h323_conn_del(RL->ck);
	ip_id_clear();
	free_q();
	free(RL->msg);
	free(RL->lkcb);
	free(RL);
	RL = NULL;
}

/* tc filters: the caller <-> wallpad frames of this call are dropped where they LEAVE the board (egress of the other
 * port); LANcap's own frames skip them (PACKET_QDISC_BYPASS). Priority 10 belongs to the relay alone. */
void relay_filters_off(void)
{
	const char *ifs[2] = { LAN_IF, WAN_IF };
	char cmd[200];
	int i;
	if (RL->links[0])
		return;
	for (i = 0; i < 2; i++) {
		snprintf(cmd, sizeof cmd, "tc filter del dev %s ingress prio 10 2>/dev/null", ifs[i]);
		run_sh(cmd);
		snprintf(cmd, sizeof cmd, "tc filter del dev %s egress prio 10 2>/dev/null", ifs[i]);
		run_sh(cmd);
	}
	RL->filters = 0;
}

static int relay_filters_on(void)
{
	const char *ifs[2] = { LAN_IF, WAN_IF }, *src[2] = { RL->cip, RL->wip }, *dst[2] = { RL->wip, RL->cip };
	char cmd[200], s32[24], d32[24];
	int i;
	if (RL->links[0])   /* the broker link: the relay holds the call's frames back itself */
		return 1;
	RL->filters = 1;   /* from now on, removed again whatever happens */
	for (i = 0; i < 2; i++) {
		snprintf(cmd, sizeof cmd, "tc qdisc add dev %s clsact 2>/dev/null", ifs[i]);   /* "exists" is fine */
		run_sh(cmd);
		snprintf(s32, sizeof s32, "%s/32", src[i]);
		snprintf(d32, sizeof d32, "%s/32", dst[i]);
		const char *argv[] = { "tc", "filter", "add", "dev", ifs[i], "egress", "protocol", "ip", "prio", "10", "u32", "match", "ip",
				       "src", s32, "match", "ip", "dst", d32, "action", "drop", NULL };
		if (run_argv(argv) != 0)
			return 0;
		/* the wallpad's packets captured up to now may have reached the caller: its RTP stream continues after them */
		if (!strcmp(ifs[i], WAN_IF)) {
			RL->has_fwall = 1;
			RL->fwall = real_f();
		}
	}
	for (i = 0; i < 2; i++) {   /* check that both are really there */
		unsigned char a[4], b[4];
		char hs[9], hd[9], want_s[32], want_d[32];
		snprintf(cmd, sizeof cmd, "tc filter show dev %s egress 2>/dev/null", ifs[i]);
		char *o = run_capture(cmd);
		ip_parse(src[i], a);
		ip_parse(dst[i], b);
		snprintf(hs, sizeof hs, "%02x%02x%02x%02x", a[0], a[1], a[2], a[3]);
		snprintf(hd, sizeof hd, "%02x%02x%02x%02x", b[0], b[1], b[2], b[3]);
		snprintf(want_s, sizeof want_s, "%s/ffffffff at 12", hs);
		snprintf(want_d, sizeof want_d, "%s/ffffffff at 16", hd);
		int ok = o && strstr(o, want_s) && strstr(o, want_d) && strstr(o, "drop");
		free(o);
		if (!ok)
			return 0;
	}
	return 1;
}

void relay_answer(struct conn *c, const char *st)   /* ANSWER|<station> from panel c */
{
	if (!RELAY_ON) {
		relay_res(c, "RES|ANSWER|FAIL|off", "INTERCOM_RELAY is off");
		return;
	}
	if (!(DOOR.on && RL && !strcmp(RL->ck, DOOR.ck) && !strcmp(st, DOOR.station))) {
		relay_res(c, "RES|ANSWER|FAIL|nocall", "no call from that station");
		return;
	}
	/* Calls from any caller (user approval 2026-12-10): a station without an INTERCOM_DOORS entry (guard room, office,
	 * another flat ...) only when the broker is the call's endpoint; OPEN stays with the doors (relay_open_cmd). */
	if (door_idx(st) < 0 && !lk_ep_has(RL->ck)) {
		relay_res(c, "RES|ANSWER|FAIL|station", "a caller without a door entry is answered only with the broker as the endpoint");
		return;
	}
	if (!strcmp(DOOR.by, "wallpad")) {
		relay_res(c, "RES|ANSWER|LOST|wallpad", "the wallpad answered first");
		return;
	}
	if (RL->state != RL_WATCH) {
		if (RL->panel && RL->panel == c->id && RL->state == RL_RELAY && RL->ok)
			relay_res(c, "RES|ANSWER|OK", "it already has the call");
		else
			relay_res(c, "RES|ANSWER|LOST|panel", "another panel answered first");
		return;
	}
	if (kill_switch()) {
		relay_res(c, "RES|ANSWER|FAIL|kill", "kill switch");
		return;
	}
	if (!sides_ready()) {
		relay_res(c, "RES|ANSWER|FAIL|sides", "port roles not confirmed");
		return;
	}
	if (!(wallpad_known() && !strcmp(WALLPAD_SRC, "proven") && !strcmp(RL->wip, WALLPAD))) {
		relay_res(c, "RES|ANSWER|FAIL|wallpad", "the call is not to the proven wallpad address");
		return;
	}
	if (!(VIDEO_ON && video_capturing() && video_has_viewer(c->peer))) {
		relay_res(c, "RES|ANSWER|FAIL|novideo", "the panel has no video link (picture and voice go there)");
		return;
	}
	const char *ctl;
	if (lk_ep_has(RL->ck) && *(ctl = call_links())) {   /* the broker is the call's endpoint: it makes the messages */
		RL->state = RL_TAKING;
		set_panel(c);
		free(RL->msg);
		RL->msg = NULL;
		RL->msglen = 0;
		RL->go = mono_f();
		RL->until = mono_f() + 3;
		snprintf(RL->links, sizeof RL->links, "%s", ctl);
		RL->take_sent = 0;
		RL->ep = 1;
		logmsg("relay: %s answers the call from station %s (the broker is the endpoint)", c->peer, DOOR.station);
		lk_go();
		return;
	}
	struct h323c *hc = h323_conn(RL->ck);
	if (!(hc && hc->setup && hc->wconn && hc->c.has_nxt && hc->c.has_ack && hc->w.has_nxt && hc->w.has_ack && strchr(hc->c.smac, ':') &&
	      strchr(hc->w.smac, ':') && !hc->c.fin && !hc->w.fin && !hc->c.rst && !hc->w.rst)) {
		relay_res(c, "RES|ANSWER|FAIL|notseen", "the connection was not followed from its start");
		return;
	}
	const char *why;
	int ml;
	unsigned char *msg = tpl_make("CONNECT", hc, &ml, &why);
	if (!msg) {
		char l[48];
		snprintf(l, sizeof l, "RES|ANSWER|FAIL|%s", why);
		relay_res(c, l, "no confirmed CONNECT template for this call");
		return;
	}
	if (*(ctl = call_links())) {   /* the broker carries the call: it takes it over */
		RL->state = RL_TAKING;
		set_panel(c);
		free(RL->msg);
		RL->msg = msg;
		RL->msglen = ml;
		RL->go = mono_f();
		RL->until = mono_f() + 3;
		snprintf(RL->links, sizeof RL->links, "%s", ctl);
		RL->take_sent = 0;
		logmsg("relay: %s answers the call from station %s (broker link)", c->peer, DOOR.station);
		lk_go();
		return;
	}
	if (!relay_filters_on()) {
		relay_filters_off();
		free(msg);
		relay_res(c, "RES|ANSWER|FAIL|filter", "the tc filters could not be set");
		return;
	}
	RL->state = RL_TAKING;
	set_panel(c);
	free(RL->msg);
	RL->msg = msg;
	RL->msglen = ml;
	RL->go = mono_f() + 0.3;
	RL->until = mono_f() + 1.5;
	logmsg("relay: %s answers the call from station %s: filters on, taking it over", c->peer, DOOR.station);
}

void relay_run_cb(const struct ack_cb *cb)
{
	if (cb->kind == CB_ANSWER) {
		if (!RL)
			return;
		struct conn *p = conn_by_id(RL->panel);   /* the panel's link now (it may have come back) */
		/* The caller's acknowledgement may come after the call ended (its endSession and FIN crossed our CONNECT):
		 * an ended call is never answered OK (the Perl daemon sent OK after DOOR|end here). */
		if (!((RL->state == RL_RELAY || RL->state == RL_TAKING) && DOOR.on && !strcmp(DOOR.ck, RL->ck))) {
			if (p && !RL->over_sent)
				relay_res(p, "RES|ANSWER|FAIL|over", "the call ended before the caller acknowledged the answer");
			RL->over_sent = 1;
			return;
		}
		RL->ok = 1;
		ST.relay_answers++;
		if (p)
			relay_res(p, "RES|ANSWER|OK", NULL);
	} else if (cb->kind == CB_OPEN) {
		struct conn *c = conn_by_id(cb->conn);
		ST.relay_opens++;
		if (c)
			relay_res(c, "RES|OPEN|SENT", NULL);
		door_state(cb->ck, "open", "panel", c);
	}
}

static void seg_send(struct qseg *s)
{
	s->at = mono_f();
	s->tries++;
	tcp_out(1, s->seq, (uint8_t)(0x10 | (s->dl ? 0x08 : 0) | (s->fin ? 0x01 : 0)), s->d, s->dl);
}

void to_caller(const unsigned char *d, int dl, int fin, const struct ack_cb *cb)
{
	if (RL->links[0]) {   /* the broker link: the relay keeps and resends it */
		uint64_t id = lk_next_id();
		if (cb && cb->kind != CB_NONE) {
			RL->lkcb = realloc(RL->lkcb, sizeof *RL->lkcb * (size_t)(RL->nlkcb + 1));
			if (!RL->lkcb)
				abort();
			RL->lkcb[RL->nlkcb].id = id;
			RL->lkcb[RL->nlkcb++].cb = *cb;
		}
		if (fin)
			RL->fin_sent = 1;
		struct buf l = { 0 };
		buf_addf(&l, "SEND %s %d %llu ", RL->cip, RL->cport, (unsigned long long)id);
		if (dl) {
			char *h = malloc((size_t)dl * 2 + 1);
			if (!h)
				abort();
			hex_enc(d, (size_t)dl, h);
			buf_adds(&l, h);
			free(h);
		} else {
			buf_adds(&l, "-");
		}
		buf_addf(&l, " %d", fin ? 1 : 0);
		lk_send(buf_cstr(&l));
		buf_free(&l);
		return;
	}
	RL->q = realloc(RL->q, sizeof *RL->q * (size_t)(RL->nq + 1));
	if (!RL->q)
		abort();
	struct qseg *s = &RL->q[RL->nq++];
	memset(s, 0, sizeof *s);
	s->seq = RL->snd;
	s->d = malloc((size_t)dl + 1);
	if (!s->d)
		abort();
	if (dl)   /* a bare FIN has no bytes (d may be NULL) */
		memcpy(s->d, d, (size_t)dl);
	s->dl = dl;
	s->fin = fin ? 1 : 0;
	if (cb)
		s->cb = *cb;
	RL->snd = RL->snd + (uint32_t)dl + (uint32_t)s->fin;
	if (fin)
		RL->fin_sent = 1;
	seg_send(s);
}

void relay_from_caller(struct seg *t, int plen)   /* a segment from the caller after the takeover */
{
	if (RL->links[0])   /* the relay acknowledges on the broker link */
		return;
	if (plen || (t->fl & 0x01))   /* ACK (also a repeat: the ACK may have been lost) */
		tcp_out(1, RL->snd, 0x10, NULL, 0);
	if (!(t->fl & 0x10))
		return;
	while (RL && RL->nq) {
		struct qseg s = RL->q[0];
		uint32_t end = s.seq + (uint32_t)s.dl + (uint32_t)s.fin;
		if (sgt(end, t->ack))
			break;
		memmove(RL->q, RL->q + 1, sizeof *RL->q * (size_t)(RL->nq - 1));
		RL->nq--;
		free(s.d);
		if (s.cb.kind != CB_NONE)
			relay_run_cb(&s.cb);   /* the callback may have ended the call */
	}
}

static void relay_wrel(void)   /* RELEASE COMPLETE + FIN to the wallpad (as the caller) */
{
	RL->wrel.at = mono_f();
	RL->wrel.tries++;
	tcp_out(0, RL->wrel.seq, 0x18, RL->wrel.d, RL->wrel.dl);
	tcp_out(0, RL->wrel.seq + (uint32_t)RL->wrel.dl, 0x11, NULL, 0);
}

static void relay_go(void)   /* the takeover: the caller gets the wallpad's CONNECT, the wallpad the caller's RELEASE */
{
	capture_drain();   /* may answer on the wallpad (LOST|wallpad), end the call or bring a new one: check again */
	if (!(RL && RL->state == RL_TAKING))
		return;
	struct h323c *hc = h323_conn(RL->ck);
	if (!hc)
		return;
	char wkey[64];
	snprintf(wkey, sizeof wkey, "%s:%d>%s:%d", RL->wip, H323_PORT, RL->cip, RL->cport);
	uint32_t wb_base = hc->has_wb ? hc->wb_base : hc->c.ack;
	size_t wbl = hc->has_wb ? hc->wb.len : 0;
	/* Wait (until the limit) while the wallpad is in the middle of a message, or its bytes and the caller's ACK disagree. */
	const char *why = flow_partial(wkey) ? "the wallpad is in the middle of a message"
			: (wbl && wb_base != hc->c.ack) ? "the wallpad's unacknowledged bytes are not all known"
			: (hc->c.fin || hc->c.rst || hc->w.fin || hc->w.rst) ? "the connection is closing"
			: (wbl + 4 + (size_t)RL->msglen > 1400) ? "the bytes to send do not fit one segment" : NULL;
	if (why) {
		if (mono_f() > RL->until)
			relay_cancel("FAIL|busy", why);
		return;
	}
	RL->snd = hc->c.ack;
	struct conn *p = conn_by_id(RL->panel);
	char peer[48];
	snprintf(peer, sizeof peer, "%s", RL->panel_peer);
	if (wbl)
		logmsg("relay: taking the call over (%zu unacknowledged bytes of the wallpad sent again)", wbl);
	else
		logmsg("relay: taking the call over");
	RL->state = RL_RELAY;
	int tl;
	unsigned char *t = tpkt(RL->msg, RL->msglen, &tl);
	unsigned char *all = malloc(wbl + (size_t)tl + 1);
	if (!all)
		abort();
	if (wbl)
		memcpy(all, BUF_D(&hc->wb), wbl);   /* what the wallpad sent and the caller has not acknowledged */
	memcpy(all + wbl, t, (size_t)tl);
	struct ack_cb cb = { CB_ANSWER, 0, "" };
	to_caller(all, (int)wbl + tl, 0, &cb);
	free(all);
	free(t);
	int rml, rl;
	unsigned char *rm = release_msg("RELC", hc, &rml), *r = tpkt(rm, rml, &rl);
	RL->wrel.on = 1;
	RL->wrel.seq = hc->w.ack;
	RL->wrel.dl = rl < (int)sizeof RL->wrel.d ? rl : (int)sizeof RL->wrel.d;
	memcpy(RL->wrel.d, r, (size_t)RL->wrel.dl);
	RL->wrel.tries = 0;
	free(rm);
	free(r);
	relay_wrel();
	char ck[32];
	snprintf(ck, sizeof ck, "%s", RL->ck);
	door_state(ck, "talk", "panel", p);
	video_end_others(peer, "Eanswered on another panel");
}

void relay_cancel(const char *res, const char *why)   /* before anything was sent: filters off, the call stays as it was */
{
	struct conn *p = conn_by_id(RL->panel);
	char l[64];
	relay_filters_off();
	RL->state = RL_WATCH;
	set_panel(NULL);
	free(RL->msg);
	RL->msg = NULL;
	RL->msglen = 0;
	/* the relay may still wait for the moment between messages: it stops (CANCEL); a TAKEN that comes anyway is dropped */
	if (RL->links[0] && RL->take_sent) {
		snprintf(l, sizeof l, "CANCEL %s %d", RL->cip, RL->cport);
		lk_send(l);
	}
	if (p) {
		snprintf(l, sizeof l, "RES|ANSWER|%s", res);
		relay_res(p, l, why);
	}
}

void relay_open_cmd(struct conn *c)   /* OPEN from panel c */
{
	char l[64];
	if (!RL) {
		relay_res(c, "RES|OPEN|DENY|nocall", "no call");
		return;
	}
	if (!(RL->state == RL_RELAY && RL->panel == c->id && RL->ok && DOOR.on)) {
		relay_res(c, "RES|OPEN|DENY|nocall", "this panel has no call");
		return;
	}
	if (door_idx(DOOR.station) < 1) {
		relay_res(c, "RES|OPEN|DENY|station", "only for the 1F and parking-level lobby doors (INTERCOM_DOORS 1, 2)");
		return;
	}
	if (RL->has_opened && mono_f() - RL->opened < 3) {
		relay_res(c, "RES|OPEN|DENY|toosoon", "one OPEN every 3 s");
		return;
	}
	struct ack_cb cb = { CB_OPEN, c->id, "" };
	snprintf(cb.ck, sizeof cb.ck, "%s", RL->ck);
	if (RL->ep) {   /* the broker sends the script's "OPEN" (ACK when the station has it) */
		RL->has_opened = 1;
		RL->opened = mono_f();
		uint64_t id = lk_next_id();
		RL->lkcb = realloc(RL->lkcb, sizeof *RL->lkcb * (size_t)(RL->nlkcb + 1));
		if (!RL->lkcb)
			abort();
		RL->lkcb[RL->nlkcb].id = id;
		RL->lkcb[RL->nlkcb++].cb = cb;
		logmsg("relay: OPEN from %s sent to the caller (by the broker)", c->peer);
		snprintf(l, sizeof l, "OPEN %s %d %llu", RL->cip, RL->cport, (unsigned long long)id);
		if (!lk_send(l))
			relay_res(c, "RES|OPEN|DENY|busy", "lancap-relay did not get it");
		return;
	}
	const char *why;
	int ml, tl;
	unsigned char *msg = tpl_make("OPEN", h323_conn(RL->ck), &ml, &why);
	if (!msg) {
		snprintf(l, sizeof l, "RES|OPEN|DENY|%s", why);
		relay_res(c, l, "no confirmed OPEN template for this call");
		return;
	}
	RL->has_opened = 1;
	RL->opened = mono_f();
	logmsg("relay: OPEN from %s sent to the caller", c->peer);
	/* "SENT" when the caller's TCP acknowledged it: whether the door really opened is not reported */
	unsigned char *t = tpkt(msg, ml, &tl);
	to_caller(t, tl, 0, &cb);
	free(t);
	free(msg);
}

void relay_hangup(const char *why)   /* the panel hangs up (or went away): RELEASE COMPLETE + FIN to the caller */
{
	char l[64], w[200], ck[32];
	snprintf(w, sizeof w, "%s", why);
	if (RL->state == RL_TAKING) {
		relay_cancel("FAIL|gone", w);
		return;
	}
	if (RL->state != RL_RELAY)
		return;
	struct h323c *hc = h323_conn(RL->ck);
	logmsg("relay: hanging up (%s)", w);
	if (RL->ep) {   /* the broker ends it (endSession, RELEASE COMPLETE, DRQ) */
		snprintf(l, sizeof l, "BYE %s %d", RL->cip, RL->cport);
		lk_send(l);
	} else {
		int rml, tl;
		unsigned char *rm = release_msg("RELW", hc, &rml), *t = tpkt(rm, rml, &tl);
		to_caller(t, tl, 1, NULL);
		free(rm);
		free(t);
	}
	RL->state = RL_CLOSING;
	RL->until = mono_f() + 3;
	snprintf(ck, sizeof ck, "%s", RL->ck);
	door_end(ck, w);
}

void relay_end(const char *ck, const char *why)   /* the call ended (door_end): release what the relay holds */
{
	char l[64];
	(void)ck;
	if (RL->state == RL_WATCH) {
		relay_cleanup();
		return;
	}
	if (RL->state == RL_TAKING) {
		relay_cancel("FAIL|over", why);
		relay_cleanup();
		return;
	}
	if (RL->state != RL_RELAY)   /* closing: relay_tick finishes it */
		return;
	struct conn *p = conn_by_id(RL->panel);
	if (!RL->ok && p && !RL->over_sent)
		relay_res(p, "RES|ANSWER|FAIL|over", why);
	if (!RL->ok)
		RL->over_sent = 1;
	struct h323c *hc = h323_conn(RL->ck);
	if (RL->ep) {   /* the broker ends it (nothing if it is over already) */
		snprintf(l, sizeof l, "BYE %s %d", RL->cip, RL->cport);
		lk_send(l);
	} else if (!(hc && hc->c.rst)) {   /* the caller released or went quiet: end our side politely */
		if (!RL->fin_sent) {
			if (RL->c_released) {
				to_caller(NULL, 0, 1, NULL);
			} else {
				int rml, tl;
				unsigned char *rm = release_msg("RELW", hc, &rml), *t = tpkt(rm, rml, &tl);
				to_caller(t, tl, 1, NULL);
				free(rm);
				free(t);
			}
		}
	}
	RL->state = RL_CLOSING;
	RL->until = mono_f() + 3;
}

int relay_has_panel(const struct conn *c)
{
	return RL && RL->panel && RL->panel == c->id;
}

int relay_conn_back(struct conn *c)   /* conn_new: the panel that has the call came back (relay_tick waits 5 s for it) */
{
	if (!(RL && RL->panel && RL->state == RL_RELAY && !strcmp(RL->panel_peer, c->peer) && !conn_by_id(RL->panel)))
		return 0;
	set_panel(c);
	RL->gone = 0;
	RL->has_gone_at = 0;
	logmsg("relay: the panel that has the call is back (%s): the call stays", c->peer);
	return RL->ok;   /* before the caller's ACK the OK comes from the acknowledgement */
}

void relay_conn_gone(struct conn *c, const char *why)
{
	if (RL && RL->panel && RL->panel == c->id && (RL->state == RL_TAKING || RL->state == RL_RELAY)) {
		RL->gone = 1;
		snprintf(RL->gone_why, sizeof RL->gone_why, "%s", why);
	}
}

void relay_tick(void)
{
	char why[200], l[64];
	if (!RL)
		return;
	if (RL->state != RL_WATCH && !wire_ok()) {   /* kill switch, port roles lost (or relay off): filters off now */
		int ks = kill_switch();
		snprintf(why, sizeof why, "%s", ks ? "kill switch" : "port roles not confirmed");
		if (RL->links[0]) {   /* the broker link cannot give the call back to the wallpad: it is ended at once */
			logmsg("relay: %s: the call is dropped (broker link reset), nothing more is sent", why);
			if (RL->take_sent || RL->state != RL_TAKING) {
				snprintf(l, sizeof l, "%s %s %d", RL->state == RL_TAKING ? "CANCEL" : "DROP", RL->cip, RL->cport);
				lk_send(l);
			}
		} else {
			logmsg("relay: %s: the caller and the wallpad are joined again, the relay lets the call go", why);
		}
		if (RL->state == RL_TAKING) {
			relay_cancel(kill_switch() ? "FAIL|kill" : "FAIL|sides", why);
			return;
		}
		relay_filters_off();
		struct conn *p = conn_by_id(RL->panel);
		if (RL->state == RL_RELAY && !RL->ok && p)
			relay_res(p, kill_switch() ? "RES|ANSWER|FAIL|kill" : "RES|ANSWER|FAIL|sides", why);
		if (RL && DOOR.on && !strcmp(DOOR.ck, RL->ck)) {
			char ck[32];
			snprintf(ck, sizeof ck, "%s", RL->ck);
			if (RL->state == RL_RELAY)
				RL->state = RL_CLOSING;   /* door_end -> relay_end would send BYE after the DROP: "nothing more is sent" */
			door_end(ck, why);
		}
		relay_cleanup();
		return;
	}
	/* The answering panel's link went away: a talking call waits 5 s for it to come back from the same address,
	 * a takeover in progress is cancelled at once. */
	if (RL->gone) {
		if (!RL->has_gone_at) {
			RL->has_gone_at = 1;
			RL->gone_at = mono_f();
		}
		if (RL->state == RL_TAKING || mono_f() - RL->gone_at > 5) {
			snprintf(why, sizeof why, "the panel that answered went away: %s", RL->gone_why);
			RL->gone = 0;
			RL->has_gone_at = 0;
			relay_hangup(why);
			return;
		}
	}
	int s = RL->state;
	if (s == RL_TAKING && RL->links[0]) {
		if (!RL->take_sent)
			lk_go();
		else if (mono_f() > RL->until)
			relay_cancel("FAIL|busy", "no answer from lancap-relay");
		return;
	}
	if (s == RL_TAKING && mono_f() >= RL->go) {
		relay_go();
		return;
	}
	if (s != RL_RELAY && s != RL_CLOSING)
		return;
	if (RL->nq) {   /* resend what the caller did not acknowledge: 0.4 s, 0.8 s, ... 6 tries */
		struct qseg *q = &RL->q[0];
		double lim = 0.4;
		for (int k = 1; k < q->tries; k++)
			lim *= 2;
		if (q->tries < 1)
			lim = 0.4 / 2;
		if (mono_f() - q->at > lim) {
			if (q->tries >= 6) {
				logmsg("relay: the caller does not acknowledge, giving up");
				if (s == RL_RELAY) {
					struct conn *p = conn_by_id(RL->panel);
					if (!RL->ok && p)
						relay_res(p, "RES|ANSWER|FAIL|timeout", NULL);
					char ck[32];
					snprintf(ck, sizeof ck, "%s", RL->ck);
					door_end(ck, "the caller stopped answering");
				}
				relay_cleanup();
				return;
			}
			seg_send(q);
		}
	}
	struct h323c *hc = h323_conn(RL->ck);
	if (RL->wrel.on && RL->wrel.tries < 3 && mono_f() - RL->wrel.at > 1 &&
	    sgt(RL->wrel.seq + (uint32_t)RL->wrel.dl + 1, hc && hc->w.has_ack ? hc->w.ack : 0))
		relay_wrel();
	if (s == RL_CLOSING && ((!RL->nq && hc && (hc->c.fin || hc->c.rst)) || mono_f() > RL->until))
		relay_cleanup();
}

void relay_status(struct buf *out)
{
	if (!RL) {
		buf_adds(out, "no call");
		return;
	}
	buf_addf(out, "call %s", state_name(RL->state));
	if (RL->panel)
		buf_addf(out, " (panel %s)", RL->panel_peer);
}
