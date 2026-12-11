/* lancap-relay: the lobby call endpoint (state machine of one call); see ep.h */
#include "state.h"
#include "tcp.h"
#include "take.h"
#include "ras.h"
#include "ep.h"
#include "ep_msg.h"
#include "ring.h"
#include "ctl.h"
#include "tpl.h"

/* why a call from sip cannot have the broker as its endpoint now, or NULL */
static const char *ep_why_not(uint32_t sip, const struct script **out, int *tpl)
{
	static char wb[128];
	if (!cfg.ep_on)
		return "off";
	if (!scr_count())
		return "no confirmed call script";
	const struct script *sc = scr_find(sip);
	*tpl = 0;
	if (!sc) {   /* a station without a script of its own (user 2026-12-10: any caller): another one's as the template */
		const char *w = "";
		sc = scr_template(&w);
		if (!sc) {
			snprintf(wb, sizeof wb, "no script for this station, no template: %s", w);
			return wb;
		}
		*tpl = 1;
		/* its address is replaced in the messages: it must not also be the gatekeeper's (that one stays) */
		if (!memcmp(&sc->caller, ras.valid ? ras.rrq + 30 : (const unsigned char *)"\0\0\0\0", 4))
			return "the template's station has the gatekeeper's address";
	}
	*out = sc;
	if (!cfg.ras_port || !ras.valid || ras.stale)
		return "the registration is not the broker's (yet)";
	uint32_t a;
	const unsigned char *q = sc->m[K_ARQ], *d = sc->m[K_DRQ], *c = sc->m[K_ACF], *e = sc->m[K_DCF];
	if (memcmp(q + 6, rs.wp_mac, 6) || memcmp(d + 6, rs.wp_mac, 6) || memcmp(c, rs.wp_mac, 6) || memcmp(e, rs.wp_mac, 6) ||
	    (memcpy(&a, q + 26, 4), a != rs.wp_ip) || (memcpy(&a, d + 26, 4), a != rs.wp_ip) || (memcpy(&a, c + 30, 4), a != rs.wp_ip) ||
	    (memcpy(&a, e + 30, 4), a != rs.wp_ip) || memcmp(q + 30, ras.rrq + 30, 4))
		return "the script is not this wallpad's (or another gatekeeper)";
	return NULL;
}

/* the next RAS request number toward the server (after the wallpad's and the broker's) */
static uint16_t ep_seq(void)
{
	uint16_t s = (int16_t)(ras.wp_seq - ras.srv_seq) > 0 ? ras.wp_seq : ras.srv_seq;
	ras.srv_seq = ++s;
	return s;
}

static void ep_drq(struct cx *x)
{
	if (x->drq || !x->arq)
		return;
	x->drq_seq = ep_seq();
	x->drq = 1;
	x->drq_tries = 1;
	x->drq_at = now();
	ep_ras(x, K_DRQ, x->drq_seq, !rs.wp_port);
}

/* RELEASE COMPLETE (cause normal clearing) and FIN to the wallpad */
static void ep_wrel_now(struct cx *x)
{
	struct flow *fl = x->fl;
	x->wrel_at = 0;
	if (!fl || x->w_rel || !fl->r_open || fl->r_dead)
		return;
	unsigned char rel[9] = { 0x08, 2, (unsigned char)(x->setup[2] & 0x7f), x->setup[3], 0x5a, 0x08, 2, 0x80, 0x90 };
	ep_put(&fl->r, rel, sizeof rel);
	fl->r.fin_pending = 1;
	x->w_rel = 1;
}

/* the wallpad's side is over for the broker. As on every real call, the side that says endSession first also sends
 * RELEASE COMPLETE, after the other side's endSession (the B2 station hanging up, 2026-12-09: endSession, the
 * wallpad's endSession 9 ms later, the station's RELEASE COMPLETE 0.29 s after that, then FIN). */
void ep_wrel(struct cx *x)
{
	struct flow *fl = x->fl;
	if (!fl || x->w_rel || x->wr_end || !fl->r_open || fl->r_dead)
		return;
	if (!x->w_end) {
		if (!x->w_conn) {
			ep_wrel_now(x);
			return;
		}
		ep_msg(x, &fl->r, K_S_END, -1);
		x->wr_end = 1;
		x->wrel_at = now() + 1.0;   /* no endSession from it: release all the same */
		return;
	} else if (!fl->r.fin_pending)
		x->w_fin_at = now() + 1.0;   /* it hung up itself: its RELEASE COMPLETE comes first (as with the station) */
	x->w_rel = 1;
}

static void ep_bye2(struct cx *x)   /* RELEASE COMPLETE + FIN to the station, DRQ */
{
	struct flow *fl = x->fl;
	if (x->bye == 2)
		return;
	x->bye = 2;
	x->bye_at = now();
	if (fl) {
		ep_msg(x, &fl->c, K_W_REL, -1);
		fl->c.fin_pending = 1;
	}
	ep_drq(x);
}

void ep_bye(struct cx *x, const char *why)   /* the call ends: endSession to the station (it answers with its own) */
{
	if (x->bye || !x->fl)
		return;
	logm("lobby call %s: ending (%s)", x->key, why);
	x->bye = 1;
	x->bye_at = now();
	ep_wrel(x);
	if (!x->connected)
		ep_bye2(x);
	else   /* endSession; or, when the station said it first, the answer to it: then the station releases */
		ep_msg(x, &x->fl->c, K_W_END, -1);
}

void ep_connect(struct cx *x)   /* CONNECT and the wallpad's first H.245 messages, as it sends them */
{
	struct leg *c = &x->fl->c;
	x->alerted = x->connected = 1;
	x->b_msd = (uint16_t)(0x0100 + rand_iss() % 0x0f00);   /* low: the broker is master, as the wallpad always was */
	ep_msg(x, c, K_W_CONNECT, -1);
	ep_msg(x, c, K_W_TCS, -1);
	ep_msg(x, c, K_W_MSD, x->b_msd);
	ep_msg(x, c, K_W_FC, -1);
	ep_msg(x, c, K_W_FC, -1);
	ep_msg(x, c, K_W_MISC, -1);
	x->misc_at = now() + 2.6;   /* the wallpad asks for a picture again about 2.6 s after it connected */
	x->rb_n = 0;
	x->rb_at = now();
	x->rb_seq = (uint16_t)rand_iss();
	x->rb_ts = rand_iss();
	x->rb_ssrc = 0x270f0000u | (rand_iss() & 0xffff);   /* the wallpad's SSRCs all began 270f */
}

static void ep_unknown(struct cx *x, const char *from, const unsigned char *m, size_t n)
{
	char h[2 * 48 + 1];
	size_t k = n < 48 ? n : 48;
	for (size_t i = 0; i < k; i++)
		snprintf(h + 2 * i, 3, "%02x", m[i]);
	cnt.n_ep_unknown++;
	logm("lobby call %s: a message from the %s not in the script (%zu bytes): %s%s", x->key, from, n, h, n > k ? "..." : "");
}

/* recent lobby calls for STATUS: the caller, its number, how the broker took it */
#define HIST 8
static struct { double at; char key[32], number[24], how[16], why[96]; } hist[HIST];
static int hist_i;
static void ep_hist(const char *key, const char *number, const char *how, const char *why)
{
	hist[hist_i].at = now();
	snprintf(hist[hist_i].key, sizeof hist[0].key, "%s", key);
	snprintf(hist[hist_i].number, sizeof hist[0].number, "%s", number && *number ? number : "-");
	snprintf(hist[hist_i].how, sizeof hist[0].how, "%s", how);
	snprintf(hist[hist_i].why, sizeof hist[0].why, "%s", why ? why : "");
	hist_i = (hist_i + 1) % HIST;
}

void ep_status(status_fn out)
{
	char l[256];
	double t = now();
	for (int k = 1; k <= HIST; k++) {
		int i = (hist_i - k + HIST) % HIST;
		if (!hist[i].at)
			continue;
		snprintf(l, sizeof l, "call %.0f %s %s %s%s%s", t - hist[i].at, hist[i].key, hist[i].number, hist[i].how,
		         hist[i].why[0] ? " " : "", hist[i].why);
		out(l);
	}
}

/* the station's SETUP: the script's, apart from the call reference, the identifiers and the station's own port (a
 * template: also the station's own values, tpl.c); 0 with *why when the broker cannot answer it */
static int ep_setup(struct cx *x, const unsigned char *m, size_t n, const char **why)
{
	static char wb[96];
	struct flow *fl = x->fl;
	const unsigned char *ref = x->sc->m[K_SETUP];
	unsigned char e[SC_MAX];
	*why = x->tpl ? "setup differs from the template (not a SETUP with a 2-byte call reference)" : "its SETUP is not the script's";
	if (q931_type(m, n) != 0x05 || m[1] != 2)
		return 0;
	if (n != x->sc->n[K_SETUP]) {
		if (x->tpl)
			*why = "setup differs from the template (its length)";   /* another device type, a longer number */
		return 0;
	}
	if (x->tpl) {   /* the template made this station's: then it must be this SETUP (ep_fill uses the call's values) */
		const char *d = tpl_prepare(x, m, n, fl->cip);
		if (d) {
			snprintf(wb, sizeof wb, "setup differs from the template (%s)", d);
			*why = wb;
			return 0;
		}
		memcpy(x->setup, m, n);
		ep_fill(x, K_SETUP, e);
		ref = e;
	}
	unsigned char pt[2] = { (unsigned char)(fl->cport >> 8), (unsigned char)(fl->cport & 0xff) };
	for (size_t i = 0; i < n; i++) {
		if (m[i] == ref[i] || i == 2 || i == 3)
			continue;
		int ok = 0;
		for (int j = 0; j < 2; j++)
			ok |= i >= (size_t)x->sc->ids[j] && i < (size_t)x->sc->ids[j] + 16;
		for (size_t s = i ? i - 1 : 0; !ok && s <= i && s + 1 < n; s++)
			ok = !memcmp(m + s, pt, 2) && memcmp(ref + s, pt, 2);
		if (!ok) {
			if (x->tpl) {
				snprintf(wb, sizeof wb, "setup differs from the template (byte %zu)", i);
				*why = wb;
			}
			return 0;
		}
	}
	memcpy(x->setup, m, n);
	x->setup_n = n;
	if (!q931_text(m, n, 0x6c, x->number, sizeof x->number))
		q931_text(m, n, 0x28, x->number, sizeof x->number);
	if (fl->r_open && !fl->r_dead)
		ep_put(&fl->r, m, n);   /* the wallpad rings as before */
	x->arq_seq = ep_seq();
	x->arq = 1;
	x->arq_tries = 1;
	x->arq_at = x->t0 = now();
	ep_ras(x, K_ARQ, x->arq_seq, !rs.wp_port);
	cnt.n_ep++;
	char a[16];
	ip_str(fl->cip, a);
	const char *num = x->number[0] ? x->number : "-";
	logm("lobby call %s: the broker answers it as the wallpad and calls the wallpad as the station", x->key);
	if (x->tpl) {
		cnt.n_ep_tpl++;
		logm("lobby call %s: no script of its own: answered through the template %s (caller %s, number %s)", x->key,
		     x->sc->path, a, num);
	}
	ctl_event("EP %s %s %s %s", x->key, num, a, x->tpl ? "template" : "own");
	ep_hist(x->key, x->number, x->tpl ? "template" : "own", x->tpl ? x->sc->path : NULL);
	return 1;
}

/* a SETUP the script does not know: the call goes to the wallpad as before (bytes copied from now on) */
static void ep_splice(struct cx *x, const unsigned char *rest, size_t rn, const char *why)
{
	struct flow *fl = x->fl;
	logm("lobby call %s: %s; passed to the wallpad", x->key, why);
	cnt.n_ep_splice++;
	if (x->tpl)
		cnt.n_ep_tpl_refused++;
	char num[24] = "";
	size_t tl = rn >= 4 && rest[0] == 3 ? (size_t)(rest[2] << 8 | rest[3]) : 0;   /* the SETUP's number, if it is one */
	if (tl > rn)
		tl = rn;
	if (tl > 4 && !q931_text(rest + 4, tl - 4, 0x6c, num, sizeof num))
		q931_text(rest + 4, tl - 4, 0x28, num, sizeof num);
	ep_hist(x->key, num, "wallpad", why);
	fl->cx = 0;
	fl->own_c = 0;
	x->used = 0;
	if (fl->r.len + rn <= BUFSZ) {
		memcpy(fl->r.buf + fl->r.len, rest, rn);
		fl->r.len += rn;
		tp_feed(&fl->c, rest, rn);
	} else
		logm("lobby call %s: passed to the wallpad, but %zu bytes of the station did not fit and are lost", x->key, rn);
}

static void ep_from_station(struct cx *x, const unsigned char *m, size_t n)
{
	struct leg *c = &x->fl->c;
	if (x->bye == 2)
		return;
	if (ep_is(x, K_S_TCS, m, n, 0)) {
		ep_msg(x, c, K_W_TCSACK, -1);
		ep_msg(x, c, K_W_MISC, -1);
	} else if (ep_is(x, K_S_MSD, m, n, 2) || msd_any(x, K_S_MSD, m, n) >= 0) {
		long sn = ep_is(x, K_S_MSD, m, n, 2) ? (long)(m[n - 2] << 8 | m[n - 1]) : msd_any(x, K_S_MSD, m, n);
		int d = msd_master(x->b_msd, (uint32_t)sn);
		if (d < 0)
			logm("lobby call %s: master/slave numbers equal: the station is told it is master", x->key);
		ep_msg(x, c, K_W_MSDACK, MSD_ACK(d != 1));
		ep_msg(x, c, K_W_MISC, -1);
	} else if (ep_is(x, K_S_FC, m, n, 0))
		ep_msg(x, c, K_W_MISC, -1);
	else if (ep_is(x, K_S_MSDACK, m, n, 1)) {
		if (m[n - 1] != 0x80)
			logm("lobby call %s: the station says the broker is the slave", x->key);
	} else if (ep_is(x, K_S_MISC, m, n, 0) || ep_is(x, K_S_TCSACK, m, n, 0))
		;
	else if (ep_is(x, K_S_END, m, n, 0)) {
		x->s_end = 1;
		if (x->bye == 1)
			ep_bye2(x);
		else
			ep_bye(x, "the station ended the call");
	} else if (q931_type(m, n) == 0x5a) {   /* RELEASE COMPLETE: nothing more to say, FIN */
		logm("lobby call %s: released by the station", x->key);
		ep_wrel(x);
		x->bye = 2;
		x->bye_at = now();
		c->fin_pending = 1;
		ep_drq(x);
	} else
		ep_unknown(x, "station", m, n);
}

static void ep_from_wallpad(struct cx *x, const unsigned char *m, size_t n)
{
	struct flow *fl = x->fl;
	int t = q931_type(m, n);
	if (t == 0x5a) {   /* RELEASE COMPLETE: its side is over */
		x->w_end = x->w_rel = 1;
		x->w_fin_at = 0;
		fl->r.fin_pending = 1;
		if (x->answer != A_PAD)
			ep_bye(x, "the wallpad released the call");
		return;
	}
	if (x->w_rel)
		return;   /* released: what it still says is only acknowledged */
	if (t == 0x01)
		;   /* ALERTING */
	else if (t == 0x07) {
		x->w_conn = 1;
		ep_msg_w(x, K_S_TCS, -1);
	} else if (ep_is(x, K_W_TCS, m, n, 0)) {
		ep_msg_w(x, K_S_TCSACK, -1);
		x->w_tcs = 1;
	} else if (ep_is(x, K_W_MSD, m, n, 2) || msd_any(x, K_W_MSD, m, n) >= 0) {
		uint32_t wn = ep_is(x, K_W_MSD, m, n, 2) ? (uint32_t)(m[n - 2] << 8 | m[n - 1]) : (uint32_t)msd_any(x, K_W_MSD, m, n), sn;
		/* the station's number above the wallpad's: the wallpad is master, as in every call seen (2 octets kept) */
		sn = wn < 0xff00 ? wn + 1 + rand_iss() % (0xffff - wn < 0x3000 ? 0xffff - wn : 0x3000) : 0x0100 + rand_iss() % 0x0f00;
		ep_msg_w(x, K_S_MSD, (long)sn);
		ep_msg_w(x, K_S_MSDACK, MSD_ACK(msd_master(wn, sn) != 0));
		x->w_msd = 1;
	} else if (ep_is(x, K_W_FC, m, n, 0) || ep_is(x, K_W_MISC, m, n, 0) || ep_is(x, K_W_TCSACK, m, n, 0) ||
	           ep_is(x, K_W_MSDACK, m, n, 1))
		;
	else if (ep_is(x, K_W_INFOC, m, n, 0)) {   /* answered on the wallpad: it has the call */
		if (x->answer == A_NONE && !x->bye) {
			if (!x->connected)
				ep_connect(x);
			x->answer = A_WALLPAD;
			ep_put(&fl->c, m, n);
			logm("lobby call %s: answered on the wallpad", x->key);
		}
	} else if (ep_is(x, K_W_INFOO, m, n, 0)) {
		if (x->answer == A_WALLPAD && !x->bye) {
			ep_put(&fl->c, m, n);
			logm("lobby call %s: the door opened from the wallpad", x->key);
		}
	} else if (ep_is(x, K_W_END, m, n, 0)) {
		x->w_end = 1;
		if (x->wr_end) {   /* its answer to the broker's endSession: RELEASE COMPLETE shortly, as the station does */
			if (x->wrel_at && now() + 0.3 < x->wrel_at)
				x->wrel_at = now() + 0.3;
			return;
		}
		ep_msg_w(x, K_S_END, -1);   /* the answer to its endSession */
		if (x->answer != A_PAD)
			ep_bye(x, "the wallpad hung up");
	} else
		ep_unknown(x, "wallpad", m, n);
	if (x->w_tcs && x->w_msd && !x->s_fc) {
		ep_msg_w(x, K_S_FC, -1);
		ep_msg_w(x, K_S_MISC, -1);
		x->s_fc = 1;
	}
}

void ep_bytes(struct flow *fl, struct leg *l, const unsigned char *d, size_t n)
{
	struct cx *x = &cxs[fl->cx - 1];
	int s = l == &fl->r;
	if (x->inn[s] + n > sizeof x->in[s]) {
		logm("lobby call %s: a message too long from the %s: dropped", x->key, s ? "wallpad" : "station");
		x->inn[s] = 0;
		ep_bye(x, "a message too long");   /* the framing is lost from here on: the call ends */
		return;
	}
	memcpy(x->in[s] + x->inn[s], d, n);
	x->inn[s] += n;
	size_t p = 0;
	while (x->inn[s] - p >= 4) {
		const unsigned char *h = x->in[s] + p;
		size_t tl = (size_t)(h[2] << 8 | h[3]);
		if (h[0] != 3 || tl < 7 || tl > 4096) {
			if (!s && !x->setup_n) {
				ep_splice(x, h, x->inn[s] - p, "the station does not speak TPKT");
				return;
			}
			logm("lobby call %s: not TPKT from the %s: bytes dropped", x->key, s ? "wallpad" : "station");
			x->inn[s] = 0;
			return;
		}
		if (x->inn[s] - p < tl)
			break;
		if (!s && !x->setup_n) {
			const char *why;
			if (!ep_setup(x, h + 4, tl - 4, &why)) {
				ep_splice(x, h, x->inn[s] - p, why);
				return;
			}
		} else if (s)
			ep_from_wallpad(x, h + 4, tl - 4);
		else
			ep_from_station(x, h + 4, tl - 4);
		p += tl;
	}
	memmove(x->in[s], x->in[s] + p, x->inn[s] - p);
	x->inn[s] -= p;
}

void ep_fin(struct flow *fl, struct leg *l)
{
	struct cx *x = &cxs[fl->cx - 1];
	l->fin_pending = 1;   /* the broker closes its side too */
	if (l == &fl->c) {
		if (x->bye < 2) {
			logm("lobby call %s: the station closed the connection", x->key);
			ep_wrel(x);
			x->bye = 2;
			x->bye_at = now();
			ep_drq(x);
		}
	} else {
		x->w_end = 1;
		x->w_rel = 1;
		if (x->answer == A_WALLPAD)
			ep_bye(x, "the wallpad closed the connection");
	}
}

void ep_finish(struct flow *fl)
{
	struct cx *x = &cxs[fl->cx - 1];
	if (x->setup_n)
		ctl_event("END %s %s", x->key, rs.finish_why);
	if (x->answer == A_PAD && rs.media_ip == fl->cip)
		rs.media_ip = 0;
	ep_drq(x);
	x->fl = NULL;
	fl->cx = 0;
}

/* a new call connection: the broker is its endpoint (1), or it is spliced as before (0) */
int ep_new(struct flow *fl)
{
	const struct script *sc = NULL;
	int tpl = 0;
	const char *why = ep_why_not(fl->cip, &sc, &tpl);
	if (why) {
		if (cfg.ep_on && scr_count()) {
			char k[32];
			call_key(fl, k);
			logm("lobby call: passed to the wallpad (%s)", why);
			ep_hist(k, NULL, "wallpad", why);
		}
		return 0;
	}
	for (int i = 0; i < MAXCX; i++)
		if (!cxs[i].used) {
			struct cx *x = &cxs[i];
			memset(x, 0, sizeof *x);
			x->used = 1;
			x->fl = fl;
			x->sc = sc;
			x->tpl = tpl;
			call_key(fl, x->key);
			fl->cx = i + 1;
			return 1;
		}
	logm("lobby call: %d calls already: passed to the wallpad", MAXCX);
	return 0;
}

void ep_tick(void)
{
	double t = now();
	for (int i = 0; i < MAXCX; i++) {
		struct cx *x = &cxs[i];
		if (!x->used)
			continue;
		ep_ring(x, t);
		if (x->arq == 1 && (x->drq || !x->fl))
			x->arq = 3;   /* the call ended before the server answered: no ARQ after the DRQ */
		if (x->arq == 1 && t - x->arq_at > 1.5) {
			if (x->arq_tries >= 3) {
				x->arq = 3;
				logm("lobby call %s: no answer to the ARQ from the server", x->key);
			} else {
				x->arq_tries++;
				x->arq_at = t;
				ep_ras(x, K_ARQ, x->arq_seq, !rs.wp_port);
			}
		}
		if (x->drq == 1 && t - x->drq_at > 1.5) {
			if (x->drq_tries >= 3) {
				x->drq = 2;
				logm("lobby call %s: no answer to the DRQ from the server", x->key);
			} else {
				x->drq_tries++;
				x->drq_at = t;
				ep_ras(x, K_DRQ, x->drq_seq, !rs.wp_port);
			}
		}
		struct flow *fl = x->fl;
		if (!fl) {
			if (x->drq != 1)
				x->used = 0;
			continue;
		}
		if (!x->setup_n) {   /* connected but no SETUP: 4 such links would hold every slot for IDLE_MAX (review 2026-12-11) */
			if (t - fl->born > 10)
				flow_abort(fl, "no SETUP within 10 s of the connection");
			continue;
		}
		if (!x->alerted && (x->arq >= 2 || t - x->t0 > 0.5)) {   /* the wallpad's ALERTING follows the server's ACF */
			x->alerted = 1;
			x->connect_at = t + 1.05;   /* and its CONNECT 1.05 s later, every call */
			ep_msg(x, &fl->c, K_W_ALERT, -1);
		}
		if (x->alerted && !x->connected && !x->bye && t >= x->connect_at)
			ep_connect(x);
		/* nobody answered and the station never ended the call (it vanished: nothing of its own is outstanding, so no
		 * retransmission notices): the ring sound must not go on for the 15 minutes of the idle limit. A real call
		 * rings well under a minute. */
		if (x->connected && x->answer == A_NONE && !x->bye && t - x->connect_at > 180)
			ep_bye(x, "nobody answered in 3 minutes");
		if (x->misc_at && t >= x->misc_at) {
			x->misc_at = 0;
			if (!x->bye)
				ep_msg(x, &fl->c, K_W_MISC, -1);
		}
		if (x->wrel_at && t >= x->wrel_at)
			ep_wrel_now(x);
		if (x->w_fin_at && t >= x->w_fin_at) {
			x->w_fin_at = 0;
			fl->r.fin_pending = 1;
		}
		if (x->bye == 1 && t - x->bye_at > 1.0)   /* no endSession (or RELEASE COMPLETE) from the station: release */
			ep_bye2(x);
		if (fl->r_dead && !x->w_end) {
			x->w_end = 1;
			if (x->answer == A_WALLPAD)
				ep_bye(x, "the wallpad stopped answering");
		}
		if (x->bye == 2 && t - x->bye_at > 15) {
			flow_abort(fl, "the station did not close after the release");
			continue;
		}
		output(fl, &fl->c);
		output(fl, &fl->r);
	}
}
