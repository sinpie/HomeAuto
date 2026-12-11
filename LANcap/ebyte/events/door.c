/* Intercom (receive side): the lobby door station calls the wallpad over H.323 (TCP 1720: TPKT + Q.931). SETUP from
 * the caller rings; INFORMATION "CONNECT"/"OPEN" from the wallpad = answered / door opened there; RELEASE COMPLETE,
 * FIN/RST or INTERCOM_MAX s without signalling = the call is over. Car alerts: TCP to the wallpad port 7001. */
#include "door.h"
#include "rec.h"
#include "ev.h"
#include "irelay.h"
#include "itpl.h"
#include "pkt.h"
#include "rlink.h"
#include "video.h"
#include "wallpad.h"
#include "hist.h"
#include "padx.h"
#include "wclock.h"
#include "../common/tstream.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct door DOOR;
int DOOR_MAX;
static struct { char st[17]; int idx; } didx[32];
static int ndidx;

/* signalling byte streams: "src:port>dst:port" => the bytes in sequence order (tstream) and what is not read yet */
struct flow {
	char key[64];
	struct buf buf;
	struct tstream ts;
	long at;
};
static struct flow *flows[17];
static int nflows;

static int wordch(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

void door_init(void)
{
	DOOR_MAX = cfg_int("INTERCOM_MAX", 180, 30);
	const char *d = cfg_or("INTERCOM_DOORS", "");
	char *s = strdup(d), *save = NULL;
	for (char *p = strtok_r(s, ",", &save); p; p = strtok_r(NULL, ",", &save)) {   /* ^(\w{1,16}):([0-2])$ */
		size_t n = 0;
		while (wordch((unsigned char)p[n]))
			n++;
		if (n < 1 || n > 16 || p[n] != ':' || p[n + 1] < '0' || p[n + 1] > '2' || p[n + 2])
			continue;
		p[n] = 0;
		int i;
		for (i = 0; i < ndidx; i++)
			if (!strcmp(didx[i].st, p))
				break;
		if (i == ndidx) {
			if (ndidx == 32)
				continue;
			ndidx++;
		}
		snprintf(didx[i].st, sizeof didx[i].st, "%s", p);
		didx[i].idx = p[n + 1] - '0';
	}
	free(s);
}

int door_idx(const char *station)
{
	int i;
	for (i = 0; i < ndidx; i++)
		if (!strcmp(didx[i].st, station))
			return didx[i].idx;
	return -1;
}

/* What kind of caller a station is, for the pads' one list of visits (Android tab, 2026-12-11): 1f (RING 1, lobby on
 * the ground floor), b1 (RING 2, the parking level), office (INTERCOM_OFFICE: stations of the management office or the
 * guard room, comma-separated), other (another home, anything else). */
const char *door_kind(const char *station)
{
	int i = door_idx(station);
	if (i == 1)
		return "1f";
	if (i == 2)
		return "b1";
	const char *o = cfg("INTERCOM_OFFICE");
	size_t n = strlen(station);
	while (o && *o && n) {
		const char *e = strchr(o, ',');
		size_t k = e ? (size_t)(e - o) : strlen(o);
		if (k == n && !memcmp(o, station, n))
			return "office";
		o = e ? e + 1 : NULL;
	}
	return "other";
}

static int by_station(const void *a, const void *b)
{
	return strcmp(*(const char *const *)a, *(const char *const *)b);
}

void door_idx_list(char *out, int n)   /* "9003=1, ..." sorted, or "" */
{
	const char *k[32];
	int i, at = 0;
	for (i = 0; i < ndidx; i++)
		k[i] = didx[i].st;
	qsort(k, (size_t)ndidx, sizeof k[0], by_station);
	out[0] = 0;
	for (i = 0; i < ndidx && at < n; i++)
		at += snprintf(out + at, (size_t)(n - at), "%s%s=%d", i ? ", " : "", k[i], door_idx(k[i]));
}

static struct flow *flow_get(const char *key, int make)
{
	int i;
	for (i = 0; i < nflows; i++)
		if (!strcmp(flows[i]->key, key))
			return flows[i];
	if (!make)
		return NULL;
	if (nflows >= 16) {   /* the longest idle one goes */
		int o = 0;
		for (i = 1; i < nflows; i++)
			if (flows[i]->at < flows[o]->at)
				o = i;
		buf_free(&flows[o]->buf);
		ts_free(&flows[o]->ts);
		free(flows[o]);
		flows[o] = flows[--nflows];
	}
	struct flow *f = calloc(1, sizeof *f);
	if (!f)
		abort();
	snprintf(f->key, sizeof f->key, "%s", key);
	flows[nflows++] = f;
	return f;
}

static void flow_del(const char *key)
{
	int i;
	for (i = 0; i < nflows; i++)
		if (!strcmp(flows[i]->key, key)) {
			buf_free(&flows[i]->buf);
			ts_free(&flows[i]->ts);
			free(flows[i]);
			flows[i] = flows[--nflows];
			return;
		}
}

/* the wallpad's signalling stream towards the caller still holds part of a message (relay_go waits for it) */
int flow_partial(const char *key)
{
	struct flow *f = flow_get(key, 0);
	return f && f->buf.len;
}

static void station_of(const unsigned char *cpn, int cl, char *out, size_t on)
{
	char num[64];
	int n = 0;
	if (cpn && cl > 1) {   /* calling party number: type/plan octet (and 3a if bit 8 is 0), then digits */
		int i;
		for (i = (cpn[0] & 0x80) ? 1 : 2; i < cl && n < 63; i++)
			if ((cpn[i] >= '0' && cpn[i] <= '9') || cpn[i] == '*' || cpn[i] == '#')
				num[n++] = (char)cpn[i];
	}
	num[n] = 0;
	/* "<building>*<station>#": only the station is kept; \*(\d{1,8})#?$ or ^(\d{1,8})#?$ */
	int end = n && num[n - 1] == '#' ? n - 1 : n, d = 0;
	while (d < end && num[end - 1 - d] >= '0' && num[end - 1 - d] <= '9')
		d++;
	if (d >= 1 && d <= 8 && end - d - 1 >= 0 && num[end - d - 1] == '*') {
		snprintf(out, on, "%.*s", d, num + end - d);
		return;
	}
	if (d >= 1 && d <= 8 && d == end) {
		snprintf(out, on, "%.*s", d, num);
		return;
	}
	snprintf(out, on, "?");
}

static void door_ring(const char *ck, struct seg *t, const unsigned char *cpn, int cl)
{
	char l[64];
	if (DOOR.on && !strcmp(DOOR.ck, ck))   /* the same call */
		return;
	if (RL && RL->state == RL_RELAY && strcmp(RL->ck, ck)) {   /* a panel talks: the new call rings on the wallpad only */
		logmsg("door: another call from %s while a panel has a call: left to the wallpad", t->sa);
		return;
	}
	if (DOOR.on) {
		char why[64];
		snprintf(why, sizeof why, "a new call from %s came in", t->sa);
		door_end(DOOR.ck, why);
	}
	char station[16];
	station_of(cpn, cl, station, sizeof station);
	memset(&DOOR, 0, sizeof DOOR);
	DOOR.on = 1;
	snprintf(DOOR.ck, sizeof DOOR.ck, "%s", ck);
	snprintf(DOOR.peer, sizeof DOOR.peer, "%s", t->sa);
	snprintf(DOOR.wp, sizeof DOOR.wp, "%s", t->da);
	snprintf(DOOR.station, sizeof DOOR.station, "%s", station);
	snprintf(DOOR.state, sizeof DOOR.state, "ring");
	DOOR.at = DOOR.last = mono_s();
	DOOR.epoch = wall_epoch();
	ST.door_calls++;
	if (RELAY_ON)
		relay_new(ck, t);
	int idx = door_idx(station);
	if (idx >= 0)
		logmsg("door: call from station %s (%s), RING|%d", station, t->sa, idx);
	else
		logmsg("door: call from station %s (%s), no RING index for it (INTERCOM_DOORS)", station, t->sa);
	snprintf(l, sizeof l, "ring,%s", station);
	store_set(T_DOOR, l, 0);
	if (idx >= 0) {
		snprintf(l, sizeof l, "RING|%d", idx);
		event(l, NULL);
	}
	DOOR.id = DOOR.epoch;
	rec_start(station, DOOR.epoch);   /* playbacks end first (Zcall) */
	if (rec_id())
		DOOR.id = rec_id();
	snprintf(l, sizeof l, "DOOR|ring|%s|%lld", station, DOOR.id);
	event(l, NULL);
	padx_caller();
	video_start();
}

void door_state(const char *ck, const char *state, const char *by, const struct conn *except)
{
	char l[96];
	if (!(DOOR.on && !strcmp(DOOR.ck, ck) && (strcmp(DOOR.state, state) || strcmp(DOOR.by, by))))
		return;
	/* The wallpad answered while a panel's answer was being prepared (nothing sent yet): the wallpad wins. */
	if (!strcmp(by, "wallpad") && RL && !strcmp(RL->ck, ck) && RL->state == RL_TAKING && !RL->take_sent)
		relay_cancel("LOST|wallpad", "the wallpad answered first");
	snprintf(DOOR.state, sizeof DOOR.state, "%s", state);
	snprintf(DOOR.by, sizeof DOOR.by, "%s", by);
	if (!strcmp(state, "open"))
		DOOR.opened = 1;
	logmsg("door: %s by the %s (station %s)", state, by, DOOR.station);
	snprintf(l, sizeof l, "%s,%s,%s", state, DOOR.station, by);
	store_set(T_DOOR, l, 0);
	snprintf(l, sizeof l, "DOOR|%s|%s|%s|%lld", state, DOOR.station, by, DOOR.id);
	event(l, except);
	/* Only the device that answered gets the call (user rule 2026-12-07): answered on the wallpad, the panels stop. */
	if (!strcmp(by, "wallpad")) {
		char why[48];
		snprintf(why, sizeof why, "answered on the %s", by);
		video_panels_end(why);   /* the pads' pictures end; the recording goes on */
	}
}

void door_end(const char *ck, const char *why)
{
	char l[64], st[16], ckc[32];
	long long id = DOOR.id;
	if (!(DOOR.on && !strcmp(DOOR.ck, ck)))
		return;
	logmsg("door: call from station %s over after %ld s (%s)", DOOR.station, mono_s() - DOOR.at, why);
	snprintf(st, sizeof st, "%s", DOOR.station);
	snprintf(ckc, sizeof ckc, "%s", ck);
	const char *outcome = DOOR.opened ? "open" : strcmp(DOOR.state, "ring") ? "talk" : "miss";
	hist_visit(DOOR.epoch, DOOR.station, outcome, *outcome == 'm' ? "-" : DOOR.by, DOOR.peer);
	DOOR.on = 0;
	if (RL && !strcmp(RL->ck, ckc))
		relay_end(ckc, why);
	store_set(T_DOOR, "idle", 0);
	rec_stop(DOOR.by, DOOR.opened);
	snprintf(l, sizeof l, "DOOR|end|%s|%lld", st, id);
	event(l, NULL);
	video_stop("call over");
}

void door_tick(void)
{
	if (DOOR.on && mono_s() - DOOR.last > DOOR_MAX) {
		char why[48], ck[32];
		snprintf(why, sizeof why, "no signalling for %d s", DOOR_MAX);
		snprintf(ck, sizeof ck, "%s", DOOR.ck);
		door_end(ck, why);
	}
}

static int has_sub(const unsigned char *h, int hl, const char *n, int nl)
{
	int i;
	for (i = 0; i + nl <= hl; i++)
		if (!memcmp(h + i, n, (size_t)nl))
			return 1;
	return 0;
}

/* one Q.931 message (H.225.0): protocol 08, call reference, message type, information elements */
static void q931(const unsigned char *m, int len, int to_wp, const char *ck, struct seg *t)
{
	const unsigned char *ie_cpn = NULL, *ie_uu = NULL;
	int cpn_l = 0, uu_l = 0, i;
	if (len < 3 || m[0] != 0x08)
		return;
	int crl = m[1] & 0x0f;
	if (len < 3 + crl)
		return;
	int type = m[2 + crl];
	for (i = 3 + crl; i < len;) {
		int id = m[i], h, l;
		if (id & 0x80) {   /* single-octet element */
			i++;
			continue;
		}
		if (id == 0x7e) {
			h = 3;
			l = i + 3 <= len ? (m[i + 1] << 8 | m[i + 2]) : 0;
		} else {
			h = 2;
			l = i + 2 <= len ? m[i + 1] : 0;
		}
		if (i + h > len)
			break;
		int avail = len - (i + h), got = l < avail ? l : avail;   /* substr is cut at the end */
		if (id == 0x6c) {
			ie_cpn = m + i + h;
			cpn_l = got;
		} else if (id == 0x7e) {
			ie_uu = m + i + h;
			uu_l = got;
		}
		i += h + l;
	}
	struct h323c *hc = h323_conn(ck);   /* reference messages of this call for the relay's templates */
	if (hc && type == 0x05 && to_wp && !hc->setup)
		h323_keep(&hc->setup, &hc->setup_len, m, len);
	if (hc && type == 0x07 && !to_wp && !hc->wconn)   /* the wallpad's Q.931 CONNECT (sent at once, every call) */
		h323_keep(&hc->wconn, &hc->wconn_len, m, len);
	int ours = RL && !strcmp(RL->ck, ck) && RL->state != RL_WATCH;   /* the relay has (or is taking) this call */
	if (type == 0x05 && to_wp) {   /* SETUP from the caller: it rings */
		door_ring(ck, t, ie_cpn, cpn_l);
	} else if (type == 0x7b) {   /* INFORMATION: the wallpad's own text commands inside the user-user element */
		if (!to_wp && has_sub(ie_uu, uu_l, "\x07" "CONNECT", 8)) {
			tpl_learn("CONNECT", m, len, ck);
			door_state(ck, "talk", "wallpad", NULL);   /* answered on the wallpad */
		} else if (!to_wp && has_sub(ie_uu, uu_l, "\x04" "OPEN", 5)) {
			tpl_learn("OPEN", m, len, ck);
			door_state(ck, "open", "wallpad", NULL);   /* door opened from the wallpad */
		} else {
			char *hx = malloc((size_t)uu_l * 2 + 1);
			if (!hx)
				abort();
			hex_enc(ie_uu, (size_t)uu_l, hx);
			logmsg("door: INFORMATION %s not understood: %s", to_wp ? "from the caller" : "from the wallpad", hx);
			free(hx);
		}
	} else if (type == 0x5a) {   /* RELEASE COMPLETE */
		if (!ours)
			tpl_learn(to_wp ? "RELC" : "RELW", m, len, ck);
		if (ours && to_wp)
			RL->c_released = 1;
		if (!(!to_wp && lk_ep_has(ck))) {
			char why[48];
			snprintf(why, sizeof why, "released by the %s", to_wp ? "caller" : "wallpad");
			door_end(ck, why);
		}
	} else if (type == 0x62) {   /* FACILITY: H.245 tunnelled (1.2-1.7 s after CONNECT, and the station's end of session just
		                      * before its RELEASE COMPLETE, INTERCOM_RELAY.md §5). Nothing to answer: the broker as the
		                      * endpoint answers it itself, a relayed call ends on the RELEASE COMPLETE that follows (seen
		                      * 2026-12-11 on a real call, logged as "not handled" before). */
		if (ours && to_wp)
			ST.caller_facility++;
	} else if (ours && to_wp && type != 0x07) {   /* the caller says something the relay does not answer yet */
		char hx[401];
		hex_enc(m, (size_t)(len < 200 ? len : 200), hx);
		logmsg("relay: Q.931 type %02x from the caller not handled: %s", type, hx);
	}
	if (DOOR.on && !strcmp(DOOR.ck, ck))
		DOOR.last = mono_s();
}

/* without the SYN, a signalling stream starts at a segment that begins with a TPKT header (or as much of one as a
 * short first piece holds) */
static int tpkt_start(const unsigned char *p, int len)
{
	return len >= 1 && p[0] == 3 && (len < 2 || p[1] == 0) && (len < 4 || ((unsigned)p[2] << 8 | p[3]) >= 8);
}

/* one TCP segment of a call's signalling connection (caller -> wallpad port 1720, or back) */
void h323_seg(struct seg *t, int from_apt)
{
	int to_wp = t->dp == H323_PORT;
	/* Relay on: the caller's side is read where it ARRIVES (apartment port), the wallpad's side on the wallpad port. */
	if (RELAY_ON && (to_wp ? !from_apt : from_apt))
		return;
	const char *wp = to_wp ? t->da : t->sa;
	if (wallpad_known() && strcmp(wp, WALLPAD))   /* not our wallpad's call */
		return;
	char key[64], ck[32];
	snprintf(key, sizeof key, "%s:%u>%s:%u", t->sa, t->sp, t->da, t->dp);
	if (to_wp)
		snprintf(ck, sizeof ck, "%s:%u", t->sa, t->sp);   /* the call, named by the caller's end */
	else
		snprintf(ck, sizeof ck, "%s:%u", t->da, t->dp);
	int taken = RL && !strcmp(RL->ck, ck) && (RL->state == RL_RELAY || RL->state == RL_CLOSING);
	relay_track(t, to_wp, ck);   /* also with the relay off: the templates are learned and checked from every call */
	/* After the relay took the call over, the wallpad's side is only tracked (its frames are dropped). */
	if (taken && !to_wp) {
		if (t->fl & 0x05)
			flow_del(key);
		return;
	}
	if ((t->fl & 0x02) && !t->plen) {   /* SYN: the stream's start is known */
		struct flow *f = flow_get(key, 1);
		f->at = mono_s();
		buf_clear(&f->buf);
		ts_syn(&f->ts, t->seq);
	}
	if (t->plen) {
		struct flow *f = flow_get(key, 1);
		f->at = mono_s();
		/* In sequence order: pieces that come early wait for the gap, repeats and overlaps are cut (the Perl daemon
		 * started again at any gap and took an earlier piece for a retransmission). */
		if (ts_push(&f->ts, t->seq, t->p, t->plen, tpkt_start, &f->buf)) {
			while (f->buf.len >= 4) {   /* TPKT: 03 00 <length 16 bit, header included> <Q.931 message> */
				const unsigned char *b = BUF_D(&f->buf);
				unsigned v = b[0], tl = (unsigned)b[2] << 8 | b[3];
				if (v != 3 || tl < 8) {
					char hx[33];
					hex_enc(b, f->buf.len < 16 ? f->buf.len : 16, hx);
					logmsg("door: signalling is not TPKT: %s", hx);
					buf_clear(&f->buf);
					ts_free(&f->ts);   /* read again from the next segment that starts a TPKT message */
					break;
				}
				if (f->buf.len < tl)
					break;
				unsigned char *m = malloc(tl - 4 + 1);
				if (!m)
					abort();
				memcpy(m, b + 4, tl - 4);
				buf_drop(&f->buf, tl);
				q931(m, (int)tl - 4, to_wp, ck, t);
				free(m);
			}
			if (f->buf.len > 8192)
				buf_clear(&f->buf);
		}
	}
	if (t->fl & 0x05) {   /* FIN or RST: the signalling connection is over */
		flow_del(key);
		/* the broker is the endpoint: the wallpad's leg ending is not the call's end (the relay's END says that) */
		if (!(!to_wp && lk_ep_has(ck)))
			door_end(ck, (t->fl & 0x04) ? "connection reset" : "connection closed");
	}
}

/* ---- car alerts: 16 header bytes, then ASCII "YYYYMMDDhhmm" + the plate's last 4 digits ---- */
static const char car_in_head[] = "00000000021201010014000002000001";
static struct { char v[64]; long t; } car_seen[64];
static int ncar;

/* the car connections' byte streams (to the wallpad's car port): alerts are 32-byte records, in any segmentation */
static struct cflow {
	char key[64];
	struct tstream ts;
	struct buf buf;
	long at;
} *cflows[8];
static int ncflows;

static void car_not_understood(const char *sa, const char *da, const unsigned char *p, size_t n)
{
	char *hx = malloc(n * 2 + 1);
	if (!hx)
		abort();
	hex_enc(p, n, hx);
	logmsg("car port: message not understood (%s > %s): %s", sa, da, hx);
	free(hx);
}

static void cflow_del(int i)
{
	ts_free(&cflows[i]->ts);
	buf_free(&cflows[i]->buf);
	free(cflows[i]);
	cflows[i] = cflows[--ncflows];
}

static void car_record(const unsigned char *p);

void car_seg(struct seg *t)
{
	int i;
	if (!t->plen && !(t->fl & 0x05))
		return;
	if (wallpad_known() && strcmp(t->da, WALLPAD))
		return;
	char key[64];
	snprintf(key, sizeof key, "%s:%u>%s:%u", t->sa, t->sp, t->da, t->dp);
	struct cflow *f = NULL;
	for (i = 0; i < ncflows; i++)
		if (!strcmp(cflows[i]->key, key))
			f = cflows[i];
	if (!f && t->plen) {
		if (ncflows >= 8) {   /* the longest idle one goes */
			int o = 0;
			for (i = 1; i < ncflows; i++)
				if (cflows[i]->at < cflows[o]->at)
					o = i;
			cflow_del(o);
		}
		f = calloc(1, sizeof *f);
		if (!f)
			abort();
		snprintf(f->key, sizeof f->key, "%s", key);
		cflows[ncflows++] = f;
	}
	if (!f)
		return;
	f->at = mono_s();
	if (t->plen && ts_push(&f->ts, t->seq, t->p, t->plen, NULL, &f->buf)) {
		while (f->buf.len >= 32) {   /* 16 header bytes, then 16 ASCII digits */
			const unsigned char *r = BUF_D(&f->buf);
			int ok = 1;
			for (i = 16; ok && i < 32; i++)
				ok = r[i] >= '0' && r[i] <= '9';
			if (!ok) {
				car_not_understood(t->sa, t->da, r, f->buf.len);
				buf_clear(&f->buf);
				ts_free(&f->ts);   /* read again from the next segment */
				break;
			}
			car_record(r);
			buf_drop(&f->buf, 32);
		}
	}
	if (t->fl & 0x05) {   /* the connection is over: what is left was not a whole alert */
		if (f->buf.len)
			car_not_understood(t->sa, t->da, BUF_D(&f->buf), f->buf.len);
		for (i = 0; i < ncflows; i++)
			if (cflows[i] == f) {
				cflow_del(i);
				break;
			}
	}
}

static void car_record(const unsigned char *p)
{
	int i;
	const char *a = (const char *)p + 16;
	char head[33], v[64], l[48];
	hex_enc(p, 16, head);
	const char *kind = !strcmp(head, car_in_head) ? "in" : "?";
	snprintf(v, sizeof v, "%s,%.4s-%.2s-%.2sT%.2s:%.2s,%.4s", kind, a, a + 4, a + 6, a + 8, a + 10, a + 12);
	long now = mono_s();
	for (i = 0; i < ncar;)
		if (now - car_seen[i].t > 600)
			car_seen[i] = car_seen[--ncar];
		else
			i++;
	for (i = 0; i < ncar; i++)
		if (!strcmp(car_seen[i].v, v))   /* a TCP retransmission is not a new car */
			return;
	if (ncar < 64) {
		snprintf(car_seen[ncar].v, sizeof car_seen[0].v, "%s", v);
		car_seen[ncar++].t = now;
	}
	ST.cars++;
	hist_car(kind, a + 12);
	if (*kind == '?')
		logmsg("car: %s (header %s not seen before: entering or leaving is not known)", v, head);
	else
		logmsg("car: %s", v);
	store_set(T_CAR, v, 1);
	snprintf(l, sizeof l, "CAR|%s|%.2s:%.2s|%.4s", kind, a + 8, a + 10, a + 12);
	event(l, NULL);
}
