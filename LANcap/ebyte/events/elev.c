/* Elevator decoding: the wallpad's requests and the server's replies seen on the wire (ELEVATOR_PROTOCOL.md). */
#include "elev.h"
#include "wclock.h"
#include "ev.h"
#include "padlink.h"
#include "persist.h"
#include "poll.h"
#include "rlink.h"
#include "sides.h"
#include "wallpad.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

char WP_IP[16], WP_MAC[18], SRV_IP[16], HOP_MAC[18];
unsigned char STATUS_REQ[13];
int HAVE_REQ;
char CUR_SMAC[18], CUR_DMAC[18];
int LAN_REPLY;
long CALL_UNTIL, LAST_WP_CONN = NEVER, WP_VIEW = NEVER, LAST_CHANGE = NEVER;
static long long move_epoch;   /* when the car's floor or direction last changed (wall clock, 0 = not seen since the start) */
static int move_floor, move_dir, seen_floor, seen_dir;

static void to_all(const char *l)   /* every pad (v1 and v2): ELEVLAST is not a broker topic */
{
	struct conn *list[CONN_SNAP];
	int n = conns_snapshot(list);
	for (int i = 0; i < n; i++)
		send_to(list[i], l);
}

int elev_last_move(long long *epoch, int *floor, int *dir)
{
	*epoch = move_epoch;
	*floor = move_floor;
	*dir = move_dir;
	return move_epoch > 0;
}
char CALL_DIR = 'D';
int GOT_STATUS, CALL_WAIT;
int HOME_DEF;
long HOME;
char HOME_STR[24], HOME_SRC[48];
char LEARN_FILE[512];
/* LEARN_WAIT (user 2026-12-16): the wallpad's address and MAC are learned, and changed, only when a new value lasts this
 * many seconds: seen first, seen again that long later, the learned value not seen in between (a restarting wallpad
 * announces its default address for a second). 0: at once from the wallpad's request (as before). */
static int LEARN_WAIT;
static struct {
	int on, tpl;
	char ip[16], mac[18], sip[16], hop[18];
	unsigned char req[13];
	long first, last;
	int said_short;
} cand;
static int arrive_streak, home_streak;
static char last_key[32];
static char last_odd[64];   /* last status reply logged as "not a plain floor number" */

static int is_int_str(const char *s)   /* ^-?\d+$ */
{
	if (*s == '-')
		s++;
	return is_digits(s);
}

void elev_init(void)
{
	LEARN_WAIT = cfg_int("LEARN_WAIT", 0, 0);
	const char *h = cfg_or("HOME_FLOOR", "");
	if (is_int_str(h)) {
		HOME_DEF = 1;
		HOME = perl_num(h);
		snprintf(HOME_STR, sizeof HOME_STR, "%s", h);
		snprintf(HOME_SRC, sizeof HOME_SRC, "config");
	}
	CALL_WAIT = cfg_int("CALL_WAIT", 180, 10);
	arrive_streak = cfg_int("ARRIVE_STREAK", 4, 2);
	snprintf(LEARN_FILE, sizeof LEARN_FILE, "%s", cfg_or("LEARN_FILE", "/var/lib/lancap/learned.conf"));
}

int wp_viewing(void)   /* the wallpad's elevator screen is open (broker links only) */
{
	return links_on() && mono_s() - WP_VIEW < 30;
}

void home_from_wallpad(const char *ip)
{
	unsigned a, b, c, d;
	char tail;
	int dotted = sscanf(ip, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) == 4;
	if (!HOME_DEF || (strcmp(HOME_SRC, "config") && dotted && HOME != (long)c)) {
		const char *p = strchr(ip, '.');
		p = p ? strchr(p + 1, '.') : NULL;
		long v = p ? perl_num(p + 1) : 0;
		HOME_DEF = 1;
		HOME = v;
		snprintf(HOME_STR, sizeof HOME_STR, "%ld", v);
		snprintf(HOME_SRC, sizeof HOME_SRC, "third number of the wallpad address");
		logmsg("home floor %s (guess: %s)", HOME_STR, HOME_SRC);
	}
}

void call_set_wait(char d)   /* a call was accepted or seen: every panel learns it */
{
	char v[16], l[32];
	CALL_UNTIL = mono_s() + CALL_WAIT;
	CALL_DIR = d;
	snprintf(v, sizeof v, "wait,%c", d);
	store_set(T_CALL, v, 0);
	snprintf(l, sizeof l, "ELEV|0|%d|1", d == 'D' ? -1 : 1);
	event(l, NULL);
}

void call_tick(void)
{
	if (!(CALL_UNTIL && CALL_UNTIL <= mono_s()))
		return;
	CALL_UNTIL = 0;
	logmsg("call: no arrival at our floor seen within %ds, the call no longer counts as waiting", CALL_WAIT);
	store_set(T_CALL, "idle", 0);
}

/* ---- learned set (survives a reboot; written only when a value changed) ---- */
static int dotted4(const char *s)   /* ^\d+\.\d+\.\d+\.\d+$ */
{
	int i;
	for (i = 0; i < 4; i++) {
		if (!(*s >= '0' && *s <= '9'))
			return 0;
		while (*s >= '0' && *s <= '9')
			s++;
		if (i < 3 && *s++ != '.')
			return 0;
	}
	return *s == 0;
}

static int macfmt(const char *s)   /* ^[0-9a-f]{2}(?::[0-9a-f]{2}){5}$ */
{
	int i;
	for (i = 0; i < 17; i++) {
		char c = s[i];
		if (i % 3 == 2) {
			if (c != ':')
				return 0;
		} else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
			return 0;
		}
	}
	return s[17] == 0;
}

static int learned_valid(const char *ip, const char *mac, const char *sip, const char *hop, const unsigned char *req, int rl)
{
	if (!req || rl != 13 || req[0] != 0x2f || req[12] != 0xff)
		return 0;
	if (!ip || !sip || !dotted4(ip) || !dotted4(sip))
		return 0;
	if (!mac || !hop || !macfmt(mac) || !macfmt(hop))
		return 0;
	return 1;
}

struct lv {
	char wp_ip[64], wp_mac[64], srv_ip[64], hop_mac[64], req[64];
	int has[5];
};

static int learned_line(char *l, void *ctx)   /* ^([A-Z_]+)=([0-9a-f.:]+)\s*$ */
{
	struct lv *v = ctx;
	char *e = strchr(l, '=');
	if (!e || e == l)
		return 0;
	for (char *p = l; p < e; p++)
		if (!((*p >= 'A' && *p <= 'Z') || *p == '_'))
			return 0;
	*e = 0;
	char *val = e + 1, *p = val;
	while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || *p == '.' || *p == ':')
		p++;
	if (p == val)
		return 0;
	for (char *q = p; *q; q++)
		if (!(*q == ' ' || *q == '\t' || *q == '\r' || *q == '\f' || *q == '\v'))
			return 0;
	*p = 0;
	if (strlen(val) >= 64)
		return 0;
	static const char *const keys[] = { "WP_IP", "WP_MAC", "SRV_IP", "HOP_MAC", "REQ" };
	char *dst[] = { v->wp_ip, v->wp_mac, v->srv_ip, v->hop_mac, v->req };
	for (int i = 0; i < 5; i++)
		if (!strcmp(l, keys[i])) {
			strcpy(dst[i], val);
			v->has[i] = 1;
		}
	return 0;
}

void load_learned(void)
{
	struct lv v;
	unsigned char req[13];
	int rl = 0;
	memset(&v, 0, sizeof v);
	if (read_lines(LEARN_FILE, learned_line, &v) < 0)
		return;
	if (v.has[4] && strlen(v.req) == 26 && hex_dec(v.req, 26, req) == 13)
		rl = 13;
	if (!learned_valid(v.has[0] ? v.wp_ip : NULL, v.has[1] ? v.wp_mac : NULL, v.has[2] ? v.srv_ip : NULL,
			   v.has[3] ? v.hop_mac : NULL, rl ? req : NULL, rl)) {
		logmsg("poll: ignoring %s (not valid)", LEARN_FILE);
		return;
	}
	snprintf(WP_IP, sizeof WP_IP, "%s", v.wp_ip);
	snprintf(WP_MAC, sizeof WP_MAC, "%s", v.wp_mac);
	snprintf(SRV_IP, sizeof SRV_IP, "%s", v.srv_ip);
	snprintf(HOP_MAC, sizeof HOP_MAC, "%s", v.hop_mac);
	memcpy(STATUS_REQ, req, 13);
	HAVE_REQ = 1;
	logmsg("poll: loaded the learned status request from %s", LEARN_FILE);
	set_wallpad(WP_IP, WP_MAC, "proven");   /* known at once after a restart (and our floor guess) */
}

void save_learned(void)
{
	char hx[27], body[400];
	if (sides_ready())
		sides_store_current();
	hex_enc(STATUS_REQ, 13, hx);
	int n = snprintf(body, sizeof body, "WP_IP=%s\nWP_MAC=%s\nSRV_IP=%s\nHOP_MAC=%s\nREQ=%s\n", WP_IP, WP_MAC, SRV_IP, HOP_MAC, hx);
	if (SIDES_STORED[0])
		snprintf(body + n, sizeof body - (size_t)n, "WP_IF=%s\n", SIDES_STORED);
	save_file(LEARN_FILE, body, strlen(body), "learned values");
}

static void adopt(const char *ip, const char *mac, const char *sip, const char *hop, const unsigned char *req, const char *how)
{
	int had = HAVE_REQ;
	snprintf(WP_IP, sizeof WP_IP, "%s", ip);
	snprintf(WP_MAC, sizeof WP_MAC, "%s", mac);
	snprintf(SRV_IP, sizeof SRV_IP, "%s", sip);
	snprintf(HOP_MAC, sizeof HOP_MAC, "%s", hop);
	memcpy(STATUS_REQ, req, 13);
	HAVE_REQ = 1;
	logmsg("poll: learned values %s%s", had ? "changed" : "learned", how);
	poll_fresh_data();   /* "failures in a row": fresh data, try again */
	if (POLL_ON)
		save_learned();
	set_wallpad(WP_IP, WP_MAC, "proven");
}

static void cand_drop(const char *why)
{
	if (!cand.on)
		return;
	logmsg("learning: %s %s dropped after %lds: %s", cand.ip, cand.mac, mono_s() - cand.first, why);
	cand.on = 0;
}

/* a sighting of an address that is not the learned one (tpl: with the wallpad's request) */
static void cand_see(const char *ip, const char *mac, const char *sip, const char *hop, const unsigned char *req)
{
	long now = mono_s();
	if (!cand.on || strcmp(cand.ip, ip) || strcmp(cand.mac, mac)) {
		if (cand.on)
			cand_drop("another address came");
		memset(&cand, 0, sizeof cand);
		cand.on = 1;
		snprintf(cand.ip, sizeof cand.ip, "%s", ip);
		snprintf(cand.mac, sizeof cand.mac, "%s", mac);
		cand.first = now;
		if (HAVE_REQ)
			logmsg("learning: the wallpad port shows %s %s (learned %s %s): changed only if it lasts %ds", ip, mac, WP_IP, WP_MAC,
			       LEARN_WAIT);
		else
			logmsg("learning: the wallpad port shows %s %s: learned if it lasts %ds", ip, mac, LEARN_WAIT);
	}
	cand.last = now;
	if (req) {
		cand.tpl = 1;
		snprintf(cand.sip, sizeof cand.sip, "%s", sip);
		snprintf(cand.hop, sizeof cand.hop, "%s", hop);
		memcpy(cand.req, req, 13);
	}
	if (now - cand.first < LEARN_WAIT)
		return;
	char how[64];
	snprintf(how, sizeof how, " (%s %s lasted %lds)", cand.ip, cand.mac, now - cand.first);
	if (cand.tpl)
		adopt(cand.ip, cand.mac, cand.sip, cand.hop, cand.req, how);
	else if (HAVE_REQ && !strcmp(cand.mac, WP_MAC)) {   /* the wallpad's own MAC moved to another IP: its request stays */
		char sip[16], hop[18];
		unsigned char req[13];
		snprintf(sip, sizeof sip, "%s", SRV_IP);
		snprintf(hop, sizeof hop, "%s", HOP_MAC);
		memcpy(req, STATUS_REQ, 13);
		adopt(cand.ip, cand.mac, sip, hop, req, how);
	} else {   /* the address lasted; another MAC, or nothing learned: only its own request to the server teaches it */
		if (!cand.said_short++)
			logmsg("learning: %s %s lasted %lds; learned with the wallpad's next request", cand.ip, cand.mac, now - cand.first);
		return;
	}
	cand.on = 0;
}

static void learn_update(const char *ip, const char *mac, const char *sip, const char *hop, const unsigned char *req, int rl)
{
	if (!learned_valid(ip, mac, sip, hop, req, rl))
		return;
	if (HAVE_REQ && !strcmp(WP_IP, ip) && !strcmp(WP_MAC, mac)) {   /* the learned address: the rest may change at once */
		cand_drop("the learned address came again");
		if (!strcmp(SRV_IP, sip) && !strcmp(HOP_MAC, hop) && !memcmp(STATUS_REQ, req, 13))
			return;
		adopt(ip, mac, sip, hop, req, "");
		return;
	}
	if (LEARN_WAIT <= 0) {
		adopt(ip, mac, sip, hop, req, "");
		return;
	}
	cand_see(ip, mac, sip, hop, req);
}

void learn_seen(const char *ip, const char *mac)
{
	if (LEARN_WAIT <= 0 || !ip_ok(ip) || !mac || !mac[0] || wallpad_not_it(ip, mac))
		return;
	if (HAVE_REQ && !strcmp(WP_IP, ip) && !strcmp(WP_MAC, mac)) {
		cand_drop("the learned address came again");
		return;
	}
	cand_see(ip, mac, NULL, NULL, NULL);
}

int learn_addr_ok(const char *ip, const char *mac)
{
	if (LEARN_WAIT <= 0)
		return 1;
	return HAVE_REQ && !strcmp(WP_IP, ip) && !strcmp(WP_MAC, mac);
}

int learn_status(char *out, int n)
{
	if (!cand.on)
		return snprintf(out, (size_t)n, "learning: %s, nothing waiting (a new address counts after %ds)",
				HAVE_REQ ? "learned" : "not learned yet", LEARN_WAIT);
	return snprintf(out, (size_t)n, "learning: %s %s waiting for %lds of %ds%s", cand.ip, cand.mac, mono_s() - cand.first, LEARN_WAIT,
			cand.tpl ? "" : " (no request from it yet)");
}

/* ---- one TCP payload of the elevator service (either direction) ---- */
void payload(const char *src, int sport, const char *dst, int dport, const unsigned char *p, int len)
{
	char *hex = malloc((size_t)len * 3 + 1);
	int i;
	long now = mono_s();
	if (!hex)
		abort();
	hex[0] = 0;
	for (i = 0; i < len; i++)   /* "2f 01 e0 ..." */
		sprintf(hex + (i ? 3 * i - 1 : 0), i ? " %02x" : "%02x", p[i]);
	if (dport == ELEV_PORT && len == 13 && p[0] == 0x2f) {   /* wallpad -> server */
		/* Only a request whose sender MAC ARRIVES on the wallpad port is the wallpad's (a neighbour's request flooded
		 * from the apartment side looks the same): it must not prove an address, teach the poll, or start a call wait. */
		const char *a = arrived_if(CUR_SMAC);
		if (!a) {   /* its arrival may not be known yet: decided by req_retry, within 3 s */
			req_wait_push(src, sport, dst, dport, p, len, CUR_SMAC, CUR_DMAC);
			goto out;
		}
		if (strcmp(a, LAN_IF)) {
			char tail[128];
			snprintf(tail, sizeof tail, "that MAC arrives on %s, not the wallpad port %s", a, LAN_IF);
			req_skip_log(CUR_SMAC, tail);
			goto out;
		}
		LAST_WP_CONN = now;
		if (learn_addr_ok(src, CUR_SMAC))
			set_wallpad(src, CUR_SMAC, "proven");   /* the request itself proves the wallpad's address */
		else
			learn_seen(src, CUR_SMAC);   /* another address: it counts only when it lasts (LEARN_WAIT) */
		poll_check_port(sport);
		int k = p[12];
		if (k == 0x01 || k == 0x02) {   /* a call made on the wallpad: it counts as waiting, a panel's CALL joins it */
			LAST_CHANGE = now;
			if (POLL_FAST < POLL_SEC)
				POLL_NEXT = now + POLL_FAST;
			call_set_wait(k == 0x01 ? 'D' : 'U');
		} else if (k == 0xff) {
			learn_update(src, CUR_SMAC, dst, CUR_DMAC, p, len);
			WP_VIEW = now;
			/* Without broker links the wallpad's own request refreshed the value: the poll waits. With them it may have
			 * been answered from the relay's copy: the poll keeps to its interval. */
			long iv = poll_interval();
			if (!links_on() && POLL_NEXT < now + iv)
				POLL_NEXT = now + iv;
			if (links_on() && POLL_NEXT > now + poll_interval())
				POLL_NEXT = now + poll_interval();
		} else {
			logmsg("unknown request: %s", hex);
		}
	} else if (sport == ELEV_PORT && LAN_REPLY && links_on()) {   /* on the wallpad port: maybe the relay's copy */
	} else if (sport == ELEV_PORT && len == 15 && p[9] == 0x03) {   /* status reply (ours or the wallpad's) */
		GOT_STATUS = 1;
		int floor = p[13], s = p[14];
		if (floor >= 0xf7) {   /* basement: signed byte, 0xff = B1, 0xfe = B2 ... */
			floor -= 256;
		} else if (floor == 0 || floor >= 0x60) {   /* neither a floor number nor that: logged once per distinct reply */
			if (strcmp(last_odd, hex))
				logmsg("status reply with unknown floor byte %02x: %s", floor, hex);
			snprintf(last_odd, sizeof last_odd, "%s", hex);
			floor = 0;   /* "unknown" */
		}
		if (s > 2)
			logmsg("unknown elevator state byte: %s", hex);
		char key[32];
		snprintf(key, sizeof key, "%d/%d", floor, s);   /* a change of floor or state (re)starts the fast polling */
		if (last_key[0] && strcmp(key, last_key))
			LAST_CHANGE = now;
		snprintf(last_key, sizeof last_key, "%s", key);
		POLL_NEXT = now + poll_interval();
		int dir = s == 1 ? -1 : s == 2 ? 1 : 0;
		/* the last move (user 2026-12-11): a change of floor or direction, or moving when first seen; every pad told at once */
		if (floor && (seen_floor ? floor != seen_floor || dir != seen_dir : dir != 0) && wall_epoch() > 0) {
			move_epoch = wall_epoch();
			move_floor = floor;
			move_dir = dir;
			char ll[64];
			snprintf(ll, sizeof ll, "ELEVLAST|%lld|%d|%d", move_epoch, move_floor, move_dir);
			to_all(ll);
		}
		if (floor) {
			seen_floor = floor;
			seen_dir = dir;
		}
		char v[32], l[48];
		if (floor)
			snprintf(v, sizeof v, "%d,%d", floor, dir);
		else
			snprintf(v, sizeof v, "-");
		store_set(T_ELEV, v, 1);   /* every confirmation goes out: the panels see it is fresh */
		/* Arrival: the car at our floor with state 0, OR standing at our floor for ARRIVE_STREAK replies in a row. */
		int at_home = CALL_UNTIL > now && HOME_DEF && floor == HOME;
		home_streak = at_home ? home_streak + 1 : 0;
		if (at_home && (s == 0 || home_streak >= arrive_streak)) {
			CALL_UNTIL = 0;
			home_streak = 0;
			store_set(T_CALL, "arrived", 0);
			snprintf(l, sizeof l, "ELEV|%d|0|2", floor);
		} else {
			snprintf(l, sizeof l, "ELEV|%d|%d|0", floor, dir);
		}
		event(l, NULL);
	} else if (sport == ELEV_PORT && len == 13 && p[9] == 0x01) {   /* call accepted */
	} else {
		logmsg("unknown payload %s:%d > %s:%d: %s", src, sport, dst, dport, hex);
	}
out:
	free(hex);
}
