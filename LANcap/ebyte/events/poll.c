/* Elevator status poll: replays the wallpad's own status request to the server as the wallpad, on a raw socket of
 * the apartment port (see the Perl header for every safety rule, all kept here). One short connection at a time. */
#include "poll.h"
#include "elev.h"
#include "ev.h"
#include "irelay.h"
#include "padlink.h"
#include "pkt.h"
#include "rlink.h"
#include "sides.h"
#include "pages.h"
#include "../common/proc.h"
#include <errno.h>
#include <arpa/inet.h>
#include <linux/if_packet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int POLL_ON, POLL_SEC, POLL_FAST, POLL_HOLD, POLL_VIEW, PBASE, CALL_ON;
long POLL_NEXT;
char POLL_OFF[200];
static int poll_fails;
static long poll_off_at;   /* when the failures switched the poll off: one try again every POLL_RETRY_S */
#define POLL_RETRY_S 1800

enum { C_IDLE, C_SYN, C_SENT };
static int c_state = C_IDLE, c_port, c_got, c_fin, c_finseen, c_kind_call, got_call;
static uint32_t c_isn, c_snd, c_rcv;
/* The server's reply as a byte stream: it may come in more than one segment (a reply split 9 + 6 was seen in tests).
 * Read once it is whole (15 bytes status, 13 bytes call accepted), at the server's FIN or at the deadline. */
static unsigned char c_buf[64];
static int c_blen, c_read;
static long c_deadline;
static unsigned char c_req[13];
static char c_dir = 'D';
static int has_call_pending;
static char call_pend;
static long call_wait_until, last_call = NEVER;
static uint64_t waiters[CONN_SNAP];
static int nwaiters;
static unsigned poll_ports;
static int txs = -1, ifidx, filter_ok, filter_warned;
static long filter_checked = NEVER;

static int exists(const char *p)
{
	struct stat st;
	return stat(p, &st) == 0;
}

void poll_init(void)
{
	POLL_ON = !strcmp(cfg_or("ELEV_POLL", "0"), "1");
	POLL_SEC = cfg_int("ELEV_POLL_SEC", 30, 5);
	PBASE = (int)perl_num(cfg_or("POLL_PORT_BASE", "40000"));
	POLL_FAST = cfg_int("ELEV_POLL_FAST", 1, 1);
	POLL_HOLD = cfg_int("ELEV_POLL_HOLD", 60, 1);
	POLL_VIEW = cfg_int("ELEV_POLL_VIEW", 9, 2);
	CALL_ON = POLL_ON && !strcmp(cfg_or("ELEV_CALL", "0"), "1");
	POLL_NEXT = 0;
	/* random first port: the server may still hold TIME_WAIT for the ports of a run before a restart */
	poll_ports = rnd32() % 64;
}

int poll_interval(void)
{
	int i = POLL_SEC;
	if (POLL_VIEW < i && wp_viewing())   /* the wallpad's screen is open: its answers come from this poll */
		i = POLL_VIEW;
	if (POLL_FAST < i && mono_s() - LAST_CHANGE < POLL_HOLD)
		i = POLL_FAST;
	return i;
}

void poll_fresh_data(void)
{
	if (POLL_OFF[0] && strstr(POLL_OFF, "failures in a row")) {
		poll_fails = 0;
		POLL_OFF[0] = 0;
	}
}

void poll_check_port(int sport)
{
	if (POLL_ON && !POLL_OFF[0] && sport >= PBASE && sport < PBASE + 64) {
		snprintf(POLL_OFF, sizeof POLL_OFF, "the wallpad itself uses source port %d inside the poll range %d-%d", sport, PBASE,
			 PBASE + 63);
		logmsg("poll switched off: %s", POLL_OFF);
	}
}

static int tx_frame(uint8_t flags, uint32_t seq, uint32_t ack, const unsigned char *data, int dl, const unsigned char *opts, int ol)
{
	/* The last gate for every frame: never with the port roles unconfirmed or with the kill switch on. */
	if (!(sides_ready() && !kill_switch()))
		return 0;
	if (txs < 0) {
		char path[160], v[32] = "";
		snprintf(path, sizeof path, "/sys/class/net/%s/ifindex", WAN_IF);
		FILE *f = fopen(path, "re");
		if (!f)
			return 0;
		if (!fgets(v, sizeof v, f))
			v[0] = 0;
		fclose(f);
		int s = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, 0);   /* send only (protocol 0: nothing is received) */
		if (s < 0) {
			logmsg("poll: raw socket: %s", strerror(errno));
			return 0;
		}
		txs = s;
		ifidx = (int)perl_num(v);
	}
	unsigned char sip[4], dip[4], tcp[20 + 4 + 13], fr[14 + 20 + sizeof tcp + 60];
	int hl = 20 + ol, tl = hl + dl;
	ip_parse(WP_IP, sip);
	ip_parse(SRV_IP, dip);
	put16(tcp, (uint16_t)c_port);
	put16(tcp + 2, (uint16_t)ELEV_PORT);
	put32(tcp + 4, seq);
	put32(tcp + 8, ack);
	tcp[12] = (unsigned char)((hl / 4) << 4);
	tcp[13] = flags;
	put16(tcp + 14, 5840);
	put16(tcp + 16, 0);
	put16(tcp + 18, 0);
	if (ol)
		memcpy(tcp + 20, opts, (size_t)ol);
	if (dl)
		memcpy(tcp + hl, data, (size_t)dl);
	put16(tcp + 16, l4_csum(sip, dip, 6, tcp, (size_t)tl));
	memset(fr, 0, sizeof fr);
	mac_parse(HOP_MAC, fr);
	mac_parse(WP_MAC, fr + 6);
	fr[12] = 0x08;
	fr[13] = 0x00;
	unsigned char *ip = fr + 14;
	ip[0] = 0x45;
	ip[1] = 0;
	put16(ip + 2, (uint16_t)(20 + tl));
	put16(ip + 4, (uint16_t)(rnd32() & 0xffff));
	put16(ip + 6, 0x4000);
	ip[8] = 64;
	ip[9] = 6;
	memcpy(ip + 12, sip, 4);
	memcpy(ip + 16, dip, 4);
	put16(ip + 10, inet_csum(ip, 20));
	memcpy(ip + 20, tcp, (size_t)tl);
	int len = 14 + 20 + tl;
	if (len < 60)
		len = 60;
	struct sockaddr_ll sa;
	memset(&sa, 0, sizeof sa);
	sa.sll_family = AF_PACKET;
	sa.sll_protocol = htons(0x0800);
	sa.sll_ifindex = ifidx;
	sa.sll_hatype = 1;
	sa.sll_halen = 6;
	memcpy(sa.sll_addr, fr, 6);
	if (sendto(txs, fr, (size_t)len, 0, (struct sockaddr *)&sa, sizeof sa) >= 0)
		return 1;
	logmsg("poll: send: %s", strerror(errno));
	return 0;
}

static int poll_filter_ok(void)   /* the reply filter must still be there */
{
	if (!exists("/run/lancap-poll-filter"))
		return 0;
	if (mono_s() - filter_checked < 30 || (filter_ok && relay_busy()))   /* "tc" not while the relay has a call */
		return filter_ok;
	filter_checked = mono_s();
	char cmd[160], hx[8];
	snprintf(cmd, sizeof cmd, "tc filter show dev %s egress 2>/dev/null", LAN_IF);
	char *o = run_capture(cmd);
	snprintf(hx, sizeof hx, "%04x", ELEV_PORT);
	filter_ok = o && strstr(o, "drop") && strstr(o, hx) ? 1 : 0;
	free(o);
	return filter_ok;
}

/* the result of a CALL for the panels that asked: OK, JOIN (with the direction) or DENY (with a reason) */
static void call_reply(const char *kind, const char *arg, const uint64_t *who, int n)
{
	char l[64];
	for (int i = 0; i < n; i++) {
		struct conn *c = conn_by_id(who[i]);
		if (!c)
			continue;
		if (c->v2) {
			snprintf(l, sizeof l, "RES|CALL|%s|%s", kind, arg);
			send_to(c, l);
		} else if (!strcmp(kind, "DENY")) {
			send_to(c, "ELEVERR");
		} else if (!strcmp(kind, "JOIN")) {
			snprintf(l, sizeof l, "ELEV|0|%d|1", !strcmp(arg, "D") ? -1 : 1);
			send_to(c, l);
		}   /* OK: every v1 panel already got ELEV|0|..|1 from call_set_wait */
	}
}

static void call_deny(const char *why, const char *code, struct conn *who)
{
	uint64_t w[CONN_SNAP];
	int n;
	if (who) {
		w[0] = who->id;
		n = 1;
	} else {
		memcpy(w, waiters, sizeof *w * (size_t)nwaiters);
		n = nwaiters;
		nwaiters = 0;
		has_call_pending = 0;
	}
	ST.calls_denied++;
	logmsg("call not sent: %s", why);
	call_reply("DENY", code, w, n);
}

static void poll_fail(const char *why)
{
	if (c_state != C_IDLE)
		tx_frame(0x04, c_snd, c_rcv, NULL, 0, NULL, 0);
	c_state = C_IDLE;
	if (c_kind_call) {   /* a failed call never counts against the status poll and is never retried by itself */
		char w[200];
		snprintf(w, sizeof w, "call failed: %s", why);
		call_deny(w, "failed", NULL);
		return;
	}
	ST.poll_failed++;
	poll_fails++;
	if (poll_fails >= 5) {
		snprintf(POLL_OFF, sizeof POLL_OFF, "%d failures in a row (last: %s)", poll_fails, why);
		poll_off_at = mono_s();
		logmsg("poll switched off: %s", POLL_OFF);
		return;
	}
	long w = POLL_SEC;
	for (int i = 0; i < poll_fails && w <= 300; i++)
		w *= 2;   /* backs off from the slow interval, even while fast polling */
	if (w > 300)
		w = 300;
	POLL_NEXT = mono_s() + w;
	logmsg("poll failed: %s (failure %d, next try in %lds)", why, poll_fails, w);
}

static void poll_done(int rst)
{
	if (rst)
		tx_frame(0x04, c_snd, c_rcv, NULL, 0, NULL, 0);
	c_state = C_IDLE;
	if (c_kind_call) {
		if (!got_call) {
			poll_fail("the reply was not \"call accepted\"");
			return;
		}
		LAST_CHANGE = mono_s();
		POLL_NEXT = mono_s() + poll_interval();
		ST.calls_ok++;
		if (nwaiters > 1)
			logmsg("call accepted by the server (%c), for %d panels", c_dir, nwaiters);
		else
			logmsg("call accepted by the server (%c)", c_dir);
		call_set_wait(c_dir);
		uint64_t w[CONN_SNAP];
		int n = nwaiters;
		memcpy(w, waiters, sizeof *w * (size_t)n);
		nwaiters = 0;
		char d[2] = { c_dir, 0 };
		call_reply("OK", d, w, n);
		return;
	}
	if (!GOT_STATUS) {
		poll_fail("the reply was not a status reply");
		return;
	}
	ST.polls++;
	poll_fails = 0;
	POLL_NEXT = mono_s() + poll_interval();
}

static void poll_start(int call, char dir)
{
	c_kind_call = call;
	c_dir = dir;
	got_call = 0;
	memcpy(c_req, STATUS_REQ, 13);
	if (call)
		c_req[12] = dir == 'D' ? 0x01 : 0x02;
	c_port = PBASE + (int)(poll_ports++ % 64);
	c_isn = poll_isn();
	c_snd = c_isn + 1;
	c_rcv = 0;
	c_got = c_fin = c_finseen = GOT_STATUS = 0;
	c_blen = c_read = 0;
	c_deadline = mono_s() + 3;
	c_state = C_SYN;
	if (!tx_frame(0x02, c_isn, 0, NULL, 0, (const unsigned char *)"\x02\x04\x05\xb4", 4)) {
		c_state = C_IDLE;
		poll_fail("send failed");
	}
}

int poll_idle(void) { return c_state == C_IDLE; }
int poll_take_port(void) { return PBASE + (int)(poll_ports++ % 64); }

/* The first sequence number of a connection from the range: a 250 kHz clock since boot plus a little randomness
   (RFC 793/6528 style). The 64 ports come round again within a minute, and after a restart of lancap-events from any
   one: a server that closed first still holds that address pair in TIME_WAIT and takes a new SYN only if its number is
   above the old connection's (else it answers with an ACK and the poll times out; seen in the netns tests). */
uint32_t poll_isn(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_BOOTTIME, &ts);
	return (uint32_t)((uint64_t)ts.tv_sec * 250000u + (uint64_t)ts.tv_nsec / 4000u) + (rnd32() & 0xff);
}

const char *poll_mode(void)
{
	if (!POLL_ON)
		return "off";
	/* Off after failures in a row (the server was away): one status poll again every half hour, so the elevator
	 * comes back by itself (user 2026-12-10). One more failure switches it off again for the next half hour. */
	if (POLL_OFF[0] && strstr(POLL_OFF, "failures in a row") && mono_s() - poll_off_at >= POLL_RETRY_S) {
		logmsg("poll: trying again after %d min off", POLL_RETRY_S / 60);
		POLL_OFF[0] = 0;
		poll_fails = 4;
	}
	if (POLL_OFF[0] || kill_switch())
		return "off";
	if (!NCONNS)
		return "idle";
	if (!sides_ready())   /* port roles not confirmed: nothing is sent */
		return "wait";
	return poll_interval() < POLL_SEC ? "fast" : "slow";
}

static int learned(void)
{
	return HAVE_REQ && WP_IP[0] && strchr(WP_MAC, ':') && strchr(HOP_MAC, ':');
}

/* the reply bytes gathered so far, read once: as one payload (what one segment carried before) */
static void reply_read(void)
{
	if (c_read || !c_blen)
		return;
	c_read = 1;
	if (c_kind_call) {   /* "call accepted": 13 bytes, index 9 = 01 */
		got_call = c_blen == 13 && c_buf[9] == 0x01;
	} else {
		char srv[16];
		snprintf(srv, sizeof srv, "%s", SRV_IP);
		payload(srv, ELEV_PORT, WP_IP, c_port, c_buf, c_blen);
	}
}

void poll_tick(void)
{
	long now = mono_s();
	if (!POLL_ON)
		return;
	if (c_state != C_IDLE) {   /* first: a poll or call in flight must end even if the poll was switched off meanwhile */
		if (now <= c_deadline)
			return;
		if (c_got) {
			reply_read();
			poll_done(1);
		}
		else
			poll_fail("timeout");
		return;
	}
	if (POLL_OFF[0]) {
		if (has_call_pending) {
			char w[240];
			snprintf(w, sizeof w, "poll is off: %s", POLL_OFF);
			call_deny(w, "off", NULL);
		}
		return;
	}
	if (has_call_pending) {   /* a call goes before the next status query */
		char d = call_pend;
		if (CALL_UNTIL > now) {   /* a call was made meanwhile (the wallpad's own button): ours would be a second one */
			logmsg("call (%c) not sent: a call made meanwhile is waiting (%c); joined", d, CALL_DIR);
			uint64_t w[CONN_SNAP];
			int n = nwaiters;
			memcpy(w, waiters, sizeof *w * (size_t)n);
			nwaiters = 0;
			has_call_pending = 0;
			ST.calls_joined += n;
			char cd[2] = { CALL_DIR, 0 };
			call_reply("JOIN", cd, w, n);
			return;
		}
		if (!sides_ready()) {   /* the port roles are being confirmed (usually seconds): wait within the call's time limit */
			if (now > call_wait_until)
				call_deny("the port roles are not confirmed (nothing is sent on the wired side)", "sides", NULL);
			return;
		}
		if (now > call_wait_until) {
			call_deny("the server connection could not be opened in time", "timeout", NULL);
			return;
		}
		if (kill_switch()) {
			call_deny("kill switch", "kill", NULL);
			return;
		}
		if (!poll_filter_ok()) {
			call_deny("reply filter missing", "filter", NULL);
			return;
		}
		if (now - LAST_WP_CONN < 5)   /* wait for the wallpad's own connection to end (up to call_wait_until) */
			return;
		if (pages_busy())   /* an elevator call goes before a page */
			pages_abort("an elevator call goes first");
		has_call_pending = 0;
		last_call = now;
		ST.calls_sent++;
		logmsg("call: sending (%c)", d);
		poll_start(1, d);   /* the waiters stay until the answer */
		return;
	}
	if (now < POLL_NEXT || kill_switch() || (!NCONNS && !wp_viewing()))   /* nobody looks: no query */
		return;
	if (!learned())   /* nothing learned yet */
		return;
	if (now - LAST_WP_CONN < 5 && !links_on())   /* the wallpad's own connection may be open */
		return;
	if (!sides_ready()) {
		if (!SIDES_WARNED++)
			logmsg("poll: waiting until the port roles are confirmed, nothing is sent");
		return;
	}
	if (!poll_filter_ok()) {
		if (!filter_warned++)
			logmsg("poll: reply filter missing on the wallpad port, nothing is sent");
		POLL_NEXT = now + 30;
		return;
	}
	filter_warned = 0;
	if (pages_busy())   /* the page request ends first (one connection at a time) */
		return;
	poll_start(0, 'D');
}

/* apartment port capture: the server's answers to our source ports (and to the wallpad: broker links) */
void on_poll_pkt(struct seg *t)
{
	if (!(WP_IP[0] && !strcmp(t->da, WP_IP) && t->sp == ELEV_PORT))
		return;
	if (t->dp < PBASE || t->dp >= PBASE + 64) {   /* a reply to the wallpad's own request, where it arrives */
		if (t->plen && links_on())
			payload(t->sa, t->sp, t->da, t->dp, t->p, t->plen);
		return;
	}
	if (c_state == C_IDLE)
		return;
	if (!(!strcmp(t->sa, SRV_IP) && t->dp == c_port))
		return;
	uint8_t fl = t->fl;
	if (fl & 4) {   /* no RST back to a RST */
		c_state = C_IDLE;
		poll_fail("RST from the server");
		return;
	}
	if (c_state == C_SYN) {
		if (!((fl & 18) == 18 && t->ack == c_isn + 1))
			return;
		c_rcv = t->seq + 1;
		if (!tx_frame(0x18, c_snd, c_rcv, c_req, 13, NULL, 0)) {   /* ACK + request */
			poll_fail("send failed");
			return;
		}
		c_snd += 13;
		c_state = C_SENT;
		return;
	}
	int len = t->plen;
	if (len && t->seq != c_rcv)   /* out of order or repeat: ignore */
		return;
	if (!(len || (fl & 1)))   /* bare ACK: nothing to answer */
		return;
	if (len) {
		c_rcv += (uint32_t)len;
		c_got = 1;
		int room = (int)sizeof c_buf - c_blen, n = len < room ? len : room;
		memcpy(c_buf + c_blen, t->p, (size_t)n);
		c_blen += n;
		if (c_blen >= (c_kind_call ? 13 : 15))
			reply_read();
	}
	if ((fl & 1) && t->seq + (uint32_t)len != c_rcv)   /* a FIN out of order (bytes before it missing) or again */
		fl &= ~1;
	if (fl & 1) {
		c_rcv += 1;
		c_finseen = 1;
		reply_read();
	}
	if (!c_fin) {   /* close politely: FIN + ACK */
		if (!tx_frame(0x11, c_snd, c_rcv, NULL, 0, NULL, 0)) {
			poll_fail("send failed");
			return;
		}
		c_snd += 1;
		c_fin = 1;
	} else {
		tx_frame(0x10, c_snd, c_rcv, NULL, 0, NULL, 0);
	}
	if (c_finseen && c_got)
		poll_done(0);
}

void call_request(struct conn *c, char d)
{
	char l[96];
	int i;
	if (has_call_pending || (c_kind_call && c_state != C_IDLE)) {   /* one is on its way: this one rides along */
		char on = has_call_pending ? call_pend : c_dir;
		for (i = 0; i < nwaiters; i++)
			if (waiters[i] == c->id)
				break;
		if (i == nwaiters && nwaiters < CONN_SNAP)
			waiters[nwaiters++] = c->id;
		ST.calls_joined++;
		logmsg("call (%c) from %s joins the call being sent (%c)", d, c->peer, on);
		if (c->v2) {   /* v1 gets the result of that call (ELEV|0|..|1 or ELEVERR) */
			snprintf(l, sizeof l, "RES|CALL|JOIN|%c", on);
			send_to(c, l);
		}
		return;
	}
	if (CALL_UNTIL > mono_s()) {   /* a call is waiting for the car: no second call to the server */
		ST.calls_joined++;
		logmsg("call (%c) from %s joins the waiting call (%c)", d, c->peer, CALL_DIR);
		char cd[2] = { CALL_DIR, 0 };
		uint64_t w = c->id;
		call_reply("JOIN", cd, &w, 1);
		return;
	}
	char why[260];
	if (!CALL_ON) {
		call_deny("ELEV_CALL is off (needs ELEV_POLL=1 as well)", "off", c);
		return;
	}
	if (POLL_OFF[0]) {
		snprintf(why, sizeof why, "poll is off: %s", POLL_OFF);
		call_deny(why, "off", c);
		return;
	}
	if (kill_switch()) {
		call_deny("kill switch", "kill", c);
		return;
	}
	if (SIDES_OFF[0]) {
		snprintf(why, sizeof why, "port roles: %s", SIDES_OFF);
		call_deny(why, "sides", c);
		return;
	}
	if (!learned()) {
		call_deny("the wallpad addresses and request are not learned yet (open its elevator screen once)", "notlearned", c);
		return;
	}
	if (!poll_filter_ok()) {
		call_deny("reply filter missing", "filter", c);
		return;
	}
	if (mono_s() - last_call < 10) {
		call_deny("too soon after the previous call (10 s)", "toosoon", c);
		return;
	}
	has_call_pending = 1;
	call_pend = d;
	waiters[0] = c->id;
	nwaiters = 1;
	call_wait_until = mono_s() + 8;
	logmsg("call requested by %s (%c)", c->peer, d);
}

int call_waiters_n(void) { return nwaiters; }
int call_pending(char *d)
{
	if (has_call_pending)
		*d = call_pend;
	return has_call_pending;
}
int call_on_its_way(char *d)
{
	*d = c_dir;
	return c_kind_call && c_state != C_IDLE;
}
