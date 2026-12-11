/* lancap-relay: the lobby call endpoint's messages: script messages filled in for a call, H.245 master/slave,
 * Q.931 type, the RAS messages of a call (ARQ/DRQ to the server, ACF/DCF to the wallpad) */
#include "state.h"
#include "learned.h"
#include "ras.h"
#include "ep_msg.h"
#include "tpl.h"

/* script message k for this call: the identifiers (every place), the call reference (its flag as in the script);
 * the same as fill() in tests/call_script.py (a template: tpl_apply first) */
size_t ep_fill(const struct cx *x, int k, unsigned char *o)
{
	size_t n = x->sc->n[k];
	memcpy(o, x->sc->m[k], n);
	if (x->tpl) {   /* another station's script: this station's values (tpl.c), before the call's (so that
			 * the identifiers, random, are never touched); in a RAS frame the payload only */
		size_t from = 0, ihl, un;
		if (k >= K_ARQ) {
			const unsigned char *pl = udp_of(o, n, &ihl, &un);
			from = pl ? (size_t)(pl - o) : n;
		}
		tpl_apply(x, o, from, n);
	}
	for (int j = 0; j < 2; j++) {
		const unsigned char *old = x->sc->m[K_SETUP] + x->sc->ids[j], *nw = x->setup + x->sc->ids[j];
		for (size_t i = 0; i + 16 <= n;)
			if (!memcmp(o + i, old, 16)) {
				memcpy(o + i, nw, 16);
				i += 16;
			} else
				i++;
	}
	if (k < K_ARQ) {
		o[2] = (unsigned char)((x->sc->m[k][2] & 0x80) | (x->setup[2] & 0x7f));
		o[3] = x->setup[3];
	}
	return n;
}

/* a RAS frame of the script with this call's values, sent on port pi */
int ep_ras(const struct cx *x, int k, uint16_t seq, int pi)
{
	unsigned char f[SC_MAX];
	if (!splice_active())   /* bridged, the guard tripped or the wallpad unknown: the relay sends nothing of its own */
		return -1;
	size_t len = ep_fill(x, k, f), ihl, n;
	unsigned char *pl = (unsigned char *)udp_of(f, len, &ihl, &n);
	size_t off = k == K_DRQ || k == K_DCF ? 1 : 2;
	if (!pl || n < off + 2)
		return -1;
	pl[off] = seq >> 8;
	pl[off + 1] = seq & 0xff;
	if (k == K_ARQ || k == K_DRQ) {   /* the wallpad's call reference value, next to the conference identifier */
		unsigned char wo[2] = { x->sc->m[K_SETUP][2] | 0x80, x->sc->m[K_SETUP][3] }, wn[2] = { x->setup[2] | 0x80, x->setup[3] };
		unsigned char *p = memmem(pl, n, x->setup + x->sc->ids[0], 16);
		if (p) {
			if (p - pl >= 2 && !memcmp(p - 2, wo, 2))
				memcpy(p - 2, wn, 2);
			if (p + 18 <= pl + n && !memcmp(p + 16, wo, 2))
				memcpy(p + 16, wn, 2);
		}
	}
	return ras_tx(f, len, pi);
}

int ep_is(const struct cx *x, int k, const unsigned char *m, size_t n, size_t tail)   /* tail: last bytes not compared */
{
	unsigned char e[SC_MAX];
	if (n != x->sc->n[k])
		return 0;
	ep_fill(x, k, e);
	return !memcmp(e, m, n - tail);
}

int ep_put(struct leg *l, const unsigned char *m, size_t n)   /* one TPKT message to send on leg l */
{
	if (l->fin_pending || l->len + n + 4 > BUFSZ)
		return -1;
	unsigned char *b = l->buf + l->len;
	b[0] = 3; b[1] = 0;
	b[2] = (unsigned char)((n + 4) >> 8); b[3] = (unsigned char)((n + 4) & 0xff);
	memcpy(b + 4, m, n);
	l->len += n + 4;
	return 0;
}

/* script message k on leg l; last >= 0: the master/slave number (MSD) or the decision byte (MSDAck) */
int ep_msg(struct cx *x, struct leg *l, int k, long last)
{
	unsigned char m[SC_MAX];
	size_t n = ep_fill(x, k, m);
	if (k == K_W_MSD || k == K_S_MSD) {
		m[n - 2] = (unsigned char)(last >> 8);
		m[n - 1] = (unsigned char)(last & 0xff);
	} else if (last >= 0)
		m[n - 1] = (unsigned char)last;
	if (ep_put(l, m, n) < 0) {
		logm("lobby call %s: %s not sent (closing or buffer full)", x->key, k_name[k]);
		return -1;
	}
	return 0;
}

void ep_msg_w(struct cx *x, int k, long last)   /* to the wallpad, while it has its side of the call */
{
	if (x->fl && !x->w_rel && !x->fl->r_dead)
		ep_msg(x, &x->fl->r, k, last);
}

/* H.245 master/slave determination (terminal types are equal): 1 local is master, 0 slave, -1 indeterminate */
int msd_master(uint32_t local, uint32_t remote)
{
	uint32_t d = (remote - local) & 0xffffff;
	return d == 0 || d == 0x800000 ? -1 : d < 0x800000;
}

/* an MSD of this call whose number has another length than the script's 2 octets (H.245 allows 1 to 3): its number,
 * else -1. The script's PDU ends "01 00 <terminal type> 40 hh ll"; the PDU is the message's last bytes, its length
 * byte before it. */
long msd_any(const struct cx *x, int k, const unsigned char *m, size_t n)
{
	const unsigned char *t = x->sc->m[k];
	size_t tn = x->sc->n[k];
	if (tn < 6 || q931_type(m, n) != 0x62)
		return -1;
	for (int o = 1; o <= 3; o++) {
		size_t pl = 4 + (size_t)o;
		if (n < pl + 1 || m[n - pl - 1] != pl)
			continue;
		const unsigned char *p = m + n - pl;
		if (memcmp(p, t + tn - 6, 3) || p[3] != (unsigned char)((o - 1) << 6))
			continue;
		long v = 0;
		for (int i = 0; i < o; i++)
			v = v << 8 | p[4 + i];
		return v;
	}
	return -1;
}

int q931_type(const unsigned char *m, size_t n)
{
	size_t crl = n >= 2 ? (size_t)(m[1] & 15) : 99;
	return n >= 3 + crl && m[0] == 0x08 ? m[2 + crl] : -1;
}

/* the wallpad's ARQ/DRQ for a call the broker is the endpoint of: answered here (ACF/DCF with its number) */
int ep_ras_wallpad(const unsigned char *pl, size_t n)
{
	int c = pl[0] >> 2;
	if (c != 9 && c != 15)   /* ARQ, DRQ */
		return 0;
	for (int i = 0; i < MAXCX; i++) {
		struct cx *x = &cxs[i];
		if (!x->used || !x->setup_n || !memmem(pl, n, x->setup + x->sc->ids[1], 16))
			continue;
		size_t off = c == 15 ? 1 : 2;
		if (n < off + 2)
			return 0;
		/* not answered (no splice, frame not built): passed on as usual rather than swallowed (review 2026-12-11) */
		return ep_ras(x, c == 9 ? K_ACF : K_DCF, (uint16_t)(pl[off] << 8 | pl[off + 1]), rs.wp_port) == 0;
	}
	return 0;
}

/* the server's answer to the broker's ARQ (ACF/ARJ) or DRQ (DCF/DRJ) */
int ep_ras_reply(const unsigned char *pl, size_t n)
{
	int c = pl[0] >> 2;
	if (c != 10 && c != 11 && c != 16 && c != 17)
		return 0;
	size_t off = c >= 16 ? 1 : 2;
	if (n < off + 2)
		return 0;
	uint16_t seq = (uint16_t)(pl[off] << 8 | pl[off + 1]);
	for (int i = 0; i < MAXCX; i++) {
		struct cx *x = &cxs[i];
		if (!x->used)
			continue;
		if (c <= 11 && x->arq && seq == x->arq_seq) {
			if (x->arq == 1) {
				x->arq = c == 10 ? 2 : 3;
				if (c == 11)
					logm("lobby call %s: the server rejected the ARQ (ARJ); the call goes on", x->key);
			}
			return 1;
		}
		if (c >= 16 && x->drq && seq == x->drq_seq) {
			if (x->drq == 1 && c == 17)
				logm("lobby call %s: the server rejected the DRQ (DRJ)", x->key);
			x->drq = 2;
			return 1;
		}
	}
	return 0;
}
