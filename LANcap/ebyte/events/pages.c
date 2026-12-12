/* Complex-server pages (user approval 2026-12-10): read-only HTTP GETs to the complex server AS THE WALLPAD, on a pad's
 * request, plus a periodic sample of the current month's energy page. NOT approved and never requested: anything that
 * changes server state, the notice "userInfo" (사용자정보) page, the expense pages.
 *
 * Sent like the elevator poll (poll.c): raw frames on the apartment port with the wallpad's addresses (WP_IP/WP_MAC,
 * to HOP_MAC), source ports from the poll's range; the server's answers are read on the apartment port capture and kept
 * from the wallpad by a tc filter on the wallpad port (sport 80 to that range; with the broker links the relay drops
 * them as well). Guards: SERVER_PAGES=1, the kill switch (/run/lancap-poll-off), port roles confirmed, the wallpad's
 * address proven, the filter in place, one connection at a time (never with the poll's), never while the relay holds
 * a call (a request in flight is cut), an elevator call goes first (the page request is cut). Server: the one the
 * wallpad itself opened port 80 on (seen on the wallpad port, kept in PAGES_FILE), else SERVER_HTTP.
 *
 * Requests as the wallpad's browser sent them (HTTP/1.1, one per connection; headers Host, [Referer], User-Agent,
 * Counter, [Cookie], Pragma, Cache-Control, Proxy-Connection, Accept, Accept-Encoding, Accept-Language). A session's
 * first answer may be "500": asked once more (the wallpad did the same), with the JSESSIONID cookie once one came.
 *
 * Pad lines (UTF-8 only to the pad that asked; long replies through its paced queue, padx.c):
 *   ENERGY|<yyyy>|<mm>   -> ENERGY|<yyyymm>|<E|G|W|H|T>|<use>|<meter>|<unit> ... ENERGY|<yyyymm>|END|<n>
 *                           or ENERGY|<yyyymm>|FAIL|<busy|server|timeout|parse|off>
 *                           units: E kWh; G, W, H m3; T m3? (user instruction); cache 10 min per month; at most one
 *                           energy request to the server per 10 s (else the cache, else FAIL|busy)
 *   NOTICE|LIST          -> NOTICE|L|<id>|<yyyy-mm-dd|->|<all|own>|<pieces> + NOTICE|T|<id>|<n>|<piece> ... per notice,
 *                           NOTICE|END|<count>;  NOTICE|NEW|<id>|<yyyy-mm-dd|-> to every pad for a notice not seen before
 *   NOTICE|GET|<all|own>|<id> -> NOTICE|B|<id>|<n>|<piece> ... NOTICE|BEND|<id>|<pieces>;  NOTICE|FAIL|<reason>
 *   ELOG|<since epoch>   -> ELOG|S|<epoch>|<E>|<G>|<W>|<H>|<T> (meter values, - if missing) ... ELOG|END|<n>; then every
 *                           new sample is pushed to that pad (ENERGY_POLL_MIN, only with a synchronised clock; 288 kept)
 *   EDAY|<since yyyymmdd> -> EDAY|S|<yyyymmdd>|<E>|<G>|<W>|<H>|<T> ... EDAY|END|<n>  (the first sample between 00:00 and
 *                           01:00 local time of each day, 62 days, kept in PAGES_FILE);  ELOG|FAIL|off, EDAY|FAIL|off */
#include "pages.h"
#include "cctv.h"
#include "door.h"
#include "estore.h"
#include "elev.h"
#include "euckr.h"
#include "ev.h"
#include "irelay.h"
#include "padlink.h"
#include "padx.h"
#include "persist.h"
#include "pkt.h"
#include "poll.h"
#include "pparse.h"
#include "sides.h"
#include "wallpad.h"
#include "wclock.h"
#include "../common/proc.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <linux/if_packet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define BASE "/seoulapp/ezon_v2/8070/"
#define REQ_TIMEOUT 10
#define NSAMPLES 288
#define NDAYS 62
#define NSEEN 200
#define QMAXJOBS 6

static int on, emin;
static char srv_cfg[16], srv_seen[16], pages_file[512];
static char cookie[64];
static unsigned counter;

/* ---------------------------------------------------------------- jobs */
enum { J_ENERGY, J_NLIST, J_NGET, J_RAW };   /* J_RAW: a request of another module (CCTV) */
struct job {
	int kind;
	int y, m;           /* ENERGY (0 = the current month: the periodic sample) */
	int own;            /* NGET: 0 all, 1 own */
	char id[16];
	uint64_t who[8];    /* the pads that asked */
	int nwho;
	int step, page, tries;
	struct notice_list nl[2];   /* NLIST: all.do pages, ones.do */
	struct buf acc;     /* NGET: the detail's content address */
	char date[11];
	/* J_RAW: the request bytes as they go, to this host; the answer to cb (raw and body only during the call) */
	char host[16];
	char *raw_req;
	double tmo;
	pages_raw_cb cb;
	int tag;
};
static struct job *jobs[QMAXJOBS];
static int njobs;

/* ---------------------------------------------------------------- caches and kept values */
struct ecache {
	int ym;
	double at;
	struct energy e;
};
static struct ecache ec[24];
static int nec;
static double last_energy_req = -1e9, list_at = -1e9, next_req_at;
static struct buf list_lines;   /* the last NOTICE|LIST answer: L/T lines "\n"-separated, records "\x1e"-separated */
static int list_count;
static char seen[NSEEN][32];
static int listed;   /* a notice list was read before: from then on an unknown notice is news */
static int nseen;

struct sample {
	long long at;
	char v[5][16];
};
static struct sample S[NSAMPLES];
static int ns;
static struct {
	int day;
	char v[5][16];
} D[NDAYS];
static int nd;
static long next_sample;
static int dirty;
static long saved_at = NEVER;
/* the months before this one, read once each from the server and kept (estore.c): one request a minute at most, only
 * when nothing else waits, until three months in a row hold nothing or ENERGY_BACKFILL_MONTHS (default 240) are done */
static int bf_months, bf_done, bf_fails;
static long bf_at, store_at = NEVER;


static long bf_every(void)   /* seconds between two months of the history */
{
#ifdef LANCAP_TEST_HOOKS
	const char *e = getenv("LANCAP_TEST_BACKFILL_SEC");   /* host/ASan builds only */
	if (e && atoi(e) > 0)
		return atoi(e);
#endif
	return 60;
}

static long sample_every(void)   /* seconds */
{
#ifdef LANCAP_TEST_HOOKS
	const char *e = getenv("LANCAP_TEST_SAMPLE_SEC");   /* host/ASan builds only: faster samples for the tests */
	if (e && atoi(e) > 0)
		return atoi(e);
#endif
	return emin * 60L;
}

int pages_on(void) { return on; }
int elog_on(void) { return emin > 0; }

/* ---------------------------------------------------------------- persistence */
static int load_line(char *l, void *ctx)
{
	(void)ctx;
	char a[64];
	int day;
	char v[5][16];
	if (sscanf(l, "SERVER=%15s", a) == 1) {
		unsigned char b[4];
		if (ip_parse(a, b))
			snprintf(srv_seen, sizeof srv_seen, "%s", a);
	} else if (!strncmp(l, "LISTED=1", 8) || !strncmp(l, "SEEN=listed", 11)) {
		listed = 1;
	} else if (sscanf(l, "SEEN=%31s", a) == 1 && nseen < NSEEN) {
		snprintf(seen[nseen++], sizeof seen[0], "%s", a);
	} else if (sscanf(l, "DAY=%d %15s %15s %15s %15s %15s", &day, v[0], v[1], v[2], v[3], v[4]) == 6 && nd < NDAYS &&
		   day >= 20000101 && day <= 20991231) {
		D[nd].day = day;
		for (int i = 0; i < 5; i++)
			snprintf(D[nd].v[i], sizeof D[nd].v[i], "%s", is_number(v[i]) && strlen(v[i]) <= 8 ? v[i] : "-");   /* EDAY stays <= 63 */
		nd++;
	}
	return 0;
}

static void save_now(void)
{
	struct buf o = { 0 };
	buf_adds(&o, "# lancap-events: complex-server pages (the server the wallpad used, notices seen, daily meter values)\n");
	if (srv_seen[0])
		buf_addf(&o, "SERVER=%s\n", srv_seen);
	for (int i = 0; i < nseen; i++)
		buf_addf(&o, "SEEN=%s\n", seen[i]);
	if (listed)
		buf_adds(&o, "LISTED=1\n");
	for (int i = 0; i < nd; i++)
		buf_addf(&o, "DAY=%d %s %s %s %s %s\n", D[i].day, D[i].v[0], D[i].v[1], D[i].v[2], D[i].v[3], D[i].v[4]);
	save_file(pages_file, (const char *)BUF_D(&o), o.len, "pages");
	buf_free(&o);
	dirty = 0;
	saved_at = mono_s();
}

void pages_flush(void)
{
	if (on && dirty)
		save_now();
	if (on)
		estore_flush();
}

/* ---------------------------------------------------------------- the reply filter on the wallpad port */
static int filter_ok_cached = -1;
static long filter_at = NEVER;

static void filter_set(void)
{
	char cmd[400];
	const char *ifs[2] = { WAN_IF, LAN_IF };
	for (int i = 0; i < 2; i++) {   /* an earlier run's (also with the ports the other way round) */
		snprintf(cmd, sizeof cmd, "tc filter del dev %s egress prio 12 2>/dev/null", ifs[i]);
		run_sh(cmd);
	}
	if (!on)
		return;
	snprintf(cmd, sizeof cmd,
		 "tc qdisc add dev %s clsact 2>/dev/null; tc filter add dev %s egress prio 12 protocol ip u32 match ip protocol 6 0xff "
		 "match ip sport 80 0xffff match ip dport %d 0xffc0 action drop",
		 LAN_IF, LAN_IF, PBASE);
	if (run_sh(cmd) != 0)
		logmsg("pages: the reply filter on %s could not be set: nothing is requested", LAN_IF);
	filter_ok_cached = -1;
}

static int filter_ok(void)
{
	if (filter_ok_cached >= 0 && (mono_s() - filter_at < 30 || relay_busy()))
		return filter_ok_cached;
	filter_at = mono_s();
	char cmd[160], want[48];
	snprintf(cmd, sizeof cmd, "tc filter show dev %s egress 2>/dev/null", LAN_IF);
	char *o = run_capture(cmd);
	snprintf(want, sizeof want, "0050%04x/ffffffc0 at 20", PBASE & 0xffff);
	filter_ok_cached = o && strstr(o, want) && strstr(o, "drop") ? 1 : 0;
	free(o);
	return filter_ok_cached;
}


/* ---------------------------------------------------------------- init */
void pages_init(void)
{
	on = !strcmp(cfg_or("SERVER_PAGES", "0"), "1");
	emin = cfg_int("ENERGY_POLL_MIN", 10, 0);
	const char *s = cfg("SERVER_HTTP");
	unsigned char b[4];
	srv_cfg[0] = 0;
	if (s && *s && ip_parse(s, b))
		snprintf(srv_cfg, sizeof srv_cfg, "%s", s);
	s = cfg("PAGES_FILE");
	if (s && *s) {
		snprintf(pages_file, sizeof pages_file, "%s", s);
	} else {
		const char *sl = strrchr(LEARN_FILE, '/');
		size_t dl = sl ? (size_t)(sl - LEARN_FILE + 1) : 0;
		snprintf(pages_file, sizeof pages_file, "%.*spages.conf", (int)dl, LEARN_FILE);
	}
	/* local time for the daily values (the daemon formats no other local time) */
	const char *tz = cfg_or("ENERGY_TZ", "Asia/Seoul");
	char zp[160];
	struct stat st;
	snprintf(zp, sizeof zp, "/usr/share/zoneinfo/%s", tz);
	if (!strcmp(tz, "Asia/Seoul") && stat(zp, &st) != 0)
		tz = "KST-9";   /* no zone files on the board: the same rule written out (no summer time) */
	setenv("TZ", tz, 1);
	tzset();
	if (!on) {
		filter_set();   /* a filter of an earlier run goes */
		return;
	}
	if (PBASE % 64) {
		on = 0;
		logmsg("pages: off: POLL_PORT_BASE %d is not a multiple of 64 (the reply filter needs it)", PBASE);
		return;
	}
	read_lines(pages_file, load_line, NULL);
	{
		char ef[540];
		s = cfg("ENERGY_FILE");
		if (s && *s) {
			snprintf(ef, sizeof ef, "%s", s);
		} else {
			snprintf(ef, sizeof ef, "%s", pages_file);
			char *sl = strrchr(ef, '/');
			snprintf(sl ? sl + 1 : ef, 16, "energy.bin");
		}
		estore_init(ef, cfg_int("ENERGY_RESERVE_MB", 10, 0));
		for (int i = 0; i < nd; i++)   /* the days kept before there was a store */
			estore_day_put(D[i].day, D[i].v);
		bf_months = cfg_int("ENERGY_BACKFILL_MONTHS", 240, 0);
		bf_at = mono_s() + (bf_every() < 45 ? bf_every() : 45);
	}
	filter_set();
	next_sample = mono_s() + (sample_every() < 20 ? sample_every() : 20);
#ifdef LANCAP_TEST_HOOKS
	{   /* LANCAP_TEST_ELOG_FILL=N (host/ASan builds only): N made-up samples, 5 min apart up to now (the ELOG reply test) */
		const char *f = getenv("LANCAP_TEST_ELOG_FILL");
		int n = f ? atoi(f) : 0;
		long long now = wall_now();
		for (int i = 0; i < n && ns < NSAMPLES; i++) {
			S[ns].at = now - (long long)(n - i) * 300;
			for (int k = 0; k < 5; k++)
				snprintf(S[ns].v[k], sizeof S[ns].v[k], "%d.%d", 1000 + i, k);
			ns++;
		}
	}
#endif
	logmsg("pages ON: complex-server pages on request%s; server %s", emin ? "" : " (no energy samples: ENERGY_POLL_MIN=0)",
	       srv_cfg[0] ? srv_cfg : srv_seen[0] ? srv_seen : "not known yet (the wallpad's own page request or SERVER_HTTP)");
}

/* SERVER_HTTP set: only that address. Else the one the wallpad itself opened port 80 to. */
static const char *server(void)
{
	if (srv_cfg[0])
		return srv_cfg;
	return cctv_host_index(srv_seen) >= 0 ? "" : srv_seen;   /* an older build may have learned a camera */
}

void pages_wallpad_syn(const struct seg *t)   /* the wallpad opens port 80 itself: that is its server */
{
	if (!on || srv_cfg[0] || (t->fl & 0x12) != 0x02 || !WALLPAD[0] || strcmp(t->sa, WALLPAD) || !strcmp(srv_seen, t->da))
		return;
	if (cctv_host_index(t->da) >= 0)   /* its CCTV screen (a camera server), not its page server */
		return;
	snprintf(srv_seen, sizeof srv_seen, "%s", t->da);
	logmsg("pages: the wallpad's own page server is %s", srv_seen);
	dirty = 1;
}

/* ---------------------------------------------------------------- the connection */
enum { H_IDLE, H_SYN, H_DATA, H_CLOSING };
static int h_state = H_IDLE, h_port, h_eof;
static uint32_t h_isn, h_snd, h_rcv;
static struct buf h_req, h_raw;
static double h_deadline;
static char h_srv[16], h_path[200];
static int txs = -1, ifidx;
static double h_last_tx = -1e9;   /* when the last frame went out (pages_quit keeps the filter a moment after it) */

static int tx(uint8_t flags, const unsigned char *data, int dl, const unsigned char *opts, int ol)
{
	if (!(sides_ready() && !kill_switch()))   /* the last gate for every frame */
		return 0;
	if (relay_busy() && !(flags & 0x04))   /* a lobby call is answered: only the reset that ends the request */
		return 0;
	h_last_tx = mono_f();
	if (txs < 0) {
		char path[160], v[32] = "";
		snprintf(path, sizeof path, "/sys/class/net/%s/ifindex", WAN_IF);
		FILE *f = fopen(path, "re");
		if (!f)
			return 0;
		if (!fgets(v, sizeof v, f))
			v[0] = 0;
		fclose(f);
		txs = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, 0);   /* send only */
		if (txs < 0) {
			logmsg("pages: raw socket: %s", strerror(errno));
			return 0;
		}
		ifidx = atoi(v);
	}
	static unsigned char fr[14 + 20 + 60 + 1500];
	if (dl > 1400)
		return 0;
	unsigned char sip[4], dip[4], *ip = fr + 14, *tcp = fr + 34;
	int hl = 20 + ol, tl = hl + dl;
	ip_parse(WP_IP, sip);
	ip_parse(h_srv, dip);
	memset(fr, 0, 34 + (size_t)tl + 60);
	put16(tcp, (uint16_t)h_port);
	put16(tcp + 2, 80);
	put32(tcp + 4, flags & 0x02 ? h_isn : h_snd);
	put32(tcp + 8, flags & 0x10 ? h_rcv : 0);
	tcp[12] = (unsigned char)((hl / 4) << 4);
	tcp[13] = flags;
	put16(tcp + 14, 16384);
	if (ol)
		memcpy(tcp + 20, opts, (size_t)ol);
	if (dl)
		memcpy(tcp + hl, data, (size_t)dl);
	put16(tcp + 16, l4_csum(sip, dip, 6, tcp, (size_t)tl));
	mac_parse(HOP_MAC, fr);
	mac_parse(WP_MAC, fr + 6);
	fr[12] = 0x08;
	ip[0] = 0x45;
	put16(ip + 2, (uint16_t)(20 + tl));
	put16(ip + 4, (uint16_t)(rnd32() & 0xffff));
	put16(ip + 6, 0x4000);
	ip[8] = 64;
	ip[9] = 6;
	memcpy(ip + 12, sip, 4);
	memcpy(ip + 16, dip, 4);
	put16(ip + 10, inet_csum(ip, 20));
	int len = 34 + tl < 60 ? 60 : 34 + tl;
	struct sockaddr_ll sa;
	memset(&sa, 0, sizeof sa);
	sa.sll_family = AF_PACKET;
	sa.sll_protocol = htons(0x0800);
	sa.sll_ifindex = ifidx;
	sa.sll_halen = 6;
	memcpy(sa.sll_addr, fr, 6);
	if (sendto(txs, fr, (size_t)len, 0, (struct sockaddr *)&sa, sizeof sa) >= 0)
		return 1;
	logmsg("pages: send: %s", strerror(errno));
	return 0;
}

int pages_busy(void) { return h_state == H_SYN || h_state == H_DATA; }

static void result(int ok, const char *why, struct http_resp *r);

static void conn_end(int rst)
{
	if (rst && h_state != H_IDLE)
		tx(0x14, NULL, 0, NULL, 0);
	h_state = H_IDLE;
	buf_clear(&h_raw);
	buf_clear(&h_req);
}

void pages_abort(const char *why)   /* an elevator call or a lobby call goes first */
{
	if (!pages_busy())
		return;
	logmsg("pages: request for %s cut: %s", h_path, why);
	conn_end(1);
	result(0, "busy", NULL);
}

void pages_quit(void)
{
	if (!on)
		return;
	/* a connection still open is reset first, and the filter stays until the server's last segments of a connection
	   that just ended have come (else they would reach the wallpad, which answers them with a RST) */
	if (h_state != H_IDLE)
		conn_end(1);
	double wait = h_last_tx + 0.5 - mono_f();
	if (wait > 0)
		usleep((useconds_t)(wait * 1e6));
	char cmd[160];
	snprintf(cmd, sizeof cmd, "tc filter del dev %s egress prio 12 2>/dev/null", LAN_IF);
	run_sh(cmd);
}

/* why no request can go now ("" = it can); *code: the pad's reason */
static const char *blocked(const char **code, int need_server)
{
	*code = "off";
	if (!on)
		return "SERVER_PAGES is off";
	if (kill_switch())
		return "kill switch";
	if (!sides_ready())
		return "the port roles are not confirmed";
	if (!(wallpad_known() && !strcmp(WALLPAD_SRC, "proven") && WP_IP[0] && !strcmp(WALLPAD, WP_IP) && strchr(WP_MAC, ':') &&
	      strchr(HOP_MAC, ':')))
		return "the wallpad's address is not proven or its request not learned";
	*code = "server";
	if (need_server && !server()[0])
		return "no server address (the wallpad's own page request not seen, SERVER_HTTP not set)";
	*code = "off";
	if (!filter_ok())
		return "the reply filter is missing on the wallpad port";
	*code = "busy";
	if (relay_busy())
		return "a lobby call is being answered";
	char d;
	if (!poll_idle() || call_pending(&d))
		return "the elevator poll is using the connection";
	return "";
}

static void req_send(const char *path, const char *referer)
{
	snprintf(h_path, sizeof h_path, "%s", path);
	snprintf(h_srv, sizeof h_srv, "%s", server());
	buf_clear(&h_req);
	buf_addf(&h_req, "GET %s HTTP/1.1\r\nHost: %s\r\n", path, h_srv);
	if (referer && cookie[0])   /* the first request of a session had none */
		buf_addf(&h_req, "Referer: HTTP://%s%s\r\n", h_srv, referer);
	buf_addf(&h_req, "User-Agent: Mozilla/4.0 (compatible;FUN)\r\nCounter: %u\r\n", ++counter);
	if (cookie[0])
		buf_addf(&h_req, "Cookie: JSESSIONID=%s\r\n", cookie);
	buf_adds(&h_req, "Pragma: No-Cache\r\nCache-Control: No-Cache\r\nProxy-Connection: Keep-Alive\r\nAccept: */*\r\n"
			 "Accept-Encoding: chunked\r\nAccept-Language: ko, *\r\n\r\n");
	h_port = poll_take_port();
	h_isn = poll_isn();
	h_snd = h_isn + 1;
	h_rcv = 0;
	h_eof = 0;
	buf_clear(&h_raw);
	h_deadline = mono_f() + REQ_TIMEOUT;
	h_state = H_SYN;
	next_req_at = mono_f() + 1;   /* requests at least 1 s apart */
	if (!tx(0x02, NULL, 0, (const unsigned char *)"\x02\x04\x05\xb4", 4)) {
		h_state = H_IDLE;
		result(0, "off", NULL);
	}
}

static void req_send_raw(const struct job *j)
{
	const char *sp = strchr(j->raw_req, ' ');
	snprintf(h_path, sizeof h_path, "%s %.*s", j->host, sp ? (int)strcspn(sp + 1, " \r\n") : 0, sp ? sp + 1 : "");
	snprintf(h_srv, sizeof h_srv, "%s", j->host);
	buf_clear(&h_req);
	buf_adds(&h_req, j->raw_req);
	h_port = poll_take_port();
	h_isn = poll_isn();
	h_snd = h_isn + 1;
	h_rcv = 0;
	h_eof = 0;
	buf_clear(&h_raw);
	h_deadline = mono_f() + j->tmo;
	h_state = H_SYN;
	next_req_at = mono_f() + 0.2;   /* the caller paces its own requests */
	if (!tx(0x02, NULL, 0, (const unsigned char *)"\x02\x04\x05\xb4", 4)) {
		h_state = H_IDLE;
		result(0, "off", NULL);
	}
}

static void got_all(void)
{
	struct http_resp r = { 0 };
	int k = http_parse(BUF_D(&h_raw), h_raw.len, h_eof, &r);
	if (k == 0) {
		http_resp_free(&r);
		return;
	}
	/* close politely: FIN (the server's FIN is acknowledged as it comes) */
	tx(0x11, NULL, 0, NULL, 0);
	h_snd++;
	h_state = h_eof ? H_IDLE : H_CLOSING;
	h_deadline = mono_f() + 2;
	if (k < 0) {
		logmsg("pages: %s: not an answer that can be read", h_path);
		result(0, "parse", NULL);
	} else {
		if (r.cookie[0] && !(njobs && jobs[0]->kind == J_RAW))
			snprintf(cookie, sizeof cookie, "%s", r.cookie);
		result(1, "", &r);
	}
	http_resp_free(&r);
}

void pages_pkt(const struct seg *t)   /* apartment port: the server's segments to our port */
{
	if (h_state == H_IDLE || t->sp != 80 || t->dp != h_port || strcmp(t->sa, h_srv) || strcmp(t->da, WP_IP))
		return;
	if (t->fl & 0x04) {   /* no RST back to a RST */
		int was = h_state;
		h_state = H_IDLE;
		if (was != H_CLOSING) {
			logmsg("pages: %s: the server reset the connection", h_path);
			result(0, "server", NULL);
		}
		return;
	}
	if (h_state == H_SYN) {
		if (!((t->fl & 0x12) == 0x12 && t->ack == h_isn + 1))
			return;
		h_rcv = t->seq + 1;
		if (!tx(0x18, BUF_D(&h_req), (int)h_req.len, NULL, 0)) {
			conn_end(1);
			result(0, "off", NULL);
			return;
		}
		h_snd += (uint32_t)h_req.len;
		h_state = H_DATA;
		return;
	}
	if ((t->plen || (t->fl & 1)) && t->seq != h_rcv) {   /* out of order or a repeat: say where we are */
		tx(0x10, NULL, 0, NULL, 0);
		return;
	}
	int fin = t->fl & 1;
	if (t->plen) {
		h_rcv += (uint32_t)t->plen;
		if (h_state == H_DATA) {
			if (h_raw.len + (size_t)t->plen > HTTP_MAX + 16384) {
				logmsg("pages: %s: the answer is too big", h_path);
				conn_end(1);
				result(0, "parse", NULL);
				return;
			}
			buf_add(&h_raw, t->p, (size_t)t->plen);
		}
	}
	if (fin) {
		h_rcv++;
		h_eof = 1;
	}
	if (!t->plen && !fin)   /* a bare ACK */
		return;
	if (h_state == H_CLOSING) {
		tx(0x10, NULL, 0, NULL, 0);
		if (fin)
			h_state = H_IDLE;
		return;
	}
	struct http_resp r = { 0 };
	int k = http_parse(BUF_D(&h_raw), h_raw.len, h_eof, &r);
	http_resp_free(&r);
	if (k == 0 && !h_eof) {   /* more to come */
		tx(0x10, NULL, 0, NULL, 0);
		return;
	}
	got_all();
}

/* ---------------------------------------------------------------- pad replies */
static void send_who(const struct job *j, const char *line)
{
	for (int i = 0; i < j->nwho; i++) {
		struct conn *c = conn_by_id(j->who[i]);
		if (c)
			queue_line(c, line);
	}
}

static const char UNITS[5][5] = { "kWh", "m3", "m3", "m3", "m3?" };
static const char ITEMS[] = "EGWHT";

static void energy_reply(const struct job *j, int ym, const struct energy *e, const char *fail)
{
	char l[96];
	if (fail || !e) {
		snprintf(l, sizeof l, "ENERGY|%06d|FAIL|%s", ym, fail ? fail : "busy");
		send_who(j, l);
		return;
	}
	int n = 0;
	for (int k = 0; k < 5; k++) {
		if (!e->use[k][0] && !e->meter[k][0])
			continue;
		snprintf(l, sizeof l, "ENERGY|%06d|%c|%s|%s|%s", ym, ITEMS[k], e->use[k][0] ? e->use[k] : "-",
			 e->meter[k][0] ? e->meter[k] : "-", UNITS[k]);
		send_who(j, l);
		n++;
	}
	snprintf(l, sizeof l, "ENERGY|%06d|END|%d", ym, n);
	send_who(j, l);
}

static struct ecache *ec_get(int ym)
{
	for (int i = 0; i < nec; i++)
		if (ec[i].ym == ym)
			return &ec[i];
	return NULL;
}

static void ec_put(int ym, const struct energy *e)
{
	struct ecache *c = ec_get(ym);
	if (!c) {
		if (nec == 24) {
			int o = 0;
			for (int i = 1; i < nec; i++)
				if (ec[i].at < ec[o].at)
					o = i;
			c = &ec[o];
		} else {
			c = &ec[nec++];
		}
	}
	c->ym = ym;
	c->at = mono_f();
	c->e = *e;
}

static void local_day(long long ep, int *ym, int *day, int *hour)
{
	time_t t = (time_t)ep;
	struct tm tm;
	localtime_r(&t, &tm);
	if (ym)
		*ym = (tm.tm_year + 1900) * 100 + tm.tm_mon + 1;
	if (day)
		*day = (tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday;
	if (hour)
		*hour = tm.tm_hour;
}

static void sample_line(char *l, size_t n, const char *kind, long long key, char v[5][16])
{
	snprintf(l, n, "%s|S|%lld|%s|%s|%s|%s|%s", kind, key, v[0][0] ? v[0] : "-", v[1][0] ? v[1] : "-", v[2][0] ? v[2] : "-",
		 v[3][0] ? v[3] : "-", v[4][0] ? v[4] : "-");
}

static void sample_add(const struct energy *e)
{
	long long ep = wall_epoch();
	if (!ep)
		return;
	if (ns == NSAMPLES) {
		memmove(S, S + 1, sizeof *S * (NSAMPLES - 1));
		ns--;
	}
	struct sample *s = &S[ns++];
	s->at = ep;
	for (int k = 0; k < 5; k++)
		snprintf(s->v[k], sizeof s->v[k], "%s", e->meter[k]);
	char l[96];
	sample_line(l, sizeof l, "ELOG", ep, s->v);
	struct conn *list[CONN_SNAP];
	int n = conns_snapshot(list);
	for (int i = 0; i < n; i++)
		if (list[i]->elog_sub)
			queue_line(list[i], l);
	int day, hour;
	local_day(ep, NULL, &day, &hour);
	while (nd && D[nd - 1].day > day) {   /* kept under a wrong clock: later than today */
		nd--;
		dirty = 1;
	}
	if (hour == 0 && (!nd || D[nd - 1].day < day)) {   /* the first sample of the day's first hour */
		if (nd == NDAYS) {
			memmove(D, D + 1, sizeof *D * (NDAYS - 1));
			nd--;
		}
		D[nd].day = day;
		for (int k = 0; k < 5; k++)
			snprintf(D[nd].v[k], sizeof D[nd].v[k], "%s", e->meter[k][0] ? e->meter[k] : "-");
		estore_day_put(day, D[nd].v);
		nd++;
		dirty = 1;
		logmsg("pages: daily meter values for %d kept", day);
	}
}

/* NOTICE: one notice's L + T lines as one record (sent back to back) */
static void notice_record(struct buf *acc, const struct notice_row *r, int own)
{
	struct buf u = { 0 };
	euckr_to_utf8(BUF_D(&r->title), r->title.len, &u);
	char *s = buf_cstr(&u);
	size_t len = text_clean(s), pos = 0, pl;
	char pre[40], l[96], lines[16][96];
	snprintf(pre, sizeof pre, "NOTICE|T|%s|", r->seq);
	int np = 0;
	while (np < 16 && (pl = utf8_piece(s, len, &pos, 63 - strlen(pre) - 3))) {
		snprintf(lines[np], sizeof lines[np], "%s%d|%.*s", pre, np, (int)pl, s + pos - pl);   /* pieces count from 0 */
		np++;
	}
	snprintf(l, sizeof l, "NOTICE|L|%s|%s|%s|%d", r->seq, r->date[0] ? r->date : "-", own ? "own" : "all", np);
	if (acc->len)
		buf_addc(acc, 0x1e);
	buf_adds(acc, l);
	for (int i = 0; i < np; i++) {
		buf_addc(acc, '\n');
		buf_adds(acc, lines[i]);
	}
	buf_free(&u);
}

static void list_reply(const struct job *j)
{
	char *s = buf_cstr(&list_lines), l[48];
	size_t n = list_lines.len, a = 0;
	while (n && a < n) {
		char *e = memchr(s + a, 0x1e, n - a);
		size_t b = e ? (size_t)(e - s) : n;
		const char *ls[17];
		int k = 0;
		char *rec = strndup(s + a, b - a), *save = NULL;
		if (!rec)
			abort();
		for (char *x = strtok_r(rec, "\n", &save); x && k < 17; x = strtok_r(NULL, "\n", &save))
			ls[k++] = x;
		for (int i = 0; i < j->nwho; i++) {
			struct conn *c = conn_by_id(j->who[i]);
			if (c)
				queue_lines(c, ls, k);
		}
		free(rec);
		a = b + 1;
	}
	snprintf(l, sizeof l, "NOTICE|END|%d", list_count);
	send_who(j, l);
}

static void seen_check(int own, const struct notice_row *r, int quiet)
{
	char k[32], l[64];
	snprintf(k, sizeof k, "%s:%s:%s", own ? "own" : "all", r->seq, r->date[0] ? r->date : "-");
	for (int i = 0; i < nseen; i++)
		if (!strcmp(seen[i], k))
			return;
	if (nseen == NSEEN) {
		memmove(seen, seen + 1, sizeof seen[0] * (NSEEN - 1));
		nseen--;
	}
	snprintf(seen[nseen++], sizeof seen[0], "%s", k);
	dirty = 1;
	if (quiet)   /* the first list ever: what is already there is not news */
		return;
	snprintf(l, sizeof l, "NOTICE|NEW|%s|%s", r->seq, r->date[0] ? r->date : "-");
	logmsg("pages: new notice %s (%s, %s)", r->seq, own ? "own" : "all", r->date[0] ? r->date : "no date");
	struct conn *list[CONN_SNAP];
	int n = conns_snapshot(list);
	for (int i = 0; i < n; i++)
		send_to(list[i], l);
}

/* ---------------------------------------------------------------- running the jobs */
static void job_free(struct job *j)
{
	notice_list_free(&j->nl[0]);
	notice_list_free(&j->nl[1]);
	buf_free(&j->acc);
	free(j->raw_req);
	free(j);
}

static void job_fail(struct job *j, const char *why)
{
	char l[64];
	if (j->kind == J_RAW) {
		if (j->cb)
			j->cb(0, why, 0, NULL, 0, NULL, 0, j->tag);
		return;
	}
	if (j->kind == J_ENERGY) {
		int ym = j->y * 100 + j->m;
		struct ecache *c = j->m ? ec_get(ym) : NULL;
		struct energy se;
		if (!j->m && !j->nwho)
			;
		else if (!j->nwho)
			bf_fails++;   /* a month of the history: tried again later, a few times */
		else if (!c && j->m && estore_month_get(ym, &se, NULL))
			energy_reply(j, ym, &se, NULL);   /* the server does not answer: what was kept */
		else
			energy_reply(j, ym, c ? &c->e : NULL, c ? NULL : why);
	} else {
		snprintf(l, sizeof l, "NOTICE|FAIL|%s", why);
		send_who(j, l);
	}
}

static void job_done(void)
{
	job_free(jobs[0]);
	memmove(jobs, jobs + 1, sizeof *jobs * (size_t)(njobs - 1));
	njobs--;
}

static void detail_path(const struct job *j, char *p, size_t n)
{
	if (!strcmp(j->id, "0"))
		snprintf(p, n, BASE "notice.do?method=ezon_v2.w_8070.notice.UserDetail");
	else
		snprintf(p, n, BASE "notice.do?method=ezon_v2.w_8070.notice.Detail&flag=%d&noticeSeq=%s", j->own ? 2 : 1, j->id);
}

static void step(void)   /* the next request of jobs[0] */
{
	struct job *j = jobs[0];
	char p[200];
	if (j->kind == J_RAW) {
		req_send_raw(j);
		return;
	}
	if (j->kind == J_ENERGY) {
		if (j->m)
			snprintf(p, sizeof p, BASE "energy.do?energyYear=%04d&energyMonth=%02d", j->y, j->m);
		else
			snprintf(p, sizeof p, BASE "energy.do");
		if (j->nwho || !j->m)   /* a month of the history (once a minute) does not make a pad wait its 10 s */
			last_energy_req = mono_f();
		req_send(p, j->m ? BASE "energy.do" : BASE);
	} else if (j->kind == J_NLIST) {
		if (j->step == 1)
			snprintf(p, sizeof p, BASE "notice/ones.do");
		else if (j->page <= 1)
			snprintf(p, sizeof p, BASE "notice/all.do");
		else
			snprintf(p, sizeof p, BASE "notice/all.do?pageNum=%d", j->page);
		req_send(p, BASE "notice/all.do");
	} else if (j->step == 0) {
		detail_path(j, p, sizeof p);
		req_send(p, j->own ? BASE "notice/ones.do" : BASE "notice/all.do");
	} else {
		char ref[200];
		detail_path(j, ref, sizeof ref);
		req_send(buf_cstr(&j->acc), ref);
	}
}

static void result_energy(struct job *j, const unsigned char *b, size_t bn)
{
	struct energy e;
	int bad = energy_parse(b, bn, &e) < 0 || (j->m && (e.year != j->y || e.month != j->m));
	for (int k = 0; !bad && k < 5; k++)
		bad = strlen(e.use[k]) > 12 || strlen(e.meter[k]) > 8;   /* 5 meter values of 8 fit an ELOG|S line of 63 */
	if (bad && j->m && !j->nwho) {   /* a month of the history the server has no page for: after three tries it is kept
					  * as a month without values, so the walk back can end */
		static int bad_ym, bad_n;
		int ym = j->y * 100 + j->m, today;
		bad_n = bad_ym == ym ? bad_n + 1 : 1;
		bad_ym = ym;
		if (bad_n >= 3 && wall_synced()) {
			struct energy none;
			memset(&none, 0, sizeof none);
			local_day(wall_epoch(), NULL, &today, NULL);
			estore_month_put(ym, &none, today);
			logmsg("pages: no energy page for %06d: kept as a month without values", ym);
			job_done();
			return;
		}
	}
	if (bad) {
		logmsg("pages: %s: not the energy page expected", h_path);
		job_fail(j, "parse");
		job_done();
		return;
	}
	int ym = e.year * 100 + e.month;
	ec_put(ym, &e);
	if (wall_synced()) {
		int today;
		local_day(wall_epoch(), NULL, &today, NULL);
		estore_month_put(ym, &e, today);
	}
	if (j->m && !j->nwho)
		bf_fails = 0;
	if (!j->m)
		sample_add(&e);
	if (j->nwho)
		energy_reply(j, ym, &e, NULL);
	job_done();
}

static void result_list(struct job *j, const unsigned char *b, size_t bn)
{
	struct notice_list *l = &j->nl[j->step], tmp;
	memset(&tmp, 0, sizeof tmp);
	if (notice_list_parse(b, bn, &tmp) < 0) {
		notice_list_free(&tmp);
		logmsg("pages: %s: not a notice list", h_path);
		job_fail(j, "parse");
		job_done();
		return;
	}
	for (int i = 0; i < tmp.n && l->n < 32; i++) {   /* the rows add up over the pages */
		struct notice_row *d = &l->row[l->n++];
		snprintf(d->seq, sizeof d->seq, "%s", tmp.row[i].seq);
		snprintf(d->date, sizeof d->date, "%s", tmp.row[i].date);
		buf_clear(&d->title);
		buf_add(&d->title, BUF_D(&tmp.row[i].title), tmp.row[i].title.len);
	}
	int pages = tmp.pages;
	notice_list_free(&tmp);
	if (j->step == 0 && j->page < pages && j->page < 5) {   /* the next page of all.do (5 at most) */
		j->page++;
		return;
	}
	if (j->step == 0) {
		j->step = 1;
		return;
	}
	buf_clear(&list_lines);
	list_count = 0;
	for (int o = 0; o < 2; o++)
		for (int i = 0; i < j->nl[o].n; i++) {
			notice_record(&list_lines, &j->nl[o].row[i], o);
			list_count++;
		}
	list_at = mono_f();
	list_reply(j);
	int first = !listed;   /* the first list ever: what is already there is not news */
	for (int o = 0; o < 2; o++)
		for (int i = 0; i < j->nl[o].n; i++)
			seen_check(o, &j->nl[o].row[i], first);
	if (first) {
		listed = 1;
		dirty = 1;
	}
	job_done();
}

static void result_get(struct job *j, const unsigned char *b, size_t bn)
{
	if (j->step == 0) {
		struct buf t = { 0 };
		char src[200];
		if (notice_detail_parse(b, bn, &t, j->date, src, sizeof src) < 0 || !src[0]) {
			buf_free(&t);
			logmsg("pages: %s: no content address under " BASE "notice", h_path);
			job_fail(j, "parse");
			job_done();
			return;
		}
		buf_free(&t);
		buf_clear(&j->acc);
		buf_adds(&j->acc, src);
		j->step = 1;
		return;
	}
	struct buf t = { 0 }, u = { 0 };
	if (notice_content_parse(b, bn, &t) < 0) {
		buf_free(&t);
		job_fail(j, "parse");
		job_done();
		return;
	}
	euckr_to_utf8(BUF_D(&t), t.len, &u);
	char *s = buf_cstr(&u), pre[40], l[96];
	size_t len = text_clean(s), pos = 0, pl;
	snprintf(pre, sizeof pre, "NOTICE|B|%s|", j->id);
	int np = 0;
	while (np < 2000 && (pl = utf8_piece(s, len, &pos, 63 - strlen(pre) - 5))) {
		snprintf(l, sizeof l, "%s%d|%.*s", pre, np++, (int)pl, s + pos - pl);   /* pieces count from 0 */
		send_who(j, l);
	}
	snprintf(l, sizeof l, "NOTICE|BEND|%s|%d", j->id, np);
	send_who(j, l);
	buf_free(&t);
	buf_free(&u);
	job_done();
}

static void result(int ok, const char *why, struct http_resp *r)
{
	if (!njobs)
		return;
	struct job *j = jobs[0];
	if (j->kind == J_RAW) {   /* the caller judges the answer; nothing of the page session changes */
		if (ok && j->cb)
			j->cb(1, "", r->status, BUF_D(&h_raw), h_raw.len, BUF_D(&r->body), r->body.len, j->tag);
		else
			job_fail(j, why);
		job_done();
		return;
	}
	if (ok && r->status == 500 && j->tries < 1) {   /* a new session's first answer: ask again (as the wallpad did) */
		logmsg("pages: %s: answer 500 (a new session), asking again", h_path);
		j->tries++;
		next_req_at = mono_f() + 0.3;
		return;   /* the tick sends it again */
	}
	if (ok && r->status != 200) {
		logmsg("pages: %s: answer %d", h_path, r->status);
		ok = 0;
		why = "server";
		cookie[0] = 0;   /* the next request starts a new session */
	}
	if (!ok) {
		if (strcmp(why, "busy"))
			logmsg("pages: %s failed (%s)", h_path, why);
		job_fail(j, why);
		job_done();
		return;
	}
	j->tries = 0;
	if (j->kind == J_ENERGY)
		result_energy(j, BUF_D(&r->body), r->body.len);
	else if (j->kind == J_NLIST)
		result_list(j, BUF_D(&r->body), r->body.len);
	else
		result_get(j, BUF_D(&r->body), r->body.len);
}

static int job_add(struct job *j)
{
	if (njobs == QMAXJOBS) {
		job_fail(j, "busy");
		job_free(j);
		return 0;
	}
	jobs[njobs++] = j;
	return 1;
}

static int month_empty(const struct energy *e)
{
	for (int k = 0; k < 5; k++)
		if (estore_enc(e->use[k]) / 16 || estore_enc(e->meter[k]) / 16)
			return 0;
	return 1;
}

static void backfill(void)
{
	int ym, empties = 0;
	local_day(wall_epoch(), &ym, NULL, NULL);
	bf_at = mono_s() + bf_every();
	if (bf_fails >= 5) {   /* the server does not give them now: again in six hours */
		bf_fails = 0;
		bf_at = mono_s() + 6 * 3600;
		return;
	}
	const char *code;
	if (*blocked(&code, 1))
		return;
	for (int i = 0; i < bf_months; i++) {
		struct energy e;
		int fin = 0;
		ym = ym % 100 == 1 ? (ym / 100 - 1) * 100 + 12 : ym - 1;
		if (estore_month_get(ym, &e, &fin) && fin) {
			empties = month_empty(&e) ? empties + 1 : 0;
			if (empties == 3)
				break;   /* before the records begin */
			continue;
		}
		struct job *j = calloc(1, sizeof *j);
		if (!j)
			abort();
		j->kind = J_ENERGY;
		j->y = ym / 100;
		j->m = ym % 100;
		job_add(j);
		return;
	}
	bf_done = 1;
	logmsg("pages: the months before this one are all kept (%d months in the store)", estore_months());
}

void pages_tick(void)
{
	if (!on)
		return;
	if (h_state != H_IDLE && mono_f() > h_deadline) {
		int was = h_state;
		conn_end(1);
		if (was != H_CLOSING) {
			logmsg("pages: %s: no whole answer in time", h_path);
			result(0, "timeout", NULL);
		}
	}
	if (pages_busy() && relay_busy())
		pages_abort("a lobby call is being answered");
	if (h_state == H_CLOSING && relay_busy())
		conn_end(1);
	if (emin && mono_s() >= next_sample) {   /* the energy sample */
		const char *code;
		if (wall_synced() && !*blocked(&code, 1)) {
			next_sample = mono_s() + sample_every();
			int have = 0;
			for (int i = 0; i < njobs; i++)
				have |= jobs[i]->kind == J_ENERGY && !jobs[i]->m;
			if (!have) {
				struct job *j = calloc(1, sizeof *j);
				if (!j)
					abort();
				j->kind = J_ENERGY;
				job_add(j);
			}
		} else {
			next_sample = mono_s() + (sample_every() < 60 ? sample_every() : 60);   /* again in a minute */
		}
	}
	if (njobs && h_state == H_IDLE && mono_f() >= next_req_at) {
		const char *code, *why = blocked(&code, jobs[0]->kind != J_RAW);
		static double held;   /* the elevator poll has the connection for a moment: wait up to 8 s, not FAIL|busy */
		if (*why && !strcmp(code, "busy") && !relay_busy()) {
			if (!held)
				held = mono_f();
			if (mono_f() - held < 8)
				return;
		}
		held = 0;
		if (*why) {
			logmsg("pages: not requested: %s", why);
			job_fail(jobs[0], code);
			job_done();
		} else {
			step();
		}
	}
	if (dirty && !DOOR.on && !relay_busy() && mono_s() - saved_at >= 10)
		save_now();
	if (bf_months && !bf_done && !njobs && h_state == H_IDLE && mono_s() >= bf_at && wall_synced())
		backfill();
	estore_tick();   /* the file against its copy, once a day */
	/* the store is a whole-file write: not for every month of the history, but soon after a day's values */
	if (estore_dirty() && !DOOR.on && !relay_busy() && !njobs && mono_s() - store_at >= (bf_done || !bf_months ? 10 : 10 * bf_every())) {
		store_at = mono_s();
		estore_flush();
	}
}

/* ---------------------------------------------------------------- requests of other modules (CCTV) */
void pages_kick(void)   /* a raw request queued: started now when the connection is free (not only in pages_tick) */
{
	if (on && njobs && jobs[0]->kind == J_RAW && h_state == H_IDLE && mono_f() >= next_req_at && !*pages_raw_blocked(NULL))
		step();
}

const char *pages_raw_blocked(const char **code)
{
	const char *c;
	return blocked(code ? code : &c, 0);
}

int pages_raw_wait_ms(void)   /* a raw request queued and waiting for its moment: how long (-1 = none) */
{
	if (!on || !njobs || jobs[0]->kind != J_RAW || h_state != H_IDLE)
		return -1;
	double d = next_req_at - mono_f();
	return d <= 0 ? 0 : (int)(d * 1000) + 1;
}

int pages_raw(const char *host, const char *req, double tmo, pages_raw_cb cb, int tag)
{
	unsigned char b[4];
	if (!on || !ip_parse(host, b) || strlen(req) > 1000 || njobs >= QMAXJOBS - 2)   /* room for a pad's and the sample's */
		return 0;
	struct job *j = calloc(1, sizeof *j);
	if (!j)
		abort();
	j->kind = J_RAW;
	snprintf(j->host, sizeof j->host, "%s", host);
	j->raw_req = strdup(req);
	if (!j->raw_req)
		abort();
	j->tmo = tmo;
	j->cb = cb;
	j->tag = tag;
	jobs[njobs++] = j;
	return 1;
}

/* ---------------------------------------------------------------- pad commands */
static int digits(const char *s, int min, int max)
{
	int n = (int)strlen(s);
	if (n < min || n > max)
		return 0;
	for (int i = 0; i < n; i++)
		if (!isdigit((unsigned char)s[i]))
			return 0;
	return 1;
}

static struct job *find_job(int kind, int y, int m, int own, const char *id)
{
	for (int i = 0; i < njobs; i++) {
		struct job *j = jobs[i];
		if (j->kind == kind && j->y == y && j->m == m && j->own == own && !strcmp(j->id, id ? id : ""))
			return j;
	}
	return NULL;
}

static void add_who(struct job *j, struct conn *c)
{
	for (int i = 0; i < j->nwho; i++)
		if (j->who[i] == c->id)
			return;
	if (j->nwho < 8)
		j->who[j->nwho++] = c->id;
}

static struct job *new_job(int kind, struct conn *c)
{
	struct job *j = calloc(1, sizeof *j);
	if (!j)
		abort();
	j->kind = kind;
	j->who[0] = c->id;
	j->nwho = 1;
	return j;
}

static void cmd_energy(struct conn *c, int y, int m)
{
	int ym = y * 100 + m;
	char l[48];
	if (!on) {
		snprintf(l, sizeof l, "ENERGY|%06d|FAIL|off", ym);
		queue_line(c, l);
		return;
	}
	struct ecache *ce = ec_get(ym);
	struct job tmp;
	memset(&tmp, 0, sizeof tmp);
	tmp.who[0] = c->id;
	tmp.nwho = 1;
	if (ce && mono_f() - ce->at < 600) {   /* 10 min cache */
		energy_reply(&tmp, ym, &ce->e, NULL);
		return;
	}
	struct energy se;
	int fin = 0;
	if (estore_month_get(ym, &se, &fin) && fin) {   /* a month that has ended, read after its end: it does not change */
		energy_reply(&tmp, ym, &se, NULL);
		return;
	}
	struct job *j = find_job(J_ENERGY, y, m, 0, NULL);
	if (j) {
		add_who(j, c);
		return;
	}
	if (mono_f() - last_energy_req < 10) {   /* at most one energy request per 10 s */
		energy_reply(&tmp, ym, ce ? &ce->e : NULL, ce ? NULL : "busy");
		return;
	}
	j = new_job(J_ENERGY, c);
	j->y = y;
	j->m = m;
	last_energy_req = mono_f();
	job_add(j);
}

static void cmd_list(struct conn *c)
{
	if (!on) {
		queue_line(c, "NOTICE|FAIL|off");
		return;
	}
	if (mono_f() - list_at < 60) {   /* asked within a minute: the same answer */
		struct job tmp;
		memset(&tmp, 0, sizeof tmp);
		tmp.who[0] = c->id;
		tmp.nwho = 1;
		list_reply(&tmp);
		return;
	}
	struct job *j = find_job(J_NLIST, 0, 0, 0, NULL);
	if (j) {
		add_who(j, c);
		return;
	}
	j = new_job(J_NLIST, c);
	j->page = 1;
	job_add(j);
}

static void cmd_get(struct conn *c, int own, const char *id)
{
	if (!on) {
		queue_line(c, "NOTICE|FAIL|off");
		return;
	}
	struct job *j = find_job(J_NGET, 0, 0, own, id);
	if (j) {
		add_who(j, c);
		return;
	}
	j = new_job(J_NGET, c);
	j->own = own;
	snprintf(j->id, sizeof j->id, "%s", id);
	job_add(j);
}

static void cmd_elog(struct conn *c, long long since)
{
	char l[96];
	if (!on || !emin) {
		queue_line(c, "ELOG|FAIL|off");
		return;
	}
	c->elog_sub = 1;
	int n = 0;
	for (int i = 0; i < ns; i++) {
		if (S[i].at < since)
			continue;
		sample_line(l, sizeof l, "ELOG", S[i].at, S[i].v);
		if (!queue_line(c, l))
			break;
		n++;
	}
	snprintf(l, sizeof l, "ELOG|END|%d", n);
	queue_line(c, l);
}

static void cmd_eday(struct conn *c, int since)
{
	char l[96];
	if (!on || !emin) {
		queue_line(c, "EDAY|FAIL|off");
		return;
	}
	int n = 0;
	for (int i = 0; i < nd; i++) {
		if (D[i].day < since)
			continue;
		sample_line(l, sizeof l, "EDAY", D[i].day, D[i].v);
		if (!queue_line(c, l))
			break;
		n++;
	}
	snprintf(l, sizeof l, "EDAY|END|%d", n);
	queue_line(c, l);
}

int pages_cmd(struct conn *c, const char *s0, size_t n)
{
	char s[72], *w[6], *save = NULL;
	int nw = 0;
	if (n < 5 || n > 64)
		return 0;
	if (memcmp(s0, "ENERGY|", n < 7 ? n : 7) && memcmp(s0, "NOTICE|", n < 7 ? n : 7) && memcmp(s0, "ELOG|", 5) &&
	    memcmp(s0, "EDAY|", 5))
		return 0;
	memcpy(s, s0, n);
	s[n] = 0;
	if (strstr(s, "||") || s[n - 1] == '|')
		return 0;
	for (char *p = strtok_r(s, "|", &save); p && nw < 6; p = strtok_r(NULL, "|", &save))
		w[nw++] = p;
	if (nw < 2)
		return 0;
	if (!strcmp(w[0], "ENERGY") && nw == 3 && digits(w[1], 4, 4) && digits(w[2], 1, 2)) {
		int y = atoi(w[1]), m = atoi(w[2]);
		if (y < 2000 || y > 2099 || m < 1 || m > 12)
			return 0;
		cmd_energy(c, y, m);
	} else if (!strcmp(w[0], "NOTICE") && nw == 2 && !strcmp(w[1], "LIST")) {
		cmd_list(c);
	} else if (!strcmp(w[0], "NOTICE") && nw == 4 && !strcmp(w[1], "GET") && (!strcmp(w[2], "all") || !strcmp(w[2], "own")) &&
		   digits(w[3], 1, 12)) {
		cmd_get(c, !strcmp(w[2], "own"), w[3]);
	} else if (!strcmp(w[0], "ELOG") && nw == 2 && digits(w[1], 1, 12)) {
		cmd_elog(c, atoll(w[1]));
	} else if (!strcmp(w[0], "EDAY") && nw == 2 && digits(w[1], 1, 8)) {
		cmd_eday(c, atoi(w[1]));
	} else {
		return 0;
	}
	return 1;
}

void pages_status(char *o, size_t n)
{
	if (!on) {
		snprintf(o, n, "off (SERVER_PAGES=0)");
		return;
	}
	const char *code, *why = blocked(&code, 1);
	char es[320];
	estore_status(es, sizeof es);
	snprintf(o, n, "on, server %s; %d queued%s%s; %d energy samples, %d days kept; store: %s", server()[0] ? server() : "unknown", njobs,
		 *why ? "; held: " : "", why, ns, nd, es);
}
