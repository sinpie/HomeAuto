/* Local control: clients are read in the main loop like the panels (the loop never waits for one): the command line,
 * or what came within 1 s (an empty command is "status"). The answer fits the socket buffer: written without waiting. */
#include "ctl.h"
#include "door.h"
#include "elev.h"
#include "ev.h"
#include "irelay.h"
#include "itpl.h"
#include "padlink.h"
#include "rlink.h"
#include "hist.h"
#include "pages.h"
#include "cctv.h"
#include "padota.h"
#include "rec.h"
#include "rs485.h"
#include "poll.h"
#include "settings.h"
#include "sides.h"
#include "video.h"
#include "wallpad.h"
#include "wifi.h"
#include <errno.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static int ctl_fd = -1;
static struct client {
	int fd;
	char buf[201];
	int len;
	double until;
	int waiting;          /* the status is ready, the relay's STATUS lines are awaited (until wait_until) */
	double wait_until;
	struct buf ans;
} cl[4];
static int ncl;

void ctl_init(void)
{
	const char *path = cfg_or("CTL_SOCKET", "/run/lancap-events.sock");
	struct sockaddr_un a;
	unlink(path);
	memset(&a, 0, sizeof a);
	a.sun_family = AF_UNIX;
	snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
	mode_t old = umask(077);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd >= 0 && (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 4) < 0)) {
		int e = errno;
		close(fd);
		fd = -1;
		errno = e;
	}
	umask(old);
	if (fd < 0)
		logmsg("control socket %s: %s", path, strerror(errno));
	ctl_fd = fd;
}

int ctl_listen_fd(void) { return ctl_fd; }
int ctl_count(void) { return ncl; }

int ctl_clients(int *fds, int max)   /* the ones still being read (not those waiting for the relay) */
{
	int i, n = 0;
	for (i = 0; i < ncl && n < max; i++)
		if (!cl[i].waiting)
			fds[n++] = cl[i].fd;
	return n;
}

static void finish(int i)   /* a waiting client: the status and the relay's lines (or that it did not answer) */
{
	struct client k = cl[i];
	cl[i] = cl[--ncl];
	lk_status_text(&k.ans);
	if (send(k.fd, BUF_D(&k.ans), k.ans.len, MSG_NOSIGNAL | MSG_DONTWAIT) < 0) {
		/* nothing: the client went away */
	}
	close(k.fd);
	buf_free(&k.ans);
}

void ctl_relay_status_done(void)
{
	for (int i = 0; i < ncl;)
		if (cl[i].waiting)
			finish(i);
		else
			i++;
}

void ctl_serve(void)
{
	for (;;) {
		int s = accept4(ctl_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
		if (s < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {   /* the socket stays readable: no busy loop */
				struct timespec ts = { 0, 50000000 };
				nanosleep(&ts, NULL);
			}
			return;
		}
		if (ncl >= 4) {
			close(s);
			continue;
		}
		memset(&cl[ncl], 0, sizeof cl[ncl]);
		cl[ncl].fd = s;
		cl[ncl].len = 0;
		cl[ncl].until = mono_f() + 1;
		ncl++;
	}
}

static int wordstr(const char *s, size_t n)
{
	if (!n)
		return 0;
	for (size_t i = 0; i < n; i++)
		if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '_'))
			return 0;
	return 1;
}

static void ctl_answer(int i)
{
	struct client k = cl[i];
	cl[i] = cl[--ncl];
	int n = k.len;
	while (n && (k.buf[n - 1] == ' ' || k.buf[n - 1] == '\t' || k.buf[n - 1] == '\n' || k.buf[n - 1] == '\r' ||
		     k.buf[n - 1] == '\f' || k.buf[n - 1] == '\v'))
		n--;
	k.buf[n] = 0;
	struct buf o = { 0 };
	/* ^get (\w+)$ (Perl's $ also before a final newline: already stripped) */
	if (n > 4 && !memcmp(k.buf, "get ", 4) && wordstr(k.buf + 4, (size_t)n - 4)) {
		char l[200];
		st_line(k.buf + 4, l, sizeof l);
		buf_addf(&o, "%s\n", l);
	} else if (!strcmp(k.buf, "status") || !n) {
		status_text(&o);
		/* with lancap-relay carrying the call port: its STATUS lines too (scripts, template, recent calls), asked now
		 * and appended when its "STATUS end" comes (at most 0.5 s; the loop never waits for it) */
		if (lk_status_ask()) {
			k.waiting = 1;
			k.wait_until = mono_f() + 0.5;
			k.ans = o;
			cl[ncl++] = k;
			if (lk_status_done())
				ctl_relay_status_done();
			return;
		}
	} else {
		buf_adds(&o, "unknown command (status | get TOPIC)\n");
	}
	if (send(k.fd, BUF_D(&o), o.len, MSG_NOSIGNAL | MSG_DONTWAIT) < 0) {
		/* nothing: the client went away */
	}
	close(k.fd);
	buf_free(&o);
}

void ctl_read_fd(int fd)
{
	int i;
	for (i = 0; i < ncl; i++)
		if (cl[i].fd == fd)
			break;
	if (i == ncl)
		return;
	struct client *k = &cl[i];
	ssize_t n = recv(fd, k->buf + k->len, (size_t)(200 - k->len), MSG_DONTWAIT);
	if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
		return;
	if (n > 0)
		k->len += (int)n;
	if (n <= 0 || memchr(k->buf, '\n', (size_t)k->len) || k->len >= 200)
		ctl_answer(i);
}

void ctl_expire(void)
{
	for (int i = 0; i < ncl;)
		if (cl[i].waiting && mono_f() > cl[i].wait_until)
			finish(i);
		else if (!cl[i].waiting && mono_f() > cl[i].until)
			ctl_answer(i);
		else
			i++;
}

static void age(char *out, size_t n, long t)
{
	if (t > NEVER)
		snprintf(out, n, "%ld s ago", mono_s() - t);
	else
		snprintf(out, n, "never");
}

static int by_since(const void *a, const void *b)
{
	const struct conn *x = *(const struct conn *const *)a, *y = *(const struct conn *const *)b;
	return x->since < y->since ? -1 : x->since > y->since;
}

static int by_name(const void *a, const void *b)
{
	return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void word_after(const char *s, const char *pre, char *out, size_t n)   /* (\w+) after pre, "" = none */
{
	out[0] = 0;
	if (!s)
		return;
	size_t k = 0;
	while (k + 1 < n && ((s[k] >= 'a' && s[k] <= 'z') || (s[k] >= 'A' && s[k] <= 'Z') || (s[k] >= '0' && s[k] <= '9') || s[k] == '_')) {
		out[k] = s[k];
		k++;
	}
	out[k] = 0;
	(void)pre;
}

void status_text(struct buf *o)
{
	long now = mono_s();
	char a[48], b[48];
	buf_addf(o, "lancap-events up %ld s; panels %d/%d connected, %d authenticating; beacon every %d s\n", now - STARTED, NCONNS,
		 PANEL_MAX, NPENDS, NCONNS ? 5 : 3);
	buf_addf(o, "ports: apartment %s, wallpad %s%s; ", WAN_IF, LAN_IF,
		 strcmp(WAN_IF, CFG_WAN) ? " (swapped from lancap.conf: the cables are the other way round)" : "");
	if (SIDES_OFF[0])
		buf_addf(o, "NOT USED: %s\n", SIDES_OFF);
	else if (SIDES_OK) {
		age(a, sizeof a, SIDES_AT);
		buf_addf(o, "confirmed (%s, %s)\n", SIDES_HOW, a);
	} else
		buf_adds(o, "not confirmed yet, nothing is sent on the wired side\n");
	buf_addf(o, "poll: %s", poll_mode());
	if (POLL_OFF[0])
		buf_addf(o, " (%s)", POLL_OFF);
	if (POLL_ON) {
		char nx[32];
		if (POLL_NEXT > now)
			snprintf(nx, sizeof nx, "%ld s", POLL_NEXT - now);
		else
			snprintf(nx, sizeof nx, "due");
		age(a, sizeof a, LAST_CHANGE);
		buf_addf(o, ", interval %d s (slow %d, fast %d for %d s after a change), next in %s, last change %s", poll_interval(), POLL_SEC,
			 POLL_FAST, POLL_HOLD, nx, a);
	}
	buf_adds(o, "\n");
	buf_addf(o, "server traffic: %ld status polls ok, %ld failed; calls %ld sent, %ld accepted; panel requests: %ld joined, %ld refused, %ld GET, %ld SUB (GET/SUB never reach the server)\n",
		 ST.polls, ST.poll_failed, ST.calls_sent, ST.calls_ok, ST.calls_joined, ST.calls_denied, ST.gets, ST.subs);
	char d;
	buf_adds(o, "call: ");
	if (CALL_UNTIL > now)
		buf_addf(o, "waiting (%c) for %ld s more", CALL_DIR, CALL_UNTIL - now);
	else if (call_pending(&d))
		buf_addf(o, "pending (%c)", d);
	else if (call_on_its_way(&d))
		buf_addf(o, "on its way (%c)", d);
	else
		buf_adds(o, "none");
	if (call_waiters_n())
		buf_addf(o, ", %d panel(s) waiting for the result", call_waiters_n());
	buf_addf(o, "; home floor %s%s\n", HOME_DEF ? HOME_STR : "?", HOME_SRC[0] && strcmp(HOME_SRC, "config") ? " (guess)" : "");
	for (int t = 0; t < NTOPIC; t++) {
		char l[200], *f[5] = { 0 }, *save = NULL;
		int nf = 0;
		st_line(TOPICS[t], l, sizeof l);
		for (char *p = strtok_r(l, "|", &save); p && nf < 5; p = strtok_r(NULL, "|", &save))
			f[nf++] = p;
		buf_addf(o, "topic %-8s %-14s changed %s s ago, confirmed %s s ago\n", TOPICS[t], f[2] ? f[2] : "", f[3] ? f[3] : "",
			 f[4] ? f[4] : "");
	}
	if (wallpad_known()) {
		buf_addf(o, "wallpad address: %s (%s", WALLPAD, WALLPAD_SRC);
		if (WALLPAD_MAC[0])
			buf_addf(o, ", %s", WALLPAD_MAC);
		buf_adds(o, ")\n");
	} else
		buf_adds(o, "wallpad address: not known\n");
	{
		char ls[200];
		learn_status(ls, sizeof ls);
		buf_addf(o, "%s\n", ls);
	}
	struct conn *list[CONN_SNAP];
	int n = conns_snapshot(list);
	qsort(list, (size_t)n, sizeof *list, by_since);
	for (int i = 0; i < n; i++) {
		struct conn *c = list[i];
		struct buf m = { 0 };
		if (!c->v2)
			buf_adds(&m, "v1");
		else if (c->subs_all)
			buf_adds(&m, "v2 (all)");
		else {
			const char *k[NTOPIC];
			int nk = 0;
			for (int t = 0; t < NTOPIC; t++)
				if (c->subs & (1u << t))
					k[nk++] = TOPICS[t];
			qsort(k, (size_t)nk, sizeof *k, by_name);
			buf_adds(&m, "v2 (");
			for (int t = 0; t < nk; t++)
				buf_addf(&m, "%s%s", t ? "," : "", k[t]);
			buf_adds(&m, ")");
		}
		buf_addf(o, "panel %-15s %s, connected %ld s, %ld lines sent, %zu B queued\n", c->peer, buf_cstr(&m), now - c->since, c->sent,
			 c->out.len);
		buf_free(&m);
	}
	struct buf s = { 0 };
	settings_status(&s);
	buf_addf(o, "settings: %s; %ld SET received, %ld refused\n", buf_cstr(&s), ST.sets, ST.set_bad);
	buf_free(&s);
	buf_adds(o, "wifi: ");
	if (!strncmp(WMODE_LINE, "WIFI|MODE|", 10) && (word_after(WMODE_LINE + 10, "", a, sizeof a), a[0]))
		buf_addf(o, "%s network", a);
	else
		buf_adds(o, "lancap-wifi not running (or trying the home network)");
	const char *lf = strstr(WMODE_LINE, "|LAST|fail|");
	if (lf && (word_after(lf + 11, "", b, sizeof b), b[0]))
		buf_addf(o, " (last try failed: %s)", b);
	buf_addf(o, "; %ld profile(s) from pads, %ld refused\n", ST.wifi_ok, ST.wifi_bad);
	buf_adds(o, "door: ");
	if (DOOR.on) {
		buf_adds(o, DOOR.state);
		if (DOOR.by[0])
			buf_addf(o, " by the %s", DOOR.by);
		buf_addf(o, ", station %s, %ld s", DOOR.station, now - DOOR.at);
	} else
		buf_adds(o, "no call");
	char di[600];
	door_idx_list(di, sizeof di);
	buf_addf(o, "; %ld calls since start; RING index: %s\n", ST.door_calls, di[0] ? di : "none (INTERCOM_DOORS)");
	video_status(o);
	buf_adds(o, "\n");
	struct buf r = { 0 }, t = { 0 };
	relay_status(&r);
	tpl_status(&t);
	buf_addf(o, "intercom relay: %s; %s; %ld answered, %ld OPEN sent, %ld frames sent, %ld caller FACILITY, audio %ld in / %ld out; templates: %s\n",
		 RELAY_ON ? "ON" : "off (INTERCOM_RELAY=0: nothing is sent)", buf_cstr(&r), ST.relay_answers, ST.relay_opens, ST.relay_frames, ST.caller_facility,
		 ST.rtp_in, ST.rtp_out, buf_cstr(&t));
	buf_free(&r);
	buf_free(&t);
	buf_addf(o, "car alerts: %ld since start\n", ST.cars);
	if (pages_on()) {   /* lines the Perl daemon does not have: only with the features that need them */
		char pg[300];
		pages_status(pg, sizeof pg);
		buf_addf(o, "pages: %s\n", pg);
	}
	{
		char cc[200];
		cctv_status(cc, sizeof cc);
		if (strncmp(cc, "off (no", 7))
			buf_addf(o, "cctv: %s\n", cc);
		{
			char po[200];
			padota_status(po, sizeof po);
			buf_addf(o, "pad updates: %s\n", po);
		}
	}
	if (rs485_on()) {
		char rs[400];
		rs485_status(rs, sizeof rs);
		buf_addf(o, "rs485: %s\n", rs);
	}
	if (cfg_int("REC", 0, 0) == 1) {
		char rc[300];
		rec_status(rc, sizeof rc);
		buf_addf(o, "rec: %s\n", rc);
	}
	if (hist_count())
		buf_addf(o, "call history: %d entries\n", hist_count());
	char cd[96];
	unsigned long drops = capture_drops(cd, sizeof cd);
	if (drops)   /* only then: otherwise the status is as the Perl daemon's */
		buf_addf(o, "capture: %lu frames dropped by the kernel (%s)\n", drops, cd);
	buf_addf(o, "links: %ld authenticated, %ld refused, %ld dropped, %ld replaced\n", ST.auth_ok, ST.auth_fail, ST.dropped, ST.replaced);
	struct buf bl = { 0 };
	if (fail_blocked_list(&bl))
		buf_addf(o, "blocked for a while after failed AUTH: %s\n", buf_cstr(&bl));
	buf_free(&bl);
}
