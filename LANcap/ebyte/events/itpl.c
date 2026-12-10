/* Message templates of the intercom relay (header of lancap-events "Message templates"). */
#include "itpl.h"
#include "door.h"
#include "ev.h"
#include "irelay.h"
#include "persist.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const KINDS[4] = { "CONNECT", "OPEN", "RELC", "RELW" };   /* sorted: the file's order */
static struct {
	int on;
	unsigned char *tpl, *ref;
	int tl, rl;
	long conf;
} T[4];
static char itpl_file[512];
static int tpl_dirty;

static int kind_idx(const char *k)
{
	int i;
	for (i = 0; i < 4; i++)
		if (!strcmp(KINDS[i], k))
			return i;
	return -1;
}

void itpl_init(void)
{
	snprintf(itpl_file, sizeof itpl_file, "%s", cfg_or("INTERCOM_FILE", "/var/lib/lancap/intercom.conf"));
}

struct tl_ctx {
	char *k[16], *v[16];
	int n;
};

static int tpl_line(char *l, void *ctx)   /* ^([A-Z_]+)=([0-9a-f]*)\s*$ */
{
	struct tl_ctx *c = ctx;
	char *e = strchr(l, '=');
	if (!e || e == l)
		return 0;
	for (char *p = l; p < e; p++)
		if (!((*p >= 'A' && *p <= 'Z') || *p == '_'))
			return 0;
	char *v = e + 1, *p = v;
	while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'))
		p++;
	for (char *q = p; *q; q++)
		if (!(*q == ' ' || *q == '\t' || *q == '\r' || *q == '\f' || *q == '\v'))
			return 0;
	*e = 0;
	*p = 0;
	int i;
	for (i = 0; i < c->n; i++)
		if (!strcmp(c->k[i], l))
			break;
	if (i == c->n) {
		if (c->n == 16)
			return 0;
		c->k[c->n] = strdup(l);
		c->v[c->n++] = NULL;
	}
	free(c->v[i]);
	c->v[i] = strdup(v);
	return 0;
}

static const char *tl_get(struct tl_ctx *c, const char *k)
{
	int i;
	for (i = 0; i < c->n; i++)
		if (!strcmp(c->k[i], k))
			return c->v[i];
	return NULL;
}

static int pairs(const char *s, int lo, int hi)   /* ^(?:[0-9a-f]{2}){lo,hi}$ */
{
	size_t n = s ? strlen(s) : 0;
	return s && n % 2 == 0 && (int)n / 2 >= lo && (int)n / 2 <= hi;
}

void tpl_load(void)
{
	struct tl_ctx c;
	int i;
	memset(&c, 0, sizeof c);
	if (read_lines(itpl_file, tpl_line, &c) < 0)
		return;
	for (i = 0; i < 4; i++) {
		char k[16];
		snprintf(k, sizeof k, "TPL_%s", KINDS[i]);
		const char *tp = tl_get(&c, k);
		snprintf(k, sizeof k, "REF_%s", KINDS[i]);
		const char *rp = tl_get(&c, k);
		if (!pairs(tp, 3, 600) || !pairs(rp, 3, 1500))
			continue;
		snprintf(k, sizeof k, "CONF_%s", KINDS[i]);
		const char *cf = tl_get(&c, k);
		T[i].on = 1;
		T[i].tl = (int)strlen(tp) / 2;
		T[i].rl = (int)strlen(rp) / 2;
		T[i].tpl = malloc((size_t)T[i].tl);
		T[i].ref = malloc((size_t)T[i].rl);
		if (!T[i].tpl || !T[i].ref)
			abort();
		hex_dec(tp, strlen(tp), T[i].tpl);
		hex_dec(rp, strlen(rp), T[i].ref);
		T[i].conf = cf ? perl_num(cf) : 0;
	}
	for (i = 0; i < c.n; i++) {
		free(c.k[i]);
		free(c.v[i]);
	}
	struct buf b = { 0 };
	int any = 0;
	for (i = 0; i < 4; i++)
		if (T[i].on)
			buf_addf(&b, "%s%s (confirmed %ldx)", any++ ? ", " : "", KINDS[i], T[i].conf);
	if (any)
		logmsg("relay: templates loaded: %s", buf_cstr(&b));
	buf_free(&b);
}

static void tpl_write(void)   /* a call's messages (the caller's SETUP holds the building number): root only */
{
	struct buf b = { 0 };
	int i;
	for (i = 0; i < 4; i++) {
		if (!T[i].on)
			continue;
		char *th = malloc((size_t)T[i].tl * 2 + 1), *rh = malloc((size_t)T[i].rl * 2 + 1);
		if (!th || !rh)
			abort();
		hex_enc(T[i].tpl, (size_t)T[i].tl, th);
		hex_enc(T[i].ref, (size_t)T[i].rl, rh);
		buf_addf(&b, "TPL_%s=%s\nREF_%s=%s\nCONF_%s=%ld\n", KINDS[i], th, KINDS[i], rh, KINDS[i], T[i].conf > 9 ? 9 : T[i].conf);
		free(th);
		free(rh);
	}
	save_file(itpl_file, b.len ? (const char *)BUF_D(&b) : "", b.len, "intercom templates");
	buf_free(&b);
}

/* Saved after the call: the rw window and sync of the partition held the loop while the call's lines were going. */
void tpl_save_due(void)
{
	if (!tpl_dirty || DOOR.on || relay_busy())
		return;
	tpl_dirty = 0;
	tpl_write();
}

void tpl_write_if_dirty(void)
{
	if (tpl_dirty)
		tpl_write();
}

static long find(const unsigned char *h, long hl, const unsigned char *n, long nl, long from)   /* Perl index() */
{
	long i;
	if (from < 0)
		from = 0;
	for (i = from; i + nl <= hl; i++)
		if (!memcmp(h + i, n, (size_t)nl))
			return i;
	return -1;
}


/* The bytes that differ between that call's reference message and this call's are put into the old template: each
 * run of differing bytes is looked for through a window of at least 8 bytes (the centred position first); a field the
 * template does not hold is left alone. Then the call reference of the Q.931 header. */
unsigned char *tpl_fill(const unsigned char *tpl, int tl, const unsigned char *oref, const unsigned char *nref, int L, int nl,
			int flip, int *outlen)
{
	if (!(L == nl && L >= 4 && tl >= 4))
		return NULL;
	unsigned char *out = malloc((size_t)tl), *cur = malloc((size_t)L);
	if (!out || !cur)
		abort();
	memcpy(out, tpl, (size_t)tl);
	memcpy(cur, oref, (size_t)L);
	long i = 0;
	while (i < L) {
		if (oref[i] == nref[i]) {
			i++;
			continue;
		}
		long a = i, b = i;
		while (b < L && oref[b] != nref[b])
			b++;
		i = b;
		long n = b - a >= 8 ? b - a : L < 8 ? L : 8;
		long lo = b - n < 0 ? 0 : b - n, hi = a + n > L ? L - n : a;
		/* The order the windows are tried in is the Perl daemon's, not the one its comment says: its sort block
		 * reads the run's own lexical $a/$b (start, end) instead of the elements, so the comparison is the same
		 * constant (-1: the centre c is never after the run's start) for every pair and Perl's merge sort leaves
		 * the positions in a fixed scrambled order. Only lists of 1..8 positions occur (a run of 8+ bytes has one
		 * position, a shorter one at most 8); the orders below are what Perl 5 gives for them (events/tests checks
		 * the result against the daemon's own tpl_fill). */
		static const signed char ORD[8][8] = {
			{ 0 }, { 0, 1 }, { 0, 2, 1 }, { 0, 2, 1, 3 }, { 0, 4, 2, 1, 3 }, { 0, 4, 2, 5, 1, 3 }, { 0, 4, 2, 6, 1, 5, 3 },
			{ 0, 4, 2, 6, 1, 5, 3, 7 },
		};
		long m = hi - lo + 1, s = -1;
		for (long k = 0; k < m && m <= 8; k++) {
			long x = lo + ORD[m - 1][k];
			if (find(out, tl, cur + x, n, 0) >= 0) {
				s = x;
				break;
			}
		}
		if (m > 8)   /* cannot happen (see above); the plain order then */
			for (long x = lo; x <= hi && s < 0; x++)
				if (find(out, tl, cur + x, n, 0) >= 0)
					s = x;
		if (s < 0)
			continue;
		unsigned char *os = malloc((size_t)n), *ns = malloc((size_t)n);
		if (!os || !ns)
			abort();
		memcpy(os, cur + s, (size_t)n);
		memcpy(ns, nref + s, (size_t)n);
		for (long p = find(out, tl, os, n, 0); p >= 0; p = find(out, tl, os, n, p + n))
			memcpy(out + p, ns, (size_t)n);
		memcpy(cur + s, ns, (size_t)n);
		free(os);
		free(ns);
	}
	int crl = nref[1] & 0x0f;   /* Q.931 header: 08, call reference length, call reference */
	if (crl && crl == (tpl[1] & 0x0f) && tl > 2 + crl) {
		memcpy(out + 2, nref + 2, (size_t)crl);
		if (flip)
			out[2] ^= 0x80;
	}
	free(cur);
	*outlen = tl;
	return out;
}

void tpl_learn(const char *kind, const unsigned char *m, int len, const char *ck)
{
	int k = kind_idx(kind), save = 1, pl = 0;
	if (!(DOOR.on && !strcmp(DOOR.ck, ck)))   /* only the call now (not a late resend after a call the relay ended) */
		return;
	struct h323c *hc = h323_conn(ck);
	if (!hc)
		return;
	if (!hc->wconn) {
		logmsg("relay: %s seen without its reference message in this call: not learned", kind);
		return;
	}
	if (T[k].on) {
		save = T[k].conf > 0;   /* a confirmed one is replaced on disk; an unconfirmed one only in memory */
		unsigned char *p = tpl_fill(T[k].tpl, T[k].tl, T[k].ref, hc->wconn, T[k].rl, hc->wconn_len, !strcmp(kind, "RELC"), &pl);
		if (!p && T[k].conf) {   /* another layout (e.g. another station): keep the confirmed one, do not learn this */
			logmsg("relay: %s of this call has a reference of another length: the confirmed template is kept", kind);
			return;
		}
		if (p && pl == len && !memcmp(p, m, (size_t)len)) {
			T[k].conf++;
			logmsg("relay: the %s template predicted this call's message exactly (confirmed %ldx)", kind, T[k].conf);
			if (T[k].conf == 1)   /* the first confirmation survives a restart; later ones are only counted */
				tpl_dirty = 1;
			free(p);
			return;
		}
		char *eh = malloc(401), *gh = malloc(401);
		if (!eh || !gh)
			abort();
		hex_enc(p ? p : (const unsigned char *)"", p ? (size_t)(pl < 200 ? pl : 200) : 0, eh);
		hex_enc(m, (size_t)(len < 200 ? len : 200), gh);
		logmsg("relay: the %s template did not predict this call's message%s: expected %s got %s; learned again (unconfirmed)",
		       kind, p ? "" : " (reference length differs)", eh, gh);
		free(eh);
		free(gh);
		free(p);
		free(T[k].tpl);
		free(T[k].ref);
	} else {
		logmsg("relay: %s template learned (not confirmed yet: needs one more call)", kind);
	}
	T[k].on = 1;
	T[k].tpl = malloc((size_t)len);
	T[k].ref = malloc((size_t)hc->wconn_len);
	if (!T[k].tpl || !T[k].ref)
		abort();
	memcpy(T[k].tpl, m, (size_t)len);
	memcpy(T[k].ref, hc->wconn, (size_t)hc->wconn_len);
	T[k].tl = len;
	T[k].rl = hc->wconn_len;
	T[k].conf = 0;
	if (save)
		tpl_dirty = 1;
}

unsigned char *tpl_make(const char *kind, struct h323c *hc, int *len, const char **why)
{
	int k = kind_idx(kind);
	if (!(T[k].on && T[k].conf >= 1)) {
		*why = "notlearned";
		return NULL;
	}
	if (!hc || !hc->wconn) {
		*why = "notseen";
		return NULL;
	}
	unsigned char *m = tpl_fill(T[k].tpl, T[k].tl, T[k].ref, hc->wconn, T[k].rl, hc->wconn_len, !strcmp(kind, "RELC"), len);
	if (!m)
		*why = "format";
	return m;
}

/* RELEASE COMPLETE: the confirmed template, else a plain one (call reference + cause "normal clearing"). The plain one
 * is the one exception to "only confirmed templates": ending is never refused. */
unsigned char *release_msg(const char *kind, struct h323c *hc, int *len)
{
	const char *why;
	unsigned char *m = tpl_make(kind, hc, len, &why);
	if (m)
		return m;
	const unsigned char *ref = !hc ? NULL : !strcmp(kind, "RELC") ? hc->setup : hc->wconn;
	int rl = !hc ? 0 : !strcmp(kind, "RELC") ? hc->setup_len : hc->wconn_len;
	int crl = ref && rl > 1 ? ref[1] & 0x0f : 0;
	int have = ref && rl > 2 ? (rl - 2 < crl ? rl - 2 : crl) : 0;
	m = malloc((size_t)(2 + have + 5));
	if (!m)
		abort();
	m[0] = 0x08;
	m[1] = (unsigned char)crl;
	if (have)
		memcpy(m + 2, ref + 2, (size_t)have);
	memcpy(m + 2 + have, "\x5a\x08\x02\x80\x90", 5);
	*len = 2 + have + 5;
	return m;
}

unsigned char *tpkt(const unsigned char *m, int len, int *outlen)
{
	unsigned char *o = malloc((size_t)len + 4);
	if (!o)
		abort();
	o[0] = 3;
	o[1] = 0;
	put16(o + 2, (uint16_t)(len + 4));
	memcpy(o + 4, m, (size_t)len);
	*outlen = len + 4;
	return o;
}

void tpl_status(struct buf *out)
{
	int i, any = 0;
	for (i = 0; i < 4; i++)
		if (T[i].on) {
			if (T[i].conf)
				buf_addf(out, "%s%s confirmed %ldx", any++ ? ", " : "", KINDS[i], T[i].conf);
			else
				buf_addf(out, "%s%s not confirmed", any++ ? ", " : "", KINDS[i]);
		}
	if (!any)
		buf_adds(out, "none learned yet");
}
