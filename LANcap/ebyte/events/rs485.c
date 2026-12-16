/* The wallpad's RS485 bus through a serial port of the board (user 2026-12-10). An RS485 transceiver module that
 * switches direction by itself hangs on the port's TXD and RXD (plus VCC and GND); the bus is 9600 8E1 and speaks the
 * protocol of docs/RS485_PROTOCOL.md (repository root), unchanged. LANcap reads the bus all the time, splits it into
 * packets (rsbus.c) and hands the pads what they need; a pad's command is sent for it at the moment the bus is free.
 *
 * Lines (the pad link's ordinary lines, 63 bytes at most, ASCII):
 *   pad -> LANcap
 *     RS|SUB|<1|0>            the bus packets are wanted (1) or no longer (0). Answer: RS|S, then with 1 every packet
 *                             pair LANcap knows, then the pairs as they come. Nothing is sent to a pad that never asked.
 *     RS|C|<id>|<hex>         send this command (body without the checksum byte, hex; id: 1-8 digits of the pad's own).
 *                             Only the approved forms (rsbus_cmd_ok: heating power / set temperature, gas close, light,
 *                             outlet power, ventilation). Answer: one RS|R with the same id.
 *   LANcap -> pad
 *     RS|S|<state>|<packets>|<bad bytes>|<tx 0|1>
 *                             state: up (packets within the last 5 s), quiet (port open, nothing heard), down (the port
 *                             cannot be opened), off (RSBUS=0). tx 1 = commands are sent (RSBUS_TX=1). On RS|SUB, on a
 *                             change of state and every 30 s.
 *     RS|P|<query hex>|<reply hex|->
 *                             a wallpad packet and the device's reply to it, both whole (checksum included). "-" = no
 *                             reply: sent only for packets that are news by themselves (intercom A1-A6, entrance switch
 *                             AD, CC; never the scans XX 5A): once each time it is on the bus, never repeated and not
 *                             part of the answer to RS|SUB (pads count them). A pair with a reply again only when the
 *                             reply changed or RSBUS_REFRESH seconds passed (default 5), so a pad's values stay fresh
 *                             without the bus's whole traffic on the link. The clock push (CC 01) every 30 s.
 *                             A pad feeds the two packets to the bus code it already has, the query first.
 *     RS|R|<id>|ok|<reply hex>           the device confirmed the command
 *     RS|R|<id>|fail|<why>    off (RSBUS=0), tx (RSBUS_TX=0 or the kill switch), form (not an approved command), down
 *                             (no port), full (8 are waiting), replaced (the same pad sent a newer one for the same
 *                             thing), busy (no pause on the bus within 15 s, or 15 s behind other commands), noreply (sent 5 times, no confirmation)
 *
 * Sending: one command at a time, in the long pause between two rounds of the wallpad's polling: when the line has
 * been quiet for RSBUS_GAP_MS (default 100). Measured on the real bus (2026-12-10): a round is about 0.83 s, the
 * wallpad's packets in it are 30-40 ms apart and the pause after the last scan is about 0.4 s. The pads' own rule
 * (30 ms after a scan nobody answers) does not hold here: the wallpad's next scan is already on the line then, the
 * device's reply runs into the scan after it, and the reply cannot be told to be ours (seen: every command needed three
 * tries). The reply that follows our packet directly confirms it; else again after 1.5 s, five times at most, within
 * 15 s of the pad's line. The same thing (kind and group) at most once a second and 8 times a minute. After a confirmed
 * command its pair goes to every subscribed pad.
 *
 * Stand-in (user 2026-12-17: "월패드 없이도 동작하게 해줘", all of what the wallpad did): with RSBUS_STANDIN=1, while the
 * wallpad has said nothing for RSBUS_STANDIN_QUIET seconds (30) LANcap sends the wallpad's own polling round in its place,
 * byte for byte, one round every RSBUS_ROUND_MS (1200), so the devices are asked as before and the pads keep getting the
 * pairs. The round is learned from the wallpad (packets it sends again and again, at most 15 s apart, over RSBUS_LEARN_S (600 s);
 * never a command, an event or the clock push) and kept in RSBUS_ROUND_FILE: one line per slot, packets that take turns
 * in one slot (the heating groups, one a round) on the same line. The first wallpad packet, or bytes that fit no packet,
 * end it at once; it starts again only after the quiet. A pad's command goes in the pause between two of our rounds.
 *
 * Config: RSBUS=1, RSBUS_DEV=/dev/ttyS<n> (or /dev/ttyUSB0; nothing is guessed), RSBUS_BAUD=9600, RSBUS_PARITY=E|O|N,
 * RSBUS_TX=1 (without it the port is only read), RSBUS_REFRESH=5, RSBUS_GAP_MS=100. The kill switch (/run/lancap-poll-off) stops sending.
 * RSBUS_STANDIN=1, RSBUS_STANDIN_QUIET=30, RSBUS_ROUND_MS=1200, RSBUS_ROUND_FILE=/var/lib/lancap/rsbus-round.conf.
 */
#include "rs485.h"
#include "ev.h"
#include "padlink.h"
#include "padx.h"
#include "persist.h"
#include "rsbus.h"
#include "../common/buf.h"
#include "../common/lc_time.h"
#include "../common/log.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define NCACHE 64
#define NQUEUE 8
#define NPACE 16
#define REPLY_S 1.5
#define TOTAL_S 15.0
#define ATTEMPTS 5
#define QUIET_S 0.030

static int on, tx_on, baud = 9600, refresh = 5;
static double gap_s = 0.1;
#define LATE_S 0.08     /* a send starts at most this long after the pause was recognised */
#define SILENT_S 1.0    /* no byte for this long: no polling at all */
static char parity = 'E';
static char dev[128];
static int fd = -1;
static double open_try = -1e9, last_byte = -1e9, last_pkt = -1e9, status_at = -1e9;
static char state_sent[12];   /* state and tx as the pads last heard them */
static struct rsbus bus;
static long n_sent, n_ok, n_fail, n_lines;

/* the wallpad packet a reply may still follow, and the last one (a second reply reads in the same context) */
static unsigned char q[RS_PKT_MAX];
static int qn, q_open;

struct pair {
	unsigned char q[RS_PKT_MAX], r[RS_PKT_MAX];
	unsigned char qn, rn;
	double at;     /* when it last went to the pads */
	double seen;   /* when it was last on the bus */
};
static struct pair cache[NCACHE];
static int ncache;

struct rcmd {
	uint64_t conn;
	char id[9];
	unsigned char pkt[12];
	int n;
	struct rs_cmd ci;
	double at;   /* when the pad's line came: the 15 s count from here, waiting behind other commands included */
};
static struct rcmd queue[NQUEUE], cur;
static int nqueue, cur_on, attempts, just_sent, send_slot;
static double cur_at, sent_at;

static struct { unsigned char kind, target; double last, window; int count; } pace[NPACE];
static int npace;

/* what was on the line after each try (the log tells why a command needed more than one) */
static unsigned char heard[40];
static int heard_n, heard_on, tr_try, tr_quiet_ms, tr_first_ms;
static unsigned char tr_slot;
static double tr_at;

static void trace_log(const char *how)
{
	char h[2 * sizeof heard + 1];
	if (!heard_on)
		return;
	heard_on = 0;
	hex_enc(heard, (size_t)heard_n, h);
	logmsg("rs485: %02x %02x try %d %s: %d ms after the pad's line, sent after the scan of %02x, %d ms of quiet; first byte %d ms later; heard %s%s",
	       cur.pkt[0], cur.pkt[1], tr_try, how, (int)((tr_at - cur.at) * 1000), tr_slot, tr_quiet_ms, tr_first_ms, heard_n ? h : "nothing",
	       heard_n == (int)sizeof heard ? ".." : "");
}

static unsigned char echo[RS_PKT_MAX];
static int echo_n, echo_pos;
static double echo_at;

/* ---- stand-in: the wallpad's polling round, sent in its place while it is silent ---- */
#define NSLOT 24
#define NVAR 8
#define NLEARN 48
struct slot {
	unsigned char p[NVAR][RS_PKT_MAX];
	unsigned char n[NVAR];
	int nv, next;
};
static struct slot slots[NSLOT];
static int nslot;
static int si_cfg, si_quiet = 30, si_active, si_pos, si_replied;
static double si_round_s = 1.2, si_sent, si_round_at, si_since, si_hold, last_wp = -1e9;
static unsigned long si_bad0;
static long si_rounds, si_packets, si_starts;
static char round_file[256];
static char round_text[1024];   /* the file as loaded or saved */

struct seen_pkt {
	unsigned char p[RS_PKT_MAX];
	unsigned char n;
	long count;
	double first, last;
	int order;
};
static struct seen_pkt learn[NLEARN];
static int nlearn, learn_order;
static double wp_run_from = -1e9, learn_check = -1e9, learn_min_s = 600;

int rs485_on(void) { return on; }
int rs485_fd(void) { return fd; }

static const char *state_now(void)
{
	if (!on)
		return "off";
	if (fd < 0)
		return "down";
	return mono_f() - last_pkt < 5 ? "up" : "quiet";
}

static void to_subs(const char *l)
{
	struct conn *list[CONN_SNAP];
	int n = conns_snapshot(list);
	for (int i = 0; i < n; i++)
		if (list[i]->rs_sub && queue_line(list[i], l))
			n_lines++;
}

static int tx_now(void)
{
	static double at = -1e9;
	static int ks;
	double now = mono_f();
	if (now - at >= 1) {   /* the kill switch is a file: looked at once a second here, not at every wake-up */
		at = now;
		ks = kill_switch();
	}
	return on && tx_on && !ks;
}

/* what a pad acts on: a change of either goes out at once (a pad sends no command while tx is 0) */
static void state_sig(char *o, size_t n)
{
	snprintf(o, n, "%s%d", state_now(), tx_now());
}

static void status_line(char *l, size_t n)
{
	snprintf(l, n, "RS|S|%s|%lu|%lu|%d", state_now(), bus.packets % 1000000000UL, bus.bad % 1000000000UL, tx_now());
}

static void status_push(void)
{
	char l[64];
	status_line(l, sizeof l);
	state_sig(state_sent, sizeof state_sent);
	status_at = mono_f();
	to_subs(l);
}

static void pair_line(char *l, size_t n, const struct pair *p)
{
	char qh[2 * RS_PKT_MAX + 1], rh[2 * RS_PKT_MAX + 1] = "-";
	hex_enc(p->q, (size_t)p->qn, qh);
	if (p->rn && 5 + 2 * p->qn + 1 + 2 * p->rn <= 63)
		hex_enc(p->r, (size_t)p->rn, rh);
	snprintf(l, n, "RS|P|%s|%s", qh, rh);
}

static int same_q(const struct pair *p, const unsigned char *a, int an)
{
	return p->qn == an && !memcmp(p->q, a, (size_t)an);
}

/* A wallpad packet and the reply to it. To the pads when it is new, changed or `every` seconds old. */
static void pair_seen(const unsigned char *a, int an, const unsigned char *r, int rn, double every)
{
	struct pair *p = NULL;
	double now = mono_f();
	for (int i = 0; i < ncache && !p; i++)
		if (same_q(&cache[i], a, an))
			p = &cache[i];
	if (p)
		p->seen = now;
	int changed = !p || p->rn != rn || (rn && memcmp(p->r, r, (size_t)rn)) || p->qn != an || memcmp(p->q, a, (size_t)an);
	if (p && !changed && now - p->at < every)
		return;
	if (!p) {
		/* every header/command pair once in the log, so a device or command the pads do not know shows (monitoring) */
		static unsigned char kinds[256 * 256 / 8];
		static double started;
		unsigned k = (unsigned)a[0] << 8 | (an > 1 ? a[1] : 0);
		if (!started)
			started = now;
		if (!(kinds[k >> 3] & (1u << (k & 7)))) {
			char hq[2 * RS_PKT_MAX + 1], hr[2 * RS_PKT_MAX + 1];
			kinds[k >> 3] |= (unsigned char)(1u << (k & 7));
			hex_enc(a, (size_t)an, hq);
			if (rn)
				hex_enc(r, (size_t)rn, hr);
			else
				strcpy(hr, "-");
			logmsg("rs485: %s packet kind %02x %02x: %s > %s", now - started > 600 ? "NEW" : "first", a[0], an > 1 ? a[1] : 0, hq, hr);
		}
		if (ncache == NCACHE) {   /* the one longest not seen goes */
			int o = 0;
			for (int i = 1; i < NCACHE; i++)
				if (cache[i].seen < cache[o].seen)
					o = i;
			p = &cache[o];
		} else {
			p = &cache[ncache++];
		}
	}
	memcpy(p->q, a, (size_t)an);
	p->qn = (unsigned char)an;
	if (rn)
		memcpy(p->r, r, (size_t)rn);
	p->rn = (unsigned char)rn;
	p->at = p->seen = now;
	char l[96];
	pair_line(l, sizeof l, p);
	to_subs(l);
}

/* packets that are news without a reply: the wallpad tells intercoms and entrance switches what happened */
static int is_event(const unsigned char *p)
{
	if (p[1] == 0x5a)
		return 0;   /* the wallpad's scan for a device that is not there: every cycle, no news */
	return (p[0] >= 0xa1 && p[0] <= 0xa6) || p[0] == 0xad || p[0] == 0xcc;
}

/* An event goes to the pads each time it is on the bus and at no other time (pads count them: a second copy from a
 * refresh or from RS|SUB would be a second bell). The clock push is no event to count: every 30 s is enough. */
static void q_close(void)
{
	static double clock_at = -1e9;
	if (q_open && is_event(q)) {
		int clk = q[0] == 0xcc && q[1] == 0x01;
		double now = mono_f();
		if (!clk || now - clock_at >= 30) {
			char l[96], h[2 * RS_PKT_MAX + 1];
			if (clk)
				clock_at = now;
			hex_enc(q, (size_t)qn, h);
			snprintf(l, sizeof l, "RS|P|%s|-", h);
			to_subs(l);
		}
	}
	q_open = 0;
}

static void result(const struct rcmd *c, const char *res)
{
	struct conn *p = conn_by_id(c->conn);
	char l[64];
	snprintf(l, sizeof l, "RS|R|%s|%s", c->id, res);
	if (p)
		queue_line(p, l);
}

static void cur_fail(const char *why)
{
	char r[24];
	snprintf(r, sizeof r, "fail|%s", why);
	result(&cur, r);
	trace_log("not confirmed");
	logmsg("rs485: command %02x %02x not confirmed (%s, sent %d time(s))", cur.pkt[0], cur.pkt[1], why, attempts);
	n_fail++;
	cur_on = 0;
	just_sent = 0;
}

/* a wallpad packet that may be part of its round: not a command (the approved forms and the entrance switch's), not
 * news (intercom, entrance switch, clock: a scan of them is part of the round) */
static int round_kind(const unsigned char *p, int n)
{
	static const unsigned char cmds[] = { 0x7d, 0x7f, 0x78, 0x7a, 0x6e, 0x4f, 0x54, 0x2f };
	if (n < 3 || n > RS_PKT_MAX || p[0] < 0x80 || p[0] == 0xb0 || !rsbus_sum_ok(p, n))
		return 0;
	if (p[1] == 0x5a)
		return 1;
	if (is_event(p))
		return 0;
	return !memchr(cmds, p[1], sizeof cmds);
}

static void slots_from_text(const char *t)
{
	char line[512];
	nslot = 0;
	while (*t && nslot < NSLOT) {
		size_t l = strcspn(t, "\n");
		if (l < sizeof line) {
			memcpy(line, t, l);
			line[l] = 0;
			struct slot *sl = &slots[nslot];
			char *save = NULL;
			memset(sl, 0, sizeof *sl);
			for (char *w = strtok_r(line, " \t\r", &save); w && sl->nv < NVAR; w = strtok_r(NULL, " \t\r", &save)) {
				unsigned char b[RS_PKT_MAX];
				size_t wl = strlen(w);
				if (w[0] == '#')
					break;
				if (wl % 2 || wl / 2 > RS_PKT_MAX || hex_dec(w, wl, b) != (long)(wl / 2) || !round_kind(b, (int)(wl / 2))) {
					logmsg("rs485: %s: '%.40s' is not a polling packet of the wallpad: left out", round_file, w);
					continue;
				}
				memcpy(sl->p[sl->nv], b, wl / 2);
				sl->n[sl->nv++] = (unsigned char)(wl / 2);
			}
			if (sl->nv)
				nslot++;
		}
		t += l;
		if (*t)
			t++;
	}
}

static void round_load(void)
{
	FILE *f = fopen(round_file, "r");
	size_t n = 0;
	round_text[0] = 0;
	if (f) {
		n = fread(round_text, 1, sizeof round_text - 1, f);
		round_text[n] = 0;
		fclose(f);
	}
	slots_from_text(round_text);
	int np = 0;
	for (int i = 0; i < nslot; i++)
		np += slots[i].nv;
	logmsg("rs485: stand-in on: the wallpad's round %s (%d slots, %d packets); LANcap polls in its place after %d s of quiet",
	       nslot ? "loaded" : "not learned yet", nslot, np, si_quiet);
}

/* the wallpad sent this: learn its round (only while it runs on its own, not right after it came back) */
static void learn_note(const unsigned char *p, int n, double now)
{
	if (!si_cfg || !round_kind(p, n))
		return;
	int i;
	for (i = 0; i < nlearn; i++)
		if (learn[i].n == n && !memcmp(learn[i].p, p, (size_t)n))
			break;
	if (i == nlearn) {
		if (nlearn == NLEARN) {   /* full: a packet not sent for a minute is no part of the round any more */
			int o = 0;
			for (int k = 1; k < NLEARN; k++)
				if (learn[k].last < learn[o].last)
					o = k;
			if (now - learn[o].last < 60)
				return;
			i = o;
		} else {
			nlearn++;
		}
		memcpy(learn[i].p, p, (size_t)n);
		learn[i].n = (unsigned char)n;
		learn[i].count = 0;
		learn[i].first = now;
		learn[i].order = learn_order++;
	}
	learn[i].count++;
	learn[i].last = now;
}

static int by_order(const void *a, const void *b)
{
	return (*(const struct seen_pkt *const *)a)->order - (*(const struct seen_pkt *const *)b)->order;
}

/* every minute: after RSBUS_LEARN_S of the wallpad's own polling, its round as a text; saved when it differs */
static void learn_tick(double now)
{
	if (!si_cfg || now - learn_check < (learn_min_s / 4 < 60 ? learn_min_s / 4 : 60))
		return;
	learn_check = now;
	if (si_active || now - last_wp > 5 || now - wp_run_from < learn_min_s)
		return;
	struct seen_pkt *v[NLEARN];
	int nv = 0;
	for (int i = 0; i < nlearn; i++) {
		struct seen_pkt *e = &learn[i];
		if (e->count >= 10 && now - e->last <= 30 && (e->last - e->first) / (double)(e->count - 1) <= 15.0)
			v[nv++] = e;
	}
	if (!nv)
		return;
	qsort(v, (size_t)nv, sizeof *v, by_order);
	char t[sizeof round_text], h[2 * RS_PKT_MAX + 1];
	size_t tl = 0;
	int used[NLEARN] = { 0 }, lines = 0;
	for (int i = 0; i < nv && lines < NSLOT; i++) {
		if (used[i])
			continue;
		int k = 0;
		for (int j = i; j < nv && k < NVAR; j++)
			if (!used[j] && v[j]->p[0] == v[i]->p[0] && v[j]->p[1] == v[i]->p[1]) {   /* one slot: the same head and command */
				used[j] = 1;
				hex_enc(v[j]->p, v[j]->n, h);
				if (tl + strlen(h) + 2 >= sizeof t)
					break;
				tl += (size_t)snprintf(t + tl, sizeof t - tl, "%s%s", k++ ? " " : "", h);
			}
		if (tl + 2 >= sizeof t)
			break;
		t[tl++] = '\n';
		t[tl] = 0;
		lines++;
	}
	if (!strcmp(t, round_text))
		return;
	snprintf(round_text, sizeof round_text, "%s", t);
	slots_from_text(round_text);
	save_file(round_file, round_text, strlen(round_text), "the wallpad's polling round");
	logmsg("rs485: the wallpad's round learned (%d slots, from %.0f s of its polling)", nslot, now - wp_run_from);
}

static void si_stop(const char *why)
{
	if (!si_active)
		return;
	si_active = 0;
	si_hold = mono_f() + si_quiet;   /* again only after the whole quiet (a collision with a wallpad that came back) */
	logmsg("rs485: stand-in ends (%s) after %ld rounds, %ld packets in %.0f s", why, si_rounds, si_packets, mono_f() - si_since);
}

/* one step of our round: the next packet once the bus is free and the device had its time to answer */
static void si_step(double now)
{
	if (!si_cfg || fd < 0 || !nslot || !tx_now()) {
		si_stop(fd < 0 ? "no port" : !nslot ? "no round" : "sending is off");
		return;
	}
	if (!si_active) {
		if (now - last_wp < si_quiet || now - last_byte < 1.0 || now < si_hold)
			return;
		si_active = 1;
		si_pos = nslot;   /* a round starts at once */
		si_round_at = now - si_round_s;
		si_bad0 = bus.bad;
		si_rounds = si_packets = 0;
		si_since = now;
		si_starts++;
		logmsg("rs485: the wallpad has said nothing for %.0f s: LANcap polls the bus in its place (%d slots)", now - last_wp, nslot);
	}
	if (bus.bad != si_bad0) {
		si_stop("bytes that fit no packet: maybe the wallpad");
		return;
	}
	if (bus.len)
		return;   /* a packet is coming in */
	if (cur_on && attempts && just_sent && now - sent_at < 0.2)
		return;   /* a pad's command waits for its reply */
	if (si_packets) {
		if (!si_replied && now - si_sent < 0.07)
			return;   /* the device's time to answer (35-39 ms on the real bus) */
		if (now - last_byte < 0.01)
			return;
	}
	if (si_pos >= nslot) {
		if (now - si_round_at < si_round_s)
			return;
		if ((cur_on || nqueue) && now - last_byte < gap_s + LATE_S + 0.02)
			return;   /* a pad's command goes in this pause: a long round must not take it away */
		si_pos = 0;
		si_round_at = now;
		si_rounds++;
	}
	struct slot *sl = &slots[si_pos++];
	const unsigned char *p = sl->p[sl->next];
	int n = sl->n[sl->next];
	sl->next = (sl->next + 1) % sl->nv;
	ssize_t w = write(fd, p, (size_t)n);
	if (w != n) {
		logmsg("rs485: stand-in: the port took %zd of %d bytes", w, n);
		si_stop("the port does not take bytes");
		return;
	}
	si_packets++;
	si_sent = now;
	si_replied = 0;
	just_sent = 0;   /* what follows answers our poll, never a pad's command */
	q_close();
	memcpy(q, p, (size_t)n);   /* the reply reads in our packet's context and goes to the pads as a pair */
	qn = n;
	q_open = 0;
	rsbus_query(&bus, p[0], p[1]);
	memcpy(echo, p, (size_t)n);
	echo_n = n;
	echo_pos = 0;
	echo_at = now;
	last_byte = now;
}

static void on_packet(void *ctx, const unsigned char *p, int n)
{
	(void)ctx;
	last_pkt = mono_f();
	/* Door bells as the P4 knows them (A1..A6 <31 home door | 32 common door | 3E over> ..), not yet seen in this home:
	 * logged when they come so a real press can confirm them (receive only, user to be asked before they are used). */
	if (n >= 3 && p[0] >= 0xa1 && p[0] <= 0xa6 && p[1] != 0x5a) {
		static double at;
		static unsigned char lastp[8];
		if (memcmp(lastp, p, (size_t)(n < 8 ? n : 8)) || mono_f() - at > 15) {
			char h[2 * RS_PKT_MAX + 1];
			hex_enc(p, (size_t)n, h);
			logmsg("rs485: intercom packet %s (bell candidate, unconfirmed)", h);
			memcpy(lastp, p, (size_t)(n < 8 ? n : 8));
			at = mono_f();
		}
	}
	if (p[0] != 0xb0) {   /* the wallpad speaks */
		double now = mono_f();
		if (now - last_wp > 5) {   /* its own polling (again): the round is learned only from a long stretch of it */
			wp_run_from = now;
			nlearn = 0;
		}
		last_wp = now;
		si_stop("the wallpad speaks again");
		learn_note(p, n, now);
		just_sent = 0;   /* a later reply answers its query, not our packet */
		q_close();
		memcpy(q, p, (size_t)n);
		qn = n;
		q_open = 1;
		send_slot = p[1] == 0x5a && p[0] != 0xae;
		return;
	}
	send_slot = 0;
	si_replied = 1;
	int ours = just_sent && cur_on && attempts > 0;
	just_sent = 0;
	if (ours && n >= 3 && (p[1] == cur.ci.r1 || p[1] == cur.ci.r2) && (cur.ci.grp == 0xff || p[2] == cur.ci.grp)) {
		char r[64], h[2 * RS_PKT_MAX + 1];
		hex_enc(p, (size_t)n, h);
		snprintf(r, sizeof r, "ok|%s", h);
		result(&cur, r);
		trace_log("confirmed");
		n_ok++;
		cur_on = 0;
		/* every subscribed pad sees what changed, once: not kept, so a pad that subscribes later is not told an old
		 * command's answer after the newer polled state (seen by the tab app's review) */
		struct pair cp;
		char l[96];
		memcpy(cp.q, cur.pkt, (size_t)cur.n);
		cp.qn = (unsigned char)cur.n;
		memcpy(cp.r, p, (size_t)n);
		cp.rn = (unsigned char)n;
		pair_line(l, sizeof l, &cp);
		to_subs(l);
		q_open = 0;
		return;
	}
	if (qn) {
		pair_seen(q, qn, p, n, refresh);
		q_open = 0;
	}
}

static speed_t speed_of(int b)
{
	switch (b) {
	case 1200: return B1200;
	case 2400: return B2400;
	case 4800: return B4800;
	case 9600: return B9600;
	case 19200: return B19200;
	case 38400: return B38400;
	case 57600: return B57600;
	case 115200: return B115200;
	}
	return 0;
}

static void port_close(const char *why)
{
	if (fd < 0)
		return;
	logmsg("rs485: %s closed (%s)", dev, why);
	close(fd);
	fd = -1;
	bus.len = 0;
	q_open = 0;
	qn = 0;
	send_slot = just_sent = 0;
	if (cur_on)
		cur_fail("down");
	while (nqueue) {
		result(&queue[--nqueue], "fail|down");
		n_fail++;
	}
}

static void port_open(void)
{
	struct termios t;
	open_try = mono_f();
	int f = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	if (f < 0) {
		static int said;
		if (!said)
			logmsg("rs485: %s: %s (tried again every 5 s)", dev, strerror(errno));
		said = 1;
		return;
	}
	if (tcgetattr(f, &t) == 0) {   /* a pty in the tests has no line settings worth the name: not an error there */
		cfmakeraw(&t);
		t.c_cflag &= ~(tcflag_t)(CSTOPB | CRTSCTS | PARENB | PARODD);
		t.c_cflag |= CLOCAL | CREAD;
		if (parity == 'E')
			t.c_cflag |= PARENB;
		else if (parity == 'O')
			t.c_cflag |= PARENB | PARODD;
		t.c_iflag &= ~(tcflag_t)(IXON | IXOFF | IXANY | INPCK | ISTRIP);
		t.c_iflag |= IGNPAR;   /* a byte with a parity error is not handed on */
		t.c_cc[VMIN] = 1;   /* with 0 an empty line reads as 0 bytes, which is how a port that went away reads */
		t.c_cc[VTIME] = 0;
		cfsetispeed(&t, speed_of(baud));
		cfsetospeed(&t, speed_of(baud));
		if (tcsetattr(f, TCSANOW, &t) != 0)
			logmsg("rs485: %s: line settings not taken (%s)", dev, strerror(errno));
		tcflush(f, TCIOFLUSH);
	}
	fd = f;
	last_byte = mono_f();
	logmsg("rs485: %s open, %d baud 8%c1, %s", dev, baud, parity, tx_on ? "commands are sent" : "read only (RSBUS_TX=0)");
}

void rs485_init(void)
{
	const char *d = cfg("RSBUS_DEV"), *p = cfg_or("RSBUS_PARITY", "E");
	on = cfg_int("RSBUS", 0, 0) == 1;
	tx_on = cfg_int("RSBUS_TX", 0, 0) == 1;
	baud = cfg_int("RSBUS_BAUD", 9600, 1200);
	refresh = cfg_int("RSBUS_REFRESH", 5, 1);
	gap_s = cfg_int("RSBUS_GAP_MS", 100, 30) / 1000.0;
	parity = (*p == 'O' || *p == 'o') ? 'O' : (*p == 'N' || *p == 'n') ? 'N' : 'E';
	si_cfg = cfg_int("RSBUS_STANDIN", 0, 0) == 1;
	si_quiet = cfg_int("RSBUS_STANDIN_QUIET", 30, 5);
	si_round_s = cfg_int("RSBUS_ROUND_MS", 1200, 500) / 1000.0;
	learn_min_s = cfg_int("RSBUS_LEARN_S", 600, 5);
	snprintf(round_file, sizeof round_file, "%s", cfg_or("RSBUS_ROUND_FILE", "/var/lib/lancap/rsbus-round.conf"));
	last_wp = wp_run_from = mono_f();   /* the quiet counts from the start, and so does the learning */
	bus.pkt = on_packet;
	if (!on)
		return;
	if (!d || !*d || strlen(d) >= sizeof dev) {
		on = 0;
		logmsg("rs485: off: RSBUS=1 needs RSBUS_DEV (the serial port; none is assumed)");
		return;
	}
	if (!speed_of(baud)) {
		on = 0;
		logmsg("rs485: off: RSBUS_BAUD %d is not a speed this program sets", baud);
		return;
	}
	snprintf(dev, sizeof dev, "%s", d);
	if (si_cfg)
		round_load();
	port_open();
}

void rs485_readable(void)
{
	unsigned char b[256];
	if (fd < 0)
		return;
	for (int turn = 0; turn < 8; turn++) {
		ssize_t k = read(fd, b, sizeof b);
		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return;
		if (k <= 0) {   /* an adapter pulled out reads 0 or EIO */
			port_close(k ? strerror(errno) : "end of file");
			return;
		}
		last_byte = mono_f();
		if (heard_on && heard_n < (int)sizeof heard) {
			size_t c = sizeof heard - (size_t)heard_n;
			if (!heard_n)
				tr_first_ms = (int)((last_byte - tr_at) * 1000);
			if (c > (size_t)k)
				c = (size_t)k;
			memcpy(heard + heard_n, b, c);
			heard_n += (int)c;
		}
		size_t o = 0;
		/* a module that hears its own transmitter gives our packet back: it is not the wallpad's */
		while (o < (size_t)k && echo_pos < echo_n) {
			if (last_byte - echo_at > 0.2 || b[o] != echo[echo_pos]) {
				echo_n = 0;
				break;
			}
			echo_pos++;
			o++;
		}
		if (o < (size_t)k)
			rsbus_feed(&bus, b + o, (size_t)k - o);
	}
}

static int pace_ok(const struct rs_cmd *ci, double now, int take)
{
	int i;
	for (i = 0; i < npace; i++)
		if (pace[i].kind == ci->kind && pace[i].target == ci->target)
			break;
	if (i == npace) {
		if (!take)
			return 1;
		if (npace == NPACE) {
			i = 0;
			for (int k = 1; k < NPACE; k++)
				if (pace[k].last < pace[i].last)
					i = k;
		} else {
			npace++;
		}
		pace[i].kind = ci->kind;
		pace[i].target = ci->target;
		pace[i].count = 0;
		pace[i].window = now;
	} else if (pace[i].count) {
		if (now - pace[i].last < 1.0)
			return 0;
		if (now - pace[i].window < 60 && pace[i].count >= 8)
			return 0;
	}
	if (take) {
		if (now - pace[i].window >= 60) {
			pace[i].window = now;
			pace[i].count = 0;
		}
		pace[i].count++;
		pace[i].last = now;
	}
	return 1;
}

static void queue_drop(int i)
{
	memmove(queue + i, queue + i + 1, sizeof *queue * (size_t)(nqueue - i - 1));
	nqueue--;
}

void rs485_tick(void)
{
	if (!on)
		return;
	double now = mono_f();
	if (fd < 0) {
		if (now - open_try >= 5)
			port_open();
	} else {
		if (bus.len && now - last_byte > QUIET_S)
			rsbus_idle(&bus);
		if (q_open && now - last_byte > 0.5)   /* the wallpad said something and then nothing at all */
			q_close();
	}
	char sig[12];
	state_sig(sig, sizeof sig);
	if (strcmp(state_sent, sig) || now - status_at >= 30)
		status_push();
	/* a pad whose link is gone has given the command up (it shows "failed", the user presses again): what was not on
	 * the bus yet is not sent for it any more */
	for (int i = 0; i < nqueue; i++)
		if (!conn_by_id(queue[i].conn)) {
			logmsg("rs485: command %02x %02x dropped unsent (its pad's link is gone)", queue[i].pkt[0], queue[i].pkt[1]);
			n_fail++;
			queue_drop(i--);
		}
	if (cur_on && !attempts && !conn_by_id(cur.conn)) {
		logmsg("rs485: command %02x %02x dropped unsent (its pad's link is gone)", cur.pkt[0], cur.pkt[1]);
		n_fail++;
		cur_on = 0;
	}
	for (int i = 0; i < nqueue; i++)
		if (now - queue[i].at > TOTAL_S) {   /* a pad gives up after 20 s: sent later, the user would have pressed again */
			result(&queue[i], "fail|busy");
			n_fail++;
			queue_drop(i--);
		}
	if (fd >= 0) {
		learn_tick(now);
		si_step(now);
	}
	if (!cur_on && nqueue) {
		for (int i = 0; i < nqueue; i++)
			if (pace_ok(&queue[i].ci, now, 0)) {
				cur = queue[i];
				queue_drop(i);
				pace_ok(&cur.ci, now, 1);
				cur_on = 1;
				cur_at = cur.at;
				attempts = 0;
				just_sent = 0;
				break;
			}
	}
	if (!cur_on)
		return;
	if (fd < 0) {
		cur_fail("down");
		return;
	}
	if (!tx_on || kill_switch()) {
		cur_fail("tx");
		return;
	}
	if (attempts && now - sent_at <= REPLY_S)
		return;
	if (attempts >= ATTEMPTS || now - cur_at > TOTAL_S) {
		cur_fail(attempts ? "noreply" : "busy");
		return;
	}
	/* early in the pause only: our packet and its reply take 55 ms, and the pause may end after 240 ms (seen: a command
	 * that came 470 ms into the pause ran into the next round). Later than that it waits for the next pause; a bus that
	 * has been silent for a second has no rounds to run into. */
	double quiet = now - last_byte;
	if (!(bus.len == 0 && quiet >= gap_s && (quiet <= gap_s + LATE_S || quiet >= SILENT_S)))
		return;
	ssize_t w = write(fd, cur.pkt, (size_t)cur.n);
	if (w != cur.n) {
		if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
			port_close(strerror(errno));
		else
			logmsg("rs485: the port took %zd of %d bytes", w, cur.n);
		return;
	}
	if (!attempts)   /* the second apart counts from what was on the bus, not from when it began to wait */
		for (int i = 0; i < npace; i++)
			if (pace[i].kind == cur.ci.kind && pace[i].target == cur.ci.target)
				pace[i].last = now;
	trace_log("not confirmed");   /* the try before this one */
	heard_on = 1;
	heard_n = 0;
	tr_first_ms = -1;
	tr_try = attempts + 1;
	tr_slot = q[0];
	tr_quiet_ms = (int)((now - last_byte) * 1000);
	tr_at = now;
	n_sent++;
	attempts++;
	sent_at = now;
	just_sent = 1;
	send_slot = 0;
	q_close();
	memcpy(q, cur.pkt, (size_t)cur.n);   /* what follows reads in our packet's context */
	qn = cur.n;
	q_open = 0;
	rsbus_query(&bus, cur.pkt[0], cur.pkt[1]);
	memcpy(echo, cur.pkt, (size_t)cur.n);
	echo_n = cur.n;
	echo_pos = 0;
	echo_at = now;
	last_byte = now;   /* our own bytes are on the line now */
}

int rs485_wait_ms(void)
{
	if (!on || fd < 0)
		return -1;
	/* only as early as something can happen: the end of a packet (30 ms of quiet), a wallpad packet left without a
	 * reply (0.5 s), the moment to send, the next try */
	double now = mono_f(), due = 1e18, t;
	if (bus.len)
		due = last_byte + QUIET_S;
	if (q_open && (t = last_byte + 0.5) < due)
		due = t;
	if (nqueue && !cur_on && (t = now + 0.1) < due)
		due = t;   /* waits for its second apart */
	if (cur_on) {
		if (attempts && now - sent_at <= REPLY_S)
			t = sent_at + REPLY_S;
		else
			t = last_byte + (now - last_byte > gap_s + LATE_S ? SILENT_S : gap_s);
		if (t < due)
			due = t;
	}
	if (si_cfg && nslot && tx_now()) {   /* our round's next step; or the moment the quiet is long enough */
		if (!si_active) {
			t = last_wp + si_quiet > last_byte + 1.0 ? last_wp + si_quiet : last_byte + 1.0;
			if (t < si_hold)
				t = si_hold;
		} else if (si_pos >= nslot) {
			t = si_round_at + si_round_s;
			if ((cur_on || nqueue) && t < last_byte + gap_s + LATE_S + 0.02)
				t = last_byte + gap_s + LATE_S + 0.02;
		} else if (!si_packets) {
			t = now;
		} else {
			t = si_replied ? last_byte + 0.01 : si_sent + 0.07;
		}
		if (t < now + 0.002)
			t = now + 0.002;   /* never a loop of zero waits (a byte still coming in, a command waiting for its reply) */
		if (t < due)
			due = t;
	}
	if (due > 1e17)
		return -1;
	t = (due - now) * 1000 + 1;
	return t < 1 ? 1 : t > 1000 ? 1000 : (int)t;
}

static void cmd_send(struct conn *c, const char *id, const char *hex)
{
	struct rcmd r;
	char l[64];
	const char *why = NULL;
	size_t hl = strlen(hex);
	memset(&r, 0, sizeof r);
	r.conn = c->id;
	r.at = mono_f();
	snprintf(r.id, sizeof r.id, "%s", id);
	if (!on)
		why = "off";
	else if (hl < 6 || hl > 20 || hl % 2 || hex_dec(hex, hl, r.pkt) != (long)(hl / 2) || !rsbus_cmd_ok(r.pkt, (int)(hl / 2), &r.ci))
		why = "form";
	else if (!tx_on || kill_switch())
		why = "tx";
	else if (fd < 0)
		why = "down";
	if (why) {
		snprintf(l, sizeof l, "RS|R|%s|fail|%s", id, why);
		queue_line(c, l);
		if (strcmp(why, "off"))
			logmsg("rs485: a pad's command refused (%s)", why);
		return;
	}
	r.n = (int)(hl / 2);
	r.pkt[r.n] = rsbus_sum(r.pkt, r.n);
	r.n++;
	/* the same thing from the same pad again: only the newest waits */
	for (int i = 0; i < nqueue; i++)
		if (queue[i].conn == r.conn && queue[i].ci.kind == r.ci.kind && queue[i].ci.target == r.ci.target) {
			result(&queue[i], "fail|replaced");
			queue_drop(i);
			break;
		}
	if (nqueue == NQUEUE) {
		snprintf(l, sizeof l, "RS|R|%s|fail|full", id);
		queue_line(c, l);
		return;
	}
	queue[nqueue++] = r;
}

static int digits_n(const char *s)
{
	int n = 0;
	while (s[n] >= '0' && s[n] <= '9')
		n++;
	return s[n] ? -1 : n;
}

int rs485_cmd(struct conn *c, const char *s0, size_t n)
{
	char s[72], *w[4], *save = NULL;
	int nw = 0;
	if (n < 3 || n > 63 || memcmp(s0, "RS|", 3))
		return 0;
	memcpy(s, s0, n);
	s[n] = 0;
	if (strstr(s, "||") || s[n - 1] == '|')
		return 1;   /* ours, but no form of it: nothing is answered */
	for (char *t = strtok_r(s, "|", &save); t && nw < 4; t = strtok_r(NULL, "|", &save))
		w[nw++] = t;
	if (strtok_r(NULL, "|", &save))
		return 1;
	if (nw == 3 && !strcmp(w[1], "SUB") && (!strcmp(w[2], "0") || !strcmp(w[2], "1"))) {
		char l[96];
		c->rs_sub = on && w[2][0] == '1';
		status_line(l, sizeof l);
		queue_line(c, l);
		if (c->rs_sub)
			for (int i = 0; i < ncache; i++) {
				if (mono_f() - cache[i].seen > 30)
					continue;   /* a device that answers no more is not shown as if it did */
				pair_line(l, sizeof l, &cache[i]);
				queue_line(c, l);
			}
	} else if (nw == 4 && !strcmp(w[1], "C") && digits_n(w[2]) >= 1 && digits_n(w[2]) <= 8) {
		cmd_send(c, w[2], w[3]);
	}
	return 1;
}

void rs485_status(char *o, size_t n)
{
	int subs = 0;
	struct conn *list[CONN_SNAP];
	int nc = conns_snapshot(list);
	for (int i = 0; i < nc; i++)
		subs += list[i]->rs_sub;
	int k = snprintf(o, n, "%s on %s, %d baud 8%c1; %lu packets, %lu bad bytes; %d pairs known, %ld lines to %d pad(s); commands %s: %ld sent, %ld confirmed, %ld failed, %d waiting",
			 state_now(), dev, baud, parity, bus.packets, bus.bad, ncache, n_lines, subs,
			 !tx_on ? "off (RSBUS_TX=0)" : kill_switch() ? "off (kill switch)" : "on", n_sent, n_ok, n_fail, nqueue + cur_on);
	if (si_cfg && k > 0 && (size_t)k < n)
		snprintf(o + k, n - (size_t)k, "; stand-in %s (round: %d slots; started %ld times, this time %ld rounds; wallpad heard %.0f s ago)",
			 si_active ? "POLLING" : nslot ? "waiting" : "no round yet", nslot, si_starts, si_active ? si_rounds : 0, mono_f() - last_wp);
}

void rs485_quit(void)
{
	if (fd >= 0)
		close(fd);
	fd = -1;
}
