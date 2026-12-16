/* lancap-relay unit tests (scripts/build-relay.sh unit: every module but main.c, ASan + UBSan, run at once).
 * No network: files and Unix sockets in a temporary directory, the two ports are socket pairs.
 *   unhex: two hex digits per byte, nothing else; tmp_path: refuses a path too long;
 *   state_update: the state file is written again when the wallpad's port moves;
 *   take_try: TAKEFAIL full acknowledges both sides; the control socket: mode 0600, STATUS answered to its sender
 *   without taking the events, ANSWER without room on the station's side: TAKEFAIL full, nothing sent or changed;
 *   tpl.c: q931_text, a template made another station's (address with its port, number in ASCII, 2 bytes per
 *   character and 4-bit digits), and the refusals. */
#include "state.h"
#include "ports.h"
#include "learned.h"
#include "take.h"
#include "ctl.h"
#include "tpl.h"

static int fails, passes;
#define CHECK(c, ...) do { if (c) passes++; else { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static char dir[] = "/tmp/lancap-relay-unit-XXXXXX";

static void t_unhex(void)
{
	unsigned char o[8];
	CHECK(unhex("0aFf", o, sizeof o) == 2 && o[0] == 0x0a && o[1] == 0xff, "unhex 0aFf");
	CHECK(unhex("-", o, sizeof o) == 0, "unhex -");
	CHECK(unhex("", o, sizeof o) == 0, "unhex empty");
	static const char *bad[] = { "a", "abc", "+1", "-1", " 1", "1 ", "0x12", "1g", "g1", "12 34" };
	for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
		CHECK(unhex(bad[i], o, sizeof o) == (size_t)-1, "unhex \"%s\" refused", bad[i]);
	CHECK(unhex("000102", o, 2) == (size_t)-1, "unhex: too long refused");
}

static void t_tmp_path(void)
{
	char out[17];   /* "/run/a.state.tmp" and its NUL */
	CHECK(tmp_path(out, sizeof out, "/run/a.state", "t") == 0 && !strcmp(out, "/run/a.state.tmp"), "tmp_path fits");
	CHECK(tmp_path(out, sizeof out, "/run/ab.state", "t") < 0, "tmp_path: one byte too long refused");
}

static int slurp_has(const char *path, const char *what)
{
	char b[512] = "";
	FILE *f = fopen(path, "r");
	if (!f)
		return 0;
	size_t n = fread(b, 1, sizeof b - 1, f);
	fclose(f);
	b[n] = 0;
	return strstr(b, what) != NULL;
}

static struct port pa = { .name = "lan0" }, pb = { .name = "wan0" };
static int peer_a, peer_b;

static void t_state(void)
{
	char path[128];
	snprintf(path, sizeof path, "%s/relay.state", dir);
	cfg.state_path = path;
	rs.have_wp = 1;
	rs.wp_port = 0;
	state_update();
	CHECK(slurp_has(path, "WALLPAD_IF=lan0\nAPARTMENT_IF=wan0\n"), "state file written: wallpad on lan0");
	rs.wp_port = 1;   /* its MAC arrives on the other port */
	state_update();
	CHECK(slurp_has(path, "WALLPAD_IF=wan0\nAPARTMENT_IF=lan0\n"), "state file written again: wallpad on wan0");
	rs.guard_trip = 1;
	state_update();
	CHECK(access(path, F_OK) < 0, "broker links off: state file removed");
	rs.guard_trip = 0;
	state_update();
	CHECK(slurp_has(path, "WALLPAD_IF=wan0\n"), "on again: written");
	cfg.state_path = NULL;
}

/* the address guard with RELAY_GUARD_WAIT (user 2026-12-16: only a value that lasts 10 minutes counts) */
static void t_guard(void)
{
	rs.have_wp = 1;
	rs.link_fwd = 1;
	rs.wp_port = 0;
	rs.guard_trip = rs.guard_pend = 0;
	cfg.guard_wait = 0;
	guard("the wallpad MAC announces 10.99.1.10 (learned 10.99.0.4)", GUARD_SELF);
	CHECK(rs.guard_trip && !splice_active(), "RELAY_GUARD_WAIT=0: trips at once (as before)");
	rs.guard_trip = 0;
	cfg.guard_wait = 0.3;
	guard("the wallpad MAC announces 10.99.1.10 (learned 10.99.0.4)", GUARD_SELF);
	CHECK(!rs.guard_trip && rs.guard_pend == GUARD_SELF && splice_active(), "another IP of the wallpad MAC: waits, links stay on");
	guard_seen_good();
	CHECK(!rs.guard_pend && !rs.guard_trip, "the learned IP again: the wait ends, nothing changed");
	guard("the wallpad MAC announces 10.99.1.10 (learned 10.99.0.4)", GUARD_SELF);
	usleep(350000);
	guard("the wallpad MAC sends from 10.99.1.10 (learned 10.99.0.4)", GUARD_SELF);
	CHECK(rs.guard_trip && rs.guard_kind == GUARD_SELF && !splice_active(), "still there after RELAY_GUARD_WAIT: tripped");
	CHECK(strstr(rs.guard_why, "10.99.1.10") && strstr(rs.guard_why, "(for "), "reason says what and how long: %s", rs.guard_why);
	guard_seen_good();
	CHECK(rs.guard_trip, "tripped: only a new learned set clears it");
	rs.guard_trip = 0; rs.guard_kind = 0;
	guard("another MAC announces the wallpad address 10.99.0.4", GUARD_OTHER);
	guard_seen_good();
	CHECK(rs.guard_pend == GUARD_OTHER, "another MAC with the wallpad's IP: the wallpad's own frame does not end the wait");
	guard_tick(now() + 0.1);
	CHECK(rs.guard_pend == GUARD_OTHER, "seen 0.1 s ago: still waiting");
	guard_tick(now() + 1);
	CHECK(!rs.guard_pend && !rs.guard_trip, "not seen again for RELAY_GUARD_WAIT: the wait ends");
	guard("the wallpad MAC announces 10.99.1.10 (learned 10.99.0.4)", GUARD_SELF);
	guard("another MAC announces the wallpad address 10.99.0.4", GUARD_OTHER);
	guard_seen_good();
	CHECK(rs.guard_pend == GUARD_OTHER, "both kinds: the stricter one is kept");
	usleep(350000);
	guard("another MAC announces the wallpad address 10.99.0.4", GUARD_OTHER);
	CHECK(rs.guard_trip && rs.guard_kind == GUARD_OTHER, "another MAC that lasted: tripped");
	rs.guard_trip = rs.guard_pend = rs.guard_kind = 0;
	cfg.guard_wait = 0;
	rs.have_wp = 0;
}

static int sock_at(const char *name, int abstract)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	int s = socket(AF_UNIX, SOCK_DGRAM, 0);
	socklen_t l;
	if (abstract) {
		memcpy(a.sun_path, name, strlen(name + 1) + 1);
		l = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(name + 1) + 1);
	} else {
		snprintf(a.sun_path, sizeof a.sun_path, "%s", name);
		l = sizeof a;
	}
	if (s < 0 || bind(s, (struct sockaddr *)&a, l) < 0) {
		if (s >= 0)
			close(s);
		return -1;
	}
	struct timeval tv = { 0, 300000 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	return s;
}

static void to_relay(int s, const char *msg)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s", cfg.ctl_path);
	sendto(s, msg, strlen(msg), 0, (struct sockaddr *)&a, sizeof a);
	ctl_read();
}

static int got(int s, char *b, size_t max)
{
	ssize_t n = recv(s, b, max - 1, 0);
	b[n > 0 ? n : 0] = 0;
	return n > 0;
}

static struct script sc;

static void t_ctl_take(void)
{
	char path[128], cli[128], b[512];
	snprintf(path, sizeof path, "%s/relay.ctl", dir);
	setenv("RELAY_CTL", path, 1);
	ctl_open();
	struct stat st;
	CHECK(rs.ctl_fd >= 0 && stat(path, &st) == 0 && (st.st_mode & 0777) == 0600, "control socket mode 0600 (%o)",
	      rs.ctl_fd >= 0 ? (unsigned)(st.st_mode & 0777) : 0u);
	int ev = sock_at("\0lancap-events-relay", 1);   /* the default peer: lancap-events */
	snprintf(cli, sizeof cli, "%s/cli", dir);
	int c = sock_at(cli, 0);
	CHECK(c >= 0, "client socket");
	/* STATUS: the lines to the sender, the events stay with lancap-events */
	to_relay(c, "STATUS");
	int lines = 0, end = 0;
	while (got(c, b, sizeof b)) {
		lines++;
		CHECK(!strncmp(b, "STATUS ", 7), "status line: %s", b);
		if (!strcmp(b, "STATUS end")) {
			end = 1;
			break;
		}
	}
	CHECK(end && lines >= 2, "STATUS answered (%d lines, ending STATUS end)", lines);
	ctl_event("PING");
	if (ev >= 0)
		CHECK(got(ev, b, sizeof b) && !strcmp(b, "PING"), "events still to lancap-events after STATUS (%s)", b);
	CHECK(!got(c, b, sizeof b), "no events to the STATUS sender");

	/* ANSWER without room on the station's side */
	static struct flow *fl;
	fl = &flows[0];
	fl->used = fl->call = 1;
	inet_pton(AF_INET, "10.0.0.3", &fl->cip);
	fl->cport = 4000;
	fl->r_open = 1;
	fl->c.port = 0;
	fl->r.port = 1;
	fl->cx = 1;
	struct cx *x = &cxs[0];
	x->used = 1;
	x->fl = fl;
	x->sc = &sc;
	x->setup_n = 10;
	snprintf(x->key, sizeof x->key, "10.0.0.3:4000");
	for (int k = 0; k < K_N; k++)
		sc.n[k] = 50;
	fl->c.len = BUFSZ - 7 * 54 + 1;   /* one byte short of CONNECT, H.245 (6 messages) and "CONNECT" */
	size_t before = fl->c.len;
	unsigned long tx0 = pa.tx + pb.tx;
	to_relay(c, "ANSWER 10.0.0.3 4000 5");
	CHECK(got(c, b, sizeof b) && !strcmp(b, "TAKEFAIL 10.0.0.3:4000 full"), "ANSWER, no room: TAKEFAIL full (%s)", b);
	CHECK(fl->c.len == before && !x->connected && x->answer == A_NONE && !fl->done && pa.tx + pb.tx == tx0,
	      "nothing sent, the call goes on (len %zu, connected %d)", fl->c.len, x->connected);
	CHECK(ev < 0 || !got(ev, b, sizeof b), "events now to the commanding socket only");

	/* TAKE when the caller's side has no room: TAKEFAIL full, both sides acknowledged */
	struct flow *f2 = &flows[1];
	f2->used = f2->call = 1;
	inet_pton(AF_INET, "10.0.0.4", &f2->cip);
	f2->cport = 4001;
	f2->r_open = 1;
	f2->c.port = 0;
	f2->r.port = 1;
	f2->c.len = BUFSZ - 5;
	f2->take_cn = 10;
	f2->take = T_PENDING;
	unsigned long ta = pa.tx, tb = pb.tx;
	take_try(f2);
	CHECK(got(c, b, sizeof b) && !strcmp(b, "TAKEFAIL 10.0.0.4:4001 full"), "take_try: TAKEFAIL full (%s)", b);
	CHECK(f2->take == 0 && pa.tx == ta + 1 && pb.tx == tb + 1, "an ACK on both sides (%lu %lu)", pa.tx - ta, pb.tx - tb);
	memset(fl, 0, sizeof *fl);
	memset(f2, 0, sizeof *f2);
	memset(x, 0, sizeof *x);
	close(c);
	if (ev >= 0)
		close(ev);
	unlink(cli);
	close(rs.ctl_fd);
	rs.ctl_fd = -1;
	unlink(path);
}

/* a SETUP as the test scripts have it (tests/call_ep_check.py messages()) */
static size_t setup(unsigned char *o, const char *ip, uint16_t port, const char *num, int extra)
{
	static const char DIG[] = "#*,0123456789";
	unsigned char a[4], u[200];
	size_t n = 0, un = 0, L = strlen(num);
	inet_pton(AF_INET, ip, a);
	memcpy(o, "\x08\x02\x01\x01\x05\x04\x03\x80\x90\xa5\x6c", 11);
	n = 11;
	o[n++] = (unsigned char)(1 + L);
	o[n++] = 0x81;
	memcpy(o + n, num, L);
	n += L;
	u[un++] = 0;
	memcpy(u + un, a, 4);
	un += 4;
	u[un++] = (unsigned char)(port >> 8);
	u[un++] = (unsigned char)port;
	for (int i = 0; i < 16; i++)
		u[un++] = (unsigned char)(0x10 + i);   /* the conference identifier */
	for (size_t i = 0; i < L; i++) {
		u[un++] = 0;
		u[un++] = (unsigned char)num[i];
	}
	u[un++] = 2;
	int v[32], nv = 0;
	v[nv++] = 0xa;   /* the number at a half byte */
	for (size_t i = 0; i < L; i++)
		v[nv++] = (int)(strchr(DIG, num[i]) - DIG);
	if (nv & 1)
		v[nv++] = 15;
	for (int i = 0; i < nv; i += 2)
		u[un++] = (unsigned char)(v[i] << 4 | v[i + 1]);
	u[un++] = 9;
	memcpy(u + un, a, 4);
	un += 4;
	if (extra)
		u[un++] = 1;
	o[n++] = 0x7e;
	o[n++] = (unsigned char)(un >> 8);
	o[n++] = (unsigned char)un;
	memcpy(o + n, u, un);
	return n + un;
}

static void t_tpl(void)
{
	static struct script t;
	static struct cx x;
	unsigned char live[300], m[300];
	char s[24];
	t.n[K_SETUP] = setup(t.m[K_SETUP], "10.99.0.9", 0x1234, "9*19#", 0);
	inet_pton(AF_INET, "10.99.0.9", &t.caller);
	size_t n = setup(live, "10.99.0.3", 0x5678, "9*13#", 0);
	CHECK(q931_text(live, n, 0x6c, s, sizeof s) == 5 && !strcmp(s, "9*13#"), "q931_text: calling party number (%s)", s);
	CHECK(q931_text(live, n, 0x28, s, sizeof s) == 0, "q931_text: no display");
	CHECK(q931_text(live, n, 0x6c, s, 4) == 0, "q931_text: no room: nothing");
	x.sc = &t;
	x.tpl = 1;
	uint32_t cip;
	inet_pton(AF_INET, "10.99.0.3", &cip);
	const char *w = tpl_prepare(&x, live, n, cip);
	CHECK(!w, "tpl_prepare: %s", w ? w : "ok");
	memcpy(m, t.m[K_SETUP], n);
	tpl_apply(&x, m, 0, n);
	CHECK(!memcmp(m, live, n), "the template's SETUP made station 3's: byte for byte");
	/* an ARQ-like payload: the number in 2 bytes per character and in 4-bit digits (aligned) */
	unsigned char arq[] = { 0x27, 0x0a, 0, '9', 0, '*', 0, '1', 0, '9', 0, '#', 0x03, 0xc1, 0x4c, 0x0f };
	unsigned char exp[] = { 0x27, 0x0a, 0, '9', 0, '*', 0, '1', 0, '3', 0, '#', 0x03, 0xc1, 0x46, 0x0f };
	tpl_apply(&x, arq, 0, sizeof arq);
	CHECK(!memcmp(arq, exp, sizeof arq), "ARQ: the number in both forms");
	unsigned char other[] = { 0x01, 0xc1, 0x4c, 0x0f };   /* 4-bit digits alone: not touched (no other form there) */
	tpl_apply(&x, other, 0, sizeof other);
	CHECK(other[2] == 0x4c, "4-bit digits without another form of the number: untouched");
	unsigned char drq[] = { 0x3e, 0x00, 10, 99, 0, 9, 0x12, 0x34, 0xff };
	tpl_apply(&x, drq, 1, sizeof drq);
	CHECK(drq[5] == 3 && drq[6] == 0x56 && drq[7] == 0x78, "the address with its port: this station's");
	/* refusals */
	n = setup(live, "10.99.0.4", 0x5678, "9*14#", 1);
	inet_pton(AF_INET, "10.99.0.4", &cip);
	w = tpl_prepare(&x, live, n, cip);
	CHECK(w && !strcmp(w, "its length"), "another device type: its length (%s)", w ? w : "accepted");
	n = setup(live, "10.99.0.4", 0x5678, "9*14#", 0);
	inet_pton(AF_INET, "10.99.0.5", &cip);   /* it does not have its own address where the template has its */
	w = tpl_prepare(&x, live, n, cip);
	CHECK(w && strstr(w, "address"), "the caller's address not in the template's place: %s", w ? w : "accepted");
	n = setup(live, "10.99.0.4", 0x5678, "9*1##", 0);
	inet_pton(AF_INET, "10.99.0.4", &cip);
	CHECK(!tpl_prepare(&x, live, n, cip), "a number of the same length: accepted");
	live[13] = ' ';   /* a space in the number: not a number for the event line */
	w = tpl_prepare(&x, live, n, cip);
	CHECK(w && strstr(w, "number"), "a number with a space: %s", w ? w : "accepted");
}

int main(void)
{
	if (!mkdtemp(dir)) {
		perror("mkdtemp");
		return 1;
	}
	int sp[2], sq[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sp) < 0 || socketpair(AF_UNIX, SOCK_DGRAM, 0, sq) < 0)
		return 1;
	pa.fd = sp[0];
	peer_a = sp[1];
	pb.fd = sq[0];
	peer_b = sq[1];
	rs.ports[0] = &pa;
	rs.ports[1] = &pb;
	t_unhex();
	t_tmp_path();
	t_state();
	t_guard();
	t_ctl_take();
	t_tpl();
	rmdir(dir);
	printf("%s: %d passed, %d failed\n", fails ? "FAILED" : "ALL PASS", passes, fails);
	return fails != 0;
}
