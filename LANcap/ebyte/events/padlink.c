/* Panel links (header of lancap-events: "Discovery", "Security", lines v1/v2). */
#include "padlink.h"
#include "padota.h"
#include "hist.h"
#include "pages.h"
#include "cctv.h"
#include "rs485.h"
#include "rec.h"
#include "padx.h"
#include "crypto.h"
#include "ev.h"
#include "irelay.h"
#include "poll.h"
#include "settings.h"
#include "video.h"
#include "wallpad.h"
#include "wifi.h"
#include <arpa/inet.h>
#include <errno.h>
#include <time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct conn **CONNS;
int NCONNS, PANEL_MAX;
struct pend **PENDS;
int NPENDS;
static int listen_fd = -1;
static uint64_t next_id = 1;
static long last_ping = NEVER;
static const int OUT_MAX = 8192;   /* bytes queued for one panel; beyond that the panel is dropped */

/* the dropped ones are freed at the end of the loop round (code up the stack may still hold them) */
static struct conn **grave_c;
static int ngrave_c;
static struct pend **grave_p;
static int ngrave_p;

struct failrec {
	char peer[48];
	long count, until;
};
static struct failrec *fails;
static int nfails;

static void *grow(void *a, int n, size_t sz)
{
	void *q = realloc(a, sz * (size_t)(n + 1));
	if (!q)
		abort();
	return q;
}

int padlink_listen_fd(void) { return listen_fd; }

void tune_sock(int fd)   /* dead peers are noticed within about 35 s even while data waits for an ACK */
{
	int one = 1, idle = 20, intvl = 5, cnt = 3;
	unsigned uto = 30000;
	setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof intvl);
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof cnt);
	setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &uto, sizeof uto);
}

int listen_tcp(int port, int backlog)
{
	struct sockaddr_in a;
	int one = 1, fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_port = htons((uint16_t)port);
	if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, backlog) < 0) {
		int e = errno;
		close(fd);
		errno = e;
		return -1;
	}
	return fd;
}

void padlink_init(void)
{
	PANEL_MAX = cfg_int("PANEL_MAX", 8, 1);
	if (PANEL_MAX > CONN_SNAP)
		PANEL_MAX = CONN_SNAP;
	listen_fd = listen_tcp(PANEL_PORT, 16);
	if (listen_fd < 0)
		die("lancap-events: listen on %s: %s\n", cfg("PANEL_PORT"), strerror(errno));
}

int conns_snapshot(struct conn **out)
{
	if (NCONNS)
		memcpy(out, CONNS, sizeof *out * (size_t)NCONNS);
	return NCONNS;
}

struct conn *conn_by_id(uint64_t id)
{
	int i;
	for (i = 0; id && i < NCONNS; i++)
		if (CONNS[i]->id == id)
			return CONNS[i];
	return NULL;
}

int conn_live(const struct conn *c)
{
	return c && !c->dead;
}

void conn_drop(struct conn *c, const char *why)
{
	int i;
	if (!conn_live(c))
		return;
	for (i = 0; i < NCONNS; i++)
		if (CONNS[i] == c) {
			memmove(CONNS + i, CONNS + i + 1, sizeof *CONNS * (size_t)(NCONNS - i - 1));
			NCONNS--;
			break;
		}
	c->dead = 1;
	close(c->fd);
	c->fd = -1;
	grave_c = grow(grave_c, ngrave_c, sizeof *grave_c);
	grave_c[ngrave_c++] = c;
	ST.dropped++;
	logmsg("pad %s dropped: %s (%d connected)", c->peer, why, NCONNS);
	relay_conn_gone(c, why);   /* handled by relay_tick: this may run deep inside the relay itself */
}

int conn_flush(struct conn *c)
{
	while (c->out.len) {
		ssize_t n = send(c->fd, BUF_D(&c->out), c->out.len, MSG_NOSIGNAL | MSG_DONTWAIT);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
				return 1;
			char why[160];
			snprintf(why, sizeof why, "write failed: %s", strerror(errno));
			conn_drop(c, why);
			return 0;
		}
		buf_drop(&c->out, (size_t)n);
	}
	return 1;
}

int send_to(struct conn *c, const char *line)
{
	if (!conn_live(c))
		return 0;
	if (strlen(line) > 63) {
		logmsg("line too long, not sent: %s", line);
		return 0;
	}
	seal_line(&c->kenc, &c->kmac, ++c->seq, line, &c->out);
	c->sent++;
	if (c->out.len > (size_t)OUT_MAX) {
		conn_drop(c, "not reading (send queue full)");
		return 0;
	}
	return conn_flush(c);
}

/* ---- failed AUTH: slows further tries from that address down ---- */
static struct failrec *fail_find(const char *peer)
{
	int i;
	for (i = 0; i < nfails; i++)
		if (!strcmp(fails[i].peer, peer))
			return &fails[i];
	return NULL;
}

static void fail_del(const char *peer)
{
	struct failrec *f = fail_find(peer);
	if (f) {
		*f = fails[--nfails];
	}
}

void fail_forget(void)
{
	long now = mono_s();
	int i;
	for (i = 0; i < nfails;)
		if (fails[i].until < now - 600)
			fails[i] = fails[--nfails];
		else
			i++;
}

int fail_blocked_list(struct buf *out)
{
	int i, n = 0;
	long now = mono_s();
	for (i = 0; i < nfails; i++)
		if (fails[i].until > now) {
			if (n++)
				buf_adds(out, ", ");
			buf_adds(out, fails[i].peer);
		}
	return n;
}

static void pend_remove(struct pend *p)
{
	int i;
	for (i = 0; i < NPENDS; i++)
		if (PENDS[i] == p) {
			memmove(PENDS + i, PENDS + i + 1, sizeof *PENDS * (size_t)(NPENDS - i - 1));
			NPENDS--;
			break;
		}
	p->dead = 1;
	grave_p = grow(grave_p, ngrave_p, sizeof *grave_p);
	grave_p[ngrave_p++] = p;
}

void pend_accepted(struct pend *p)   /* AUTH checked out: the pending connection leaves the list (its fd is taken) */
{
	pend_remove(p);
	fail_del(p->peer);
	ST.auth_ok++;
}

static void pend_fail_n(struct pend *p, const char *why);
void pend_fail(struct pend *p, const char *why) { pend_fail_n(p, why); }
static void pend_fail_quiet(struct pend *p) { pend_fail_n(p, NULL); }

static void pend_fail_n(struct pend *p, const char *why)
{
	pend_remove(p);
	close(p->fd);
	p->fd = -1;
	ST.auth_fail++;
	struct failrec *f = fail_find(p->peer);
	if (!f) {
		fails = grow(fails, nfails, sizeof *fails);
		f = &fails[nfails++];
		snprintf(f->peer, sizeof f->peer, "%s", p->peer);
		f->count = 0;
		f->until = 0;
	}
	f->count++;
	long wait = f->count * 2;
	if (wait > 30)
		wait = 30;
	f->until = mono_s() + wait;
	if (why)
		logmsg("pad connection refused: %s (from %s; next try from there accepted in %lds)", why, p->peer, wait);
}

void panel_accept(int lfd, int video)
{
	struct sockaddr_storage sa;
	socklen_t sl;
	int fd;
	for (;;) {
		sl = sizeof sa;
		fd = accept4(lfd, (struct sockaddr *)&sa, &sl, SOCK_NONBLOCK | SOCK_CLOEXEC);
		if (fd < 0) {
			if (errno == EINTR || errno == ECONNABORTED)
				continue;
			if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {   /* the socket stays readable: no busy loop */
				struct timespec ts = { 0, 50000000 };
				nanosleep(&ts, NULL);
			}
			return;
		}
		char peer[48] = "?";
		if (sa.ss_family == AF_INET)
			inet_ntop(AF_INET, &((struct sockaddr_in *)&sa)->sin_addr, peer, sizeof peer);
		struct failrec *f = fail_find(peer);
		int same = 0;   /* one address holds two waiting places at most, so it cannot fill them all */
		for (int i = 0; i < NPENDS; i++)
			same += !strcmp(PENDS[i]->peer, peer);
		if ((f && mono_s() < f->until) || same >= 2) {   /* nothing is sent to it */
			close(fd);
			continue;
		}
		if (NPENDS >= 16) {   /* full: the oldest waiting one goes (a pad answers within a second, so the oldest is the
			               * one that does not; refusing the new one let a host using many addresses lock the pads
			               * out, security pass 2026-12-11). It counts as a failed try for its address. */
			struct pend *old = PENDS[0];
			for (int i = 1; i < NPENDS; i++)
				if (PENDS[i]->deadline < old->deadline)
					old = PENDS[i];
			static long evict_logged = NEVER;
			if (mono_s() - evict_logged >= 60) {
				evict_logged = mono_s();
				logmsg("pad connections: 16 waiting, the oldest (from %s) pushed out", old->peer);
			}
			pend_fail_quiet(old);
		}
		tune_sock(fd);
		struct pend *p = calloc(1, sizeof *p);
		if (!p)
			abort();
		p->fd = fd;
		p->video = video ? 1 : 0;
		snprintf(p->peer, sizeof p->peer, "%s", peer);
		rnd_bytes(p->nl, 8);
		p->deadline = mono_s() + 5;
		PENDS = grow(PENDS, NPENDS, sizeof *PENDS);
		PENDS[NPENDS++] = p;
		char hello[64], hx[17];
		hex_enc(p->nl, 8, hx);
		int hl = snprintf(hello, sizeof hello, "HELLO|LANcap|%s\n", hx);
		ssize_t n = send(fd, hello, (size_t)hl, MSG_NOSIGNAL | MSG_DONTWAIT);
		if (n != hl)
			pend_fail(p, "write failed");
	}
}

void pend_expire(void)
{
	struct pend *list[64];
	int i, n = NPENDS < 64 ? NPENDS : 64;
	if (n)
		memcpy(list, PENDS, sizeof *list * (size_t)n);
	for (i = 0; i < n; i++)
		if (!list[i]->dead && list[i]->deadline < mono_s())
			pend_fail(list[i], "no AUTH within 5 s");
}

static void conn_lines(struct conn *c);

static void conn_new(struct pend *p, const unsigned char np[8])
{
	struct conn *list[CONN_SNAP];
	int i, n;
	pend_accepted(p);
	n = conns_snapshot(list);
	for (i = 0; i < n; i++) {
		if (strcmp(list[i]->peer, p->peer))
			continue;
		ST.replaced++;
		conn_drop(list[i], "replaced by a new connection from the same address");
	}
	if (NCONNS >= PANEL_MAX) {
		close(p->fd);
		p->fd = -1;
		logmsg("pad %s refused: %d panels connected (PANEL_MAX)", p->peer, PANEL_MAX);
		return;
	}
	struct conn *c = calloc(1, sizeof *c);
	if (!c)
		abort();
	c->id = next_id++;
	c->fd = p->fd;
	p->fd = -1;
	snprintf(c->peer, sizeof c->peer, "%s", p->peer);
	buf_add(&c->rx, BUF_D(&p->buf), p->buf.len);
	c->since = mono_s();
	c->set_due = mono_s() + 2;
	c->set_due_on = 1;
	session_key(&c->kenc, "enc|", p->nl, np);
	session_key(&c->kmac, "mac|", p->nl, np);
	CONNS = grow(CONNS, NCONNS, sizeof *CONNS);
	CONNS[NCONNS++] = c;
	logmsg("pad connected from %s (authenticated, %d connected)", c->peer, NCONNS);
	c->has_call = relay_conn_back(c);   /* the panel that has the call came back: the call is its again */
	unsigned char m[16], in[2 + 16];
	char hx[33];
	memcpy(in, "L|", 2);
	memcpy(in + 2, np, 8);
	memcpy(in + 10, p->nl, 8);
	mac16(&PANEL_HK, in, sizeof in, NULL, 0, m);
	hex_enc(m, 16, hx);
	buf_addf(&c->out, "OK|%s\n", hx);
	if (!conn_flush(c))
		return;
	/* PING first: the v1 pad drops every line until its first PING (it is "offline" before that) */
	send_to(c, "PING");
	padx_caps(c);
	rec_hello(c);   /* REC|S (no line when REC=0: the pad records by itself) */
	cctv_hello(c);  /* CCTV|S (no line when CCTV is off) */
	padota_hello(c);   /* OTA|S per target (no lines without the card) */
	char l[96];
	if (wallpad_known()) {
		snprintf(l, sizeof l, "WALLPAD|%s", WALLPAD);
		send_to(c, l);
	}
	if (store_val(T_WIFI)) {
		snprintf(l, sizeof l, "WIFI|%s", store_val(T_WIFI));
		send_to(c, l);
	}
	char wl[2][96];
	int nw = wifi_mode_lines(wl);
	for (i = 0; i < nw; i++)
		send_to(c, wl[i]);
	padx_connected(c);
	if (c->has_call) {   /* it came back during its call: the call is still its own */
		c->has_call = 0;
		send_to(c, "RES|ANSWER|OK");
	}
	if (c->rx.len)   /* anything the pad sent right after AUTH */
		conn_lines(c);
}

static int match_auth(const char *l, size_t n, unsigned char np[8], unsigned char m[16])
{
	/* ^AUTH\|([0-9a-f]{16})\|([0-9a-f]{32})$ */
	size_t i;
	if (n != 5 + 16 + 1 + 32 || memcmp(l, "AUTH|", 5) || l[21] != '|')
		return 0;
	for (i = 5; i < n; i++)
		if (i != 21 && !((l[i] >= '0' && l[i] <= '9') || (l[i] >= 'a' && l[i] <= 'f')))
			return 0;
	hex_dec(l + 5, 16, np);
	hex_dec(l + 22, 32, m);
	return 1;
}

void pend_read(struct pend *p)
{
	char tmp[256];
	ssize_t n = recv(p->fd, tmp, sizeof tmp, MSG_DONTWAIT);
	if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
		return;
	if (n <= 0) {
		pend_fail(p, "closed before AUTH");
		return;
	}
	buf_add(&p->buf, tmp, (size_t)n);
	if (p->buf.len > 300) {
		pend_fail(p, "AUTH line too long");
		return;
	}
	char *d = (char *)BUF_D(&p->buf), *nl = memchr(d, '\n', p->buf.len);
	if (!nl)
		return;
	size_t ll = (size_t)(nl - d);
	char line[301];
	memcpy(line, d, ll);
	buf_drop(&p->buf, ll + 1);
	if (ll && line[ll - 1] == '\r')
		ll--;
	unsigned char np[8], m[16], want[16], in[3 + 16];
	if (!match_auth(line, ll, np, m)) {
		pend_fail(p, "bad AUTH line");
		return;
	}
	size_t pl = p->video ? 3 : 2;
	memcpy(in, p->video ? "VP|" : "P|", pl);
	memcpy(in + pl, p->nl, 8);
	memcpy(in + pl + 8, np, 8);
	mac16(&PANEL_HK, in, pl + 16, NULL, 0, want);
	if (!ct_eq(m, want, 16)) {
		pend_fail(p, "wrong key");
		return;
	}
	if (p->video)
		vconn_new(p, np);
	else
		conn_new(p, np);
}

/* ---- pad -> LANcap commands ---- */
static int at_end(size_t i, const char *s, size_t n)   /* Perl's $ : the end, or just before a final newline */
{
	return i == n || (i + 1 == n && s[i] == '\n');
}

static size_t run_of(const char *s, size_t n, size_t i, int (*ok)(int))
{
	size_t j = i;
	while (j < n && ok((unsigned char)s[j]))
		j++;
	return j - i;
}
static int lower(int c) { return c >= 'a' && c <= 'z'; }
static int wordc(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }
static int notnl(int c) { return c != '\n'; }
static int digitc(int c) { return c >= '0' && c <= '9'; }

static int eq(const char *s, size_t n, const char *w)
{
	return n == strlen(w) && !memcmp(s, w, n);
}

static void pad_sub(struct conn *c, const char *s, size_t n)
{
	/* ^SUB(?:\|([a-z]{1,16}(?:,[a-z]{1,16}){0,7}))?$ */
	int want[NTOPIC > 8 ? NTOPIC : 8], nw = 0, list = 0, i;
	if (n < 3 || memcmp(s, "SUB", 3))
		goto unknown;
	size_t at = 3;
	if (!at_end(at, s, n)) {
		if (s[at] != '|')
			goto unknown;
		at++;
		list = 1;
		int parts = 0;
		for (;;) {
			size_t r = run_of(s, n, at, lower);
			if (r < 1 || r > 16 || ++parts > 8)
				goto unknown;
			char t[17];
			memcpy(t, s + at, r);
			t[r] = 0;
			int k = topic_idx(t);
			if (k >= 0)
				want[nw++] = k;
			at += r;
			if (at < n && s[at] == ',') {
				at++;
				continue;
			}
			if (!at_end(at, s, n))
				goto unknown;
			break;
		}
	}
	c->v2 = 1;
	c->subs_all = !list;
	c->subs = 0;
	for (i = 0; i < nw; i++)
		c->subs |= 1u << want[i];
	ST.subs++;
	if (!list) {
		logmsg("pad %s subscribed: all", c->peer);
		for (i = 0; i < NTOPIC; i++)
			want[i] = i;
		nw = NTOPIC;
	} else {
		struct buf b = { 0 };
		for (i = 0; i < nw; i++) {
			if (i)
				buf_adds(&b, ",");
			buf_adds(&b, TOPICS[want[i]]);
		}
		logmsg("pad %s subscribed: %s", c->peer, nw ? buf_cstr(&b) : "(nothing known)");
		buf_free(&b);
	}
	char l[160];
	for (i = 0; i < nw; i++) {   /* the current state at once, from the store */
		st_line(TOPICS[want[i]], l, sizeof l);
		send_to(c, l);
	}
	return;
unknown:
	logmsg("unknown command from %s (ignored)", c->peer);
}

static void pad_command(struct conn *c, const char *s, size_t n)
{
	size_t r;
	if (n >= 6 && !memcmp(s, "CALL|", 5) && (s[5] == 'U' || s[5] == 'D') && at_end(6, s, n)) {
		call_request(c, s[5]);
	} else if (n >= 3 && !memcmp(s, "SUB", 3)) {
		pad_sub(c, s, n);
	} else if (n > 4 && !memcmp(s, "GET|", 4) && (r = run_of(s, n, 4, lower)) >= 1 && r <= 16 && at_end(4 + r, s, n)) {
		char t[17], l[160];
		memcpy(t, s + 4, r);
		t[r] = 0;
		ST.gets++;
		st_line(t, l, sizeof l);   /* from the store: never a server query */
		send_to(c, l);
	} else if (n > 4 && !memcmp(s, "SET|", 4) && (r = run_of(s, n, 4, lower)) >= 1 && r <= 16 && 4 + r < n && s[4 + r] == '|') {
		/* ^SET\|([a-z]{1,16})\|(.{1,48})$ */
		size_t v0 = 4 + r + 1, vr = run_of(s, n, v0, notnl);
		if (vr > 48)
			vr = 48;   /* (.{1,48})$ : only if the rest fits */
		if (vr >= 1 && at_end(v0 + vr, s, n)) {
			char k[17], v[49];
			memcpy(k, s + 4, r);
			k[r] = 0;
			memcpy(v, s + v0, vr);
			v[vr] = 0;
			if (memchr(v, 0, vr))
				logmsg("SET from %s: '%s' not allowed or bad value (ignored)", c->peer, k), ST.set_bad++;
			else
				setting_from(c, k, v);
		} else {
			logmsg("unknown command from %s (ignored)", c->peer);
		}
	} else if (n > 7 && !memcmp(s, "ANSWER|", 7) && (r = run_of(s, n, 7, wordc)) >= 1 && r <= 16 && at_end(7 + r, s, n)) {
		char st[17];
		memcpy(st, s + 7, r);
		st[r] = 0;
		relay_answer(c, st);   /* intercom relay (stage 2) */
	} else if (eq(s, n, "ANSWER|?")) {   /* a call whose station is not known is never taken */
		relay_res(c, "RES|ANSWER|FAIL|nocall", "the call has no station number");
	} else if (n > 5 && !memcmp(s, "HIST|", 5) && (r = run_of(s, n, 5, digitc)) >= 1 && r <= 12 && at_end(5 + r, s, n)) {
		char v[13];
		memcpy(v, s + 5, r);
		v[r] = 0;
		hist_cmd(c, v);
	} else if (pages_cmd(c, s, n)) {   /* ENERGY, NOTICE, ELOG, EDAY */
	} else if (rs485_cmd(c, s, n)) {   /* RS|SUB, RS|C */
	} else if (rec_cmd(c, s, n)) {     /* REC|LIST, REC|DEL */
	} else if (eq(s, n, "OPEN")) {
		relay_open_cmd(c);
	} else if (eq(s, n, "HANGUP")) {
		if (relay_has_panel(c))
			relay_hangup("hung up on the panel");
		else
			logmsg("HANGUP from %s: it has no call (ignored)", c->peer);
	} else if (n >= 5 && !memcmp(s, "WIFI|", 5)) {
		wifi_line(c, s, n);   /* a Wi-Fi profile for LANcap (setup network) */
	} else if (eq(s, n, "PING")) {
	} else {
		logmsg("unknown command from %s (ignored)", c->peer);
	}
}

static int pad_frame(struct conn *c, const char *l, size_t n)
{
	/* ^C\|(\d{1,9})\|((?:[0-9a-f]{2}){1,63})\|([0-9a-f]{32})$ */
	size_t i = 2, d, h;
	unsigned char ct[63], tag[16], want[16], pt[63], m[8];
	uint64_t s = 0;
	if (n < 2 || l[0] != 'C' || l[1] != '|')
		goto bad;
	for (d = 0; i < n && l[i] >= '0' && l[i] <= '9'; i++, d++)
		s = s * 10 + (uint64_t)(l[i] - '0');
	if (d < 1 || d > 9 || i >= n || l[i] != '|')
		goto bad;
	i++;
	for (h = 0; i + h < n && ((l[i + h] >= '0' && l[i + h] <= '9') || (l[i + h] >= 'a' && l[i + h] <= 'f')); h++)
		;
	/* the hex run is followed by "|" and the 32-char tag */
	if (h < 2 || h % 2 || h > 126 || i + h >= n || l[i + h] != '|')
		goto bad;
	if (n - (i + h + 1) != 32 || !is_hex(l + i + h + 1, 32))
		goto bad;
	for (size_t k = i + h + 1; k < n; k++)
		if (l[k] >= 'A' && l[k] <= 'F')
			goto bad;
	hex_dec(l + i, h, ct);
	hex_dec(l + i + h + 1, 32, tag);
	memcpy(m, "P2L|", 4);
	put32(m + 4, (uint32_t)s);
	mac16(&c->kmac, m, 8, ct, h / 2, want);
	if (!(s == c->rxseq + 1 && ct_eq(tag, want, 16))) {
		conn_drop(c, "pad frame with a wrong sequence number or tag");
		return 0;
	}
	c->rxseq = s;
	unsigned char pre[5];
	pre[0] = 'P';
	put32(pre + 1, (uint32_t)s);
	kxor(&c->kenc, pre, 5, ct, h / 2, pt);
	pad_command(c, (const char *)pt, h / 2);
	return conn_live(c);
bad:
	conn_drop(c, "pad sent a malformed line");
	return 0;
}

static void conn_lines(struct conn *c)
{
	for (;;) {
		char *d = (char *)BUF_D(&c->rx), *nl = c->rx.len ? memchr(d, '\n', c->rx.len) : NULL;
		if (!nl)
			break;
		size_t ll = (size_t)(nl - d);
		char *line = malloc(ll + 1);
		if (!line)
			abort();
		memcpy(line, d, ll);
		buf_drop(&c->rx, ll + 1);
		if (ll && line[ll - 1] == '\r')
			ll--;
		int ok = pad_frame(c, line, ll);
		free(line);
		if (!ok)
			return;
	}
	if (c->rx.len > 300)
		conn_drop(c, "pad line too long");
}

void conn_read(struct conn *c)
{
	char tmp[1024];
	ssize_t n = recv(c->fd, tmp, sizeof tmp, MSG_DONTWAIT);
	if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
		return;
	if (n <= 0) {
		char why[160];
		if (n == 0)
			snprintf(why, sizeof why, "pad closed the connection");
		else
			snprintf(why, sizeof why, "read failed: %s", strerror(errno));
		conn_drop(c, why);
		return;
	}
	buf_add(&c->rx, tmp, (size_t)n);
	conn_lines(c);
}

/* every 10 s whatever else was sent (older pad firmware refreshed its link timer only on PING) */
void ping_tick(void)
{
	struct conn *list[CONN_SNAP];
	int i, n;
	if (mono_s() - last_ping < 10)
		return;
	last_ping = mono_s();
	n = conns_snapshot(list);
	for (i = 0; i < n; i++)
		send_to(list[i], "PING");
}

int have_get(struct conn *c, const char *k, const char **v)
{
	int i;
	for (i = 0; i < c->nhave; i++)
		if (!strcmp(c->have[i].k, k)) {
			if (v)
				*v = c->have[i].v;
			return 1;
		}
	return 0;
}

void have_set(struct conn *c, const char *k, const char *v)
{
	int i;
	for (i = 0; i < c->nhave; i++)
		if (!strcmp(c->have[i].k, k))
			break;
	if (i == c->nhave) {
		if (c->nhave == 8)
			return;
		c->nhave++;
	}
	snprintf(c->have[i].k, sizeof c->have[i].k, "%s", k);
	snprintf(c->have[i].v, sizeof c->have[i].v, "%s", v);
}

void padlink_reap(void)
{
	int i;
	for (i = 0; i < ngrave_c; i++) {
		buf_free(&grave_c[i]->rx);
		buf_free(&grave_c[i]->out);
		buf_free(&grave_c[i]->bulk);
		buf_free(&grave_c[i]->wf_s);
		buf_free(&grave_c[i]->wf_p);
		free(grave_c[i]);
	}
	ngrave_c = 0;
	for (i = 0; i < ngrave_p; i++) {
		buf_free(&grave_p[i]->buf);
		free(grave_p[i]);
	}
	ngrave_p = 0;
	video_reap();
}
