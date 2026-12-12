/* lancap-events (C): startup, the captures and the main loop. See the Perl program's header for the protocols. */
#include "ev.h"
#include "capture.h"
#include "crypto.h"
#include "ctl.h"
#include "door.h"
#include "elev.h"
#include "irelay.h"
#include "itpl.h"
#include "padlink.h"
#include "hist.h"
#include "padx.h"
#include "pages.h"
#include "cctv.h"
#include "padota.h"
#include "rec.h"
#include "rs485.h"
#include "persist.h"
#include "pkt.h"
#include "poll.h"
#include "rlink.h"
#include "settings.h"
#include "sides.h"
#include "video.h"
#include "wallpad.h"
#include "wifi.h"
#include "../common/proc.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

long STARTED;
char **MAIN_ARGV;
static int quitting;
static volatile sig_atomic_t dump_flag, stop_flag;
static int wake_r = -1, wake_w = -1;

#define SNAPLEN 262144   /* tcpdump's default: whole frames */

int kill_switch(void)
{
	struct stat st;
	return stat("/run/lancap-poll-off", &st) == 0;
}

void rnd_bytes(void *p, size_t n)
{
	unsigned char *b = p;
	while (n) {
		ssize_t k = getrandom(b, n, 0);
		if (k < 0) {
			if (errno == EINTR)
				continue;
			die("lancap-events: /dev/urandom: %s\n", strerror(errno));
		}
		b += k;
		n -= (size_t)k;
	}
}

uint32_t rnd32(void)
{
	unsigned char b[4];
	rnd_bytes(b, 4);
	return get32(b);
}

/* Leaving: the relay's filters are removed, then _exit (never by unwinding). */
void quit(int rc)
{
	if (quitting++)
		_exit(rc);
	const char *ifs[2] = { WAN_IF, LAN_IF };
	char cmd[200];
	for (int i = 0; i < 2; i++) {
		if (!ifs[i][0])
			continue;
		snprintf(cmd, sizeof cmd, "tc filter del dev %s ingress prio 10 2>/dev/null", ifs[i]);
		run_sh(cmd);
		snprintf(cmd, sizeof cmd, "tc filter del dev %s egress prio 10 2>/dev/null", ifs[i]);
		run_sh(cmd);
	}
	_exit(rc);
}

void die(const char *fmt, ...)
{
	char m[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(m, sizeof m, fmt, ap);
	va_end(ap);
	log_raw(m);
	quit(1);
}

static void on_signal(int s)
{
	int e = errno;
	if (s == SIGUSR1)
		dump_flag = 1;
	else
		stop_flag = 1;
	if (write(wake_w, "x", 1) < 0) {
		/* the pipe is full: the loop wakes anyway */
	}
	errno = e;
}

/* ---- captures ---- */
static struct cap lan_cap = { .fd = -1 }, wan_cap = { .fd = -1 };
static struct bpf_prog lan_main, lan_side;
static int poll_capture;   /* the poll filter is part of the apartment capture */

struct held {
	int on;
	unsigned char *d;
	unsigned len, cap;
	int outgoing;
	double ts;
};
static struct held hold[2];

static void on_wallpad_pkt(const unsigned char *pk, unsigned len)   /* wallpad port capture: frames with an Ethernet header */
{
	struct seg t;
	if (!parse_eth_tcp(pk, (int)len, &t))
		return;
	snprintf(CUR_DMAC, sizeof CUR_DMAC, "%s", t.dmac);
	snprintf(CUR_SMAC, sizeof CUR_SMAC, "%s", t.smac);
	if (t.sp == H323_PORT || t.dp == H323_PORT) {
		h323_seg(&t, 0);
		return;
	}
	if (t.dp == 80) {
		pages_wallpad_syn(&t);
		return;
	}
	if (t.plen) {
		LAN_REPLY = 1;
		payload(t.sa, t.sp, t.da, t.dp, t.p, t.plen);
		LAN_REPLY = 0;
	}
}

static void on_apt_pkt(const unsigned char *pk, unsigned len)   /* a frame that ARRIVED on the apartment port */
{
	struct seg t;
	side_frame(WAN_IF, pk, len);
	if (!parse_eth_tcp(pk, (int)len, &t))
		return;
	if (poll_capture)
		on_poll_pkt(&t);
	if (t.sp == 80) {
		pages_pkt(&t);
		return;
	}
	if (t.dp == CAR_PORT) {
		car_seg(&t);
		return;
	}
	if (RELAY_ON && t.dp == H323_PORT)
		h323_seg(&t, 1);
}

static void lan_frame(const struct held *h)
{
	/* the merged socket: the side filter's part counts only for frames that ARRIVED ("-Q in") */
	if (!h->outgoing && bpf_run(lan_side.ins, lan_side.n, h->d, h->len))
		side_frame(LAN_IF, h->d, h->len);
	if (bpf_run(lan_main.ins, lan_main.n, h->d, h->len))
		on_wallpad_pkt(h->d, h->len);
}

static int fill(int i)   /* 1 = a frame held for capture i */
{
	struct cap *c = i ? &wan_cap : &lan_cap;
	struct frame f;
	if (hold[i].on)
		return 1;
	if (c->fd < 0)
		return 0;
	int r = cap_recv(c, &f);
	if (r < 0)
		die("lancap-events: capture on %s failed: %s\n", c->ifname, strerror(errno));
	if (!r)
		return 0;
	if (f.len > hold[i].cap) {
		free(hold[i].d);
		hold[i].cap = f.len;
		hold[i].d = malloc(f.len);
		if (!hold[i].d)
			abort();
	}
	memcpy(hold[i].d, f.d, f.len);
	hold[i].len = f.len;
	hold[i].outgoing = f.outgoing;
	hold[i].ts = f.ts;
	hold[i].on = 1;
	return 1;
}

/* What both captures hold now, in the order the kernel received it (the wallpad port's and the apartment port's
 * frames of one call interleave: the earlier one first, whichever socket it came from). */
static void captures_read(int max)
{
	static int busy;
	if (busy)
		return;
	busy = 1;
	for (int k = 0; k < max; k++) {
		int a = fill(0), b = fill(1);
		if (!a && !b)
			break;
		int i = a && b ? (hold[1].ts < hold[0].ts) : b;
		hold[i].on = 0;
		if (i)
			on_apt_pkt(hold[1].d, hold[1].len);
		else
			lan_frame(&hold[0]);
	}
	busy = 0;
}

void capture_drain(void)   /* the takeover decides on the latest bytes */
{
	captures_read(4096);
}


static struct bx *side_expr(void)
{
	const char *rp = cfg("RAS_PORT");
	int ras = rp && *rp && strcmp(rp, "0") ? (int)perl_num(rp) : 1719;
	return bx_or(bx_or(bx_or(bx_arp(), bx_icmp()), bx_and(bx_tcp(), bx_tcpflags(TCPF_SYN | TCPF_FIN | TCPF_RST))),
		     bx_and(bx_udp(), bx_port(ras)));
}

static void compile_or_die(struct bx *e, struct bpf_prog *p, const char *what)
{
	if (bpf_compile(e, SNAPLEN, p))
		die("lancap-events: filter (%s) could not be built\n", what);
}

static void open_lan_capture(char *filter_text, size_t ft)
{
	/* Every segment of the call signalling, with or without PSH: a sender may set PSH only on the last piece of a
	 * message (the Perl daemon took only PSH/FIN/RST segments without the relay and missed such a SETUP). */
	struct bx *m = bx_or(bx_tcp_port_flags(0, ELEV_PORT, TCPF_PUSH), bx_tcp_port(0, H323_PORT));
	if (pages_on())   /* the wallpad opening its page server (SERVER_PAGES) */
		m = bx_or(m, bx_tcp_port_flags(2, 80, TCPF_SYN));
	snprintf(filter_text, ft, "(tcp port %d and (tcp[tcpflags] & tcp-push != 0)) or (tcp port %d)", ELEV_PORT, H323_PORT);
	struct bx *s = side_expr();
	compile_or_die(m, &lan_main, "wallpad port");
	compile_or_die(s, &lan_side, "arrivals");
	struct bx *both = bx_or(m, s);
	struct bpf_prog p = { 0 };
	compile_or_die(both, &p, "wallpad port");
	if (cap_open(&lan_cap, LAN_IF, &p, 0, 1024, SNAPLEN))
		die("lancap-events: capture on %s: %s\n", LAN_IF, strerror(errno));
	bpf_prog_free(&p);
	bx_free(both);
}

static void open_wan_capture(void)
{
	struct bx *e = side_expr();
	if (poll_capture) {
		struct bx *dr = bx_tcp_portrange(2, PBASE, PBASE + 63);
		if (LINKS_MAYBE)
			dr = bx_or(dr, bx_tcpflags(TCPF_PUSH));
		e = bx_or(e, bx_and(bx_tcp_port(1, ELEV_PORT), dr));
	}
	if (pages_on())   /* the page server's answers to the poll's source ports (SERVER_PAGES) */
		e = bx_or(e, bx_and(bx_tcp_port(1, 80), bx_tcp_portrange(2, PBASE, PBASE + 63)));
	e = bx_or(e, bx_tcp_port(2, CAR_PORT));   /* every segment: an alert may come in pieces, PSH only on the last */
	if (RELAY_ON)
		e = bx_or(e, bx_tcp_port(0, H323_PORT));
	struct bpf_prog p = { 0 };
	compile_or_die(e, &p, "apartment port");
	if (cap_open(&wan_cap, WAN_IF, &p, 1, 1024, SNAPLEN))
		die("lancap-events: capture on %s (apartment port): %s\n", WAN_IF, strerror(errno));
	bpf_prog_free(&p);
	bx_free(e);
}

static void key_init(void)
{
	const char *k = cfg("PANEL_KEY");
	if (!k || strlen(k) != 64 || hex_dec(k, 64, PANEL_KEY_BYTES) != 32)
		die("lancap-events: PANEL_KEY (64 hex chars) must be set in /etc/lancap/panel.conf\n");
	hmac_key_init(&PANEL_HK, PANEL_KEY_BYTES, 32);
}

/* ---- the loop ---- */
enum { K_RS = 100, K_WV = 101 };
enum { K_WAKE, K_LISTEN, K_VLISTEN, K_VCAP, K_WCAP, K_LK, K_LAN, K_WAN, K_VCONN, K_CTL, K_CTLC, K_PEND, K_CONN };
struct slot {
	int kind;
	void *p;
};

/* frames the kernel dropped on the two port captures (receive buffer full): logged when the count grows, shown in
 * the status when not 0 */
unsigned long capture_drops(char *detail, size_t n)
{
	unsigned long a = cap_drops(&lan_cap), b = cap_drops(&wan_cap);
	if (detail)
		snprintf(detail, n, "%s %lu, %s %lu", LAN_IF, a, WAN_IF, b);
	return a + b;
}

static void drops_tick(void)
{
	static unsigned long seen;
	static long next;
	long now = mono_s();
	if (now - next < 0)
		return;
	next = now + 10;
	char d[96];
	unsigned long n = capture_drops(d, sizeof d);
	if (n != seen)
		logmsg("capture: %lu frames dropped by the kernel since start (%s)", n, d);
	seen = n;
}

static void housekeeping(void)
{
	char l[48];
	beacon();
	carrier_tick();
	wifi_tick();
	wifi_mode_tick();
	ping_tick();
	pend_expire();
	if (ctl_count())
		ctl_expire();
	call_tick();
	poll_tick();
	v1_refresh();
	settings_tick();
	ras_tick();
	door_tick();
	video_tick();
	drops_tick();
	padx_tick();
	hist_tick();
	pages_tick();
	snprintf(l, sizeof l, "%d,%s", NCONNS, poll_mode());
	store_set(T_LINK, l, 0);
	fail_forget();
	save_due_flush();
}

int main(int argc, char **argv)
{
	(void)argc;
	MAIN_ARGV = argv;
	log_init("lancap-events");
	signal(SIGPIPE, SIG_IGN);
	cfg_load();
	sides_init_early();
	conf_set(&CF, "WAN_IF", WAN_IF);
	conf_set(&CF, "LAN_IF", LAN_IF);
	key_init();
	STARTED = mono_s();
	elev_init();
	poll_init();
	rlink_init();
	door_init();
	itpl_init();
	persist_init();
	hist_init();
	pages_init();
	cctv_init();
	rs485_init();
	settings_init();
	wifi_init();
	relay_init();
	if (cfg("SIDE_FILTER"))
		logmsg("SIDE_FILTER is not supported by this build (no libpcap): the built-in arrivals filter is used");
	char ft[256];
	open_lan_capture(ft, sizeof ft);
	logmsg("watching %s (%s); pad link: tcp %s, beacon udp %s on %s", LAN_IF, ft, cfg("PANEL_PORT"), cfg("BEACON_PORT"), WLAN_IF);
	padlink_init();
	video_init();
	rec_init();
	sides_init_late();
	ctl_init();
	int pp[2];
	if (pipe2(pp, O_CLOEXEC | O_NONBLOCK))
		die("lancap-events: pipe: %s\n", strerror(errno));
	wake_r = pp[0];
	wake_w = pp[1];
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_RESTART;
	sigaction(SIGUSR1, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);

	if (POLL_ON)
		load_learned();
	load_settings();
	if (POLL_ON || LINKS_MAYBE) {
		poll_capture = 1;
		char v[96] = "";
		if (LINKS_MAYBE)
			snprintf(v, sizeof v, ", %ds while the wallpad's elevator screen is open", POLL_VIEW);
		logmsg("elevator poll %s: every %ds (%ds for %ds after a change%s), source ports %d-%d, replies read on %s", POLL_ON ? "ON" : "off",
		       POLL_SEC, POLL_FAST, POLL_HOLD, v, PBASE, PBASE + 63, WAN_IF);
	}
	logmsg("up to %d panels; elevator calls %s", PANEL_MAX, CALL_ON ? "ON" : "off");
	store_set(T_CALL, "idle", 0);
	{
		const char *ifs[2] = { WAN_IF, LAN_IF };
		char cmd[200];
		for (int i = 0; i < 2; i++) {
			snprintf(cmd, sizeof cmd, "tc filter del dev %s ingress prio 10 2>/dev/null", ifs[i]);
			run_sh(cmd);
			snprintf(cmd, sizeof cmd, "tc filter del dev %s egress prio 10 2>/dev/null", ifs[i]);
			run_sh(cmd);
		}
	}
	tpl_load();
	open_wan_capture();
	if (RELAY_ON)
		logmsg("intercom relay ON: a panel may answer, open and talk (INTERCOM_RELAY=1)");
	{
		char sw[600] = "";
		if (strcmp(WAN_IF, CFG_WAN))
			snprintf(sw, sizeof sw, " (from %s: the cables are the other way round)", SIDES_FILE);
		logmsg("ports: apartment %s, wallpad %s%s; confirming from the frames that arrive%s", WAN_IF, LAN_IF, sw,
		       SIDES_AUTO ? "" : " (SIDES=fixed: never swapped)");
	}

	double hk_at = NEVER;
	struct pollfd *pf = NULL;
	struct slot *sl = NULL;
	int cap_n = 0;
	while (!stop_flag) {
		/* Housekeeping at most 5 times a second; the relay's timers run every time. */
		if (mono_f() - hk_at >= 0.2) {
			hk_at = mono_f();
			housekeeping();
		}
		relay_tick();
		rs485_tick();
		rec_tick();
		padota_tick();   /* looks at the update files every 5 s */
		cctv_tick();   /* every pass: a picture's request goes out on time (it starts it itself) */
		if (lk_fd() < 0 && RELAY_ON && *call_links())   /* the relay's events (EP) may come before any command */
			lk_open();
		if (dump_flag) {
			dump_flag = 0;
			struct buf o = { 0 };
			status_text(&o);
			char *s = (char *)buf_cstr(&o), *save = NULL;
			for (char *l = strtok_r(s, "\n", &save); l; l = strtok_r(NULL, "\n", &save))
				logmsg("%s", l);
			buf_free(&o);
		}
		int want = 13 + NCONNS + NPENDS + NVCONNS + 4;
		if (want > cap_n) {
			cap_n = want * 2;
			pf = realloc(pf, sizeof *pf * (size_t)cap_n);
			sl = realloc(sl, sizeof *sl * (size_t)cap_n);
			if (!pf || !sl)
				abort();
		}
		int n = 0;
#define ADD(fd_, ev_, k_, p_)                                                                                                          \
	do {                                                                                                                           \
		pf[n].fd = (fd_);                                                                                                      \
		pf[n].events = (short)(ev_);                                                                                           \
		pf[n].revents = 0;                                                                                                     \
		sl[n].kind = (k_);                                                                                                     \
		sl[n].p = (p_);                                                                                                        \
		n++;                                                                                                                   \
	} while (0)
		ADD(wake_r, POLLIN, K_WAKE, NULL);
		ADD(padlink_listen_fd(), POLLIN, K_LISTEN, NULL);
		if (video_listen_fd() >= 0)
			ADD(video_listen_fd(), POLLIN, K_VLISTEN, NULL);
		if (video_cap_fd() >= 0)
			ADD(video_cap_fd(), POLLIN, K_VCAP, NULL);
		if (wcap_fd() >= 0)
			ADD(wcap_fd(), POLLIN, K_WCAP, NULL);
		if (video_wv_fd() >= 0)
			ADD(video_wv_fd(), POLLIN, K_WV, NULL);
		if (lk_fd() >= 0)
			ADD(lk_fd(), POLLIN, K_LK, NULL);
		if (rs485_fd() >= 0)
			ADD(rs485_fd(), POLLIN, K_RS, NULL);
		ADD(lan_cap.fd, POLLIN, K_LAN, NULL);
		ADD(wan_cap.fd, POLLIN, K_WAN, NULL);
		for (int i = 0; i < NVCONNS; i++)
			ADD(VCONNS[i]->fd, POLLIN | (VCONNS[i]->out.len ? POLLOUT : 0), K_VCONN, VCONNS[i]);
		if (ctl_listen_fd() >= 0)
			ADD(ctl_listen_fd(), POLLIN, K_CTL, NULL);
		int cf[4], ncf = ctl_clients(cf, 4);
		for (int i = 0; i < ncf; i++)
			ADD(cf[i], POLLIN, K_CTLC, (void *)(intptr_t)cf[i]);
		for (int i = 0; i < NPENDS; i++)
			ADD(PENDS[i]->fd, POLLIN, K_PEND, PENDS[i]);
		for (int i = 0; i < NCONNS; i++)
			ADD(CONNS[i]->fd, POLLIN | (conn_wants_out(CONNS[i]) ? POLLOUT : 0), K_CONN, CONNS[i]);
#undef ADD
		/* Short waits while the relay holds a call (takeover, resending). */
		int wait = (hold[0].on || hold[1].on) ? 0 : relay_busy() ? 50 : 1000;
		int rw = rs485_wait_ms();   /* a packet half read or a command waiting for its moment on the bus */
		if (rw >= 0 && rw < wait)
			wait = rw;
		rw = rec_wait_ms();   /* a recording being played: its next record's moment */
		if (rw >= 0 && rw < wait)
			wait = rw;
		rw = cctv_wait_ms();   /* a pad watches a camera: the next picture's request */
		if (rw >= 0 && rw < wait)
			wait = rw;
		int r = poll(pf, (nfds_t)n, wait);
		if (r < 0) {
			if (errno != EINTR)
				die("lancap-events: poll: %s\n", strerror(errno));
			for (int i = 0; i < n; i++)
				pf[i].revents = 0;
		}
		for (int i = 0; i < n; i++)   /* writes first */
			if (pf[i].revents & (POLLOUT | POLLERR | POLLHUP)) {
				if (sl[i].kind == K_CONN && conn_live(sl[i].p) && conn_wants_out(sl[i].p)) {
					if (conn_flush(sl[i].p))
						conn_pump(sl[i].p);
				}
				else if (sl[i].kind == K_VCONN && !((struct vconn *)sl[i].p)->dead && ((struct vconn *)sl[i].p)->out.len)
					vflush(sl[i].p);
			}
		int caps = hold[0].on || hold[1].on;
		for (int pass = 0; pass < 4; pass++) {
			for (int i = 0; i < n; i++) {
				short ev = pf[i].revents;
				if (!(ev & (POLLIN | POLLERR | POLLHUP)))
					continue;
				int k = sl[i].kind;
				int stage = (k == K_WAKE || k == K_LISTEN || k == K_VLISTEN || k == K_VCAP || k == K_WCAP || k == K_WV || k == K_LK || k == K_RS) ? 0
					    : (k == K_LAN || k == K_WAN)                                                        ? 1
					    : (k == K_VCONN || k == K_CTL || k == K_CTLC)                                       ? 2
															       : 3;
				if (stage != pass)
					continue;
				switch (k) {
				case K_WAKE: {
					char b[64];
					while (read(wake_r, b, sizeof b) > 0)
						;
					break;
				}
				case K_LISTEN:
					panel_accept(padlink_listen_fd(), 0);
					break;
				case K_VLISTEN:
					panel_accept(video_listen_fd(), 1);
					break;
				case K_VCAP:
					video_read();
					break;
				case K_WCAP:
					wcap_read();
					break;
				case K_WV:
					video_wv_read();
					break;
				case K_LK:
					lk_read();
					break;
				case K_RS:
					rs485_readable();
					break;
				case K_LAN:
				case K_WAN:
					caps = 1;
					break;
				case K_VCONN:
					if (!((struct vconn *)sl[i].p)->dead)
						vconn_read(sl[i].p);
					break;
				case K_CTL:
					ctl_serve();
					break;
				case K_CTLC:
					ctl_read_fd((int)(intptr_t)sl[i].p);
					break;
				case K_PEND:
					if (!((struct pend *)sl[i].p)->dead)
						pend_read(sl[i].p);
					break;
				case K_CONN:
					if (conn_live(sl[i].p))
						conn_read(sl[i].p);
					break;
				}
			}
			if (pass == 1 && caps)   /* both sockets at once, in kernel time order */
				captures_read(4096);
		}
		if (req_wait_count())
			req_retry();
		tpl_save_due();
		padlink_reap();
	}
	logmsg("stopping (signal)");
	tpl_write_if_dirty();   /* templates learned in a call that had not ended yet */
	hist_flush();
	pages_flush();
	pages_quit();
	rs485_quit();
	rec_quit();
	cctv_quit();
	quit(0);
}
