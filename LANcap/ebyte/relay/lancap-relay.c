/*
 * lancap-relay: user-space L2 relay between the two wired ports (WALLPAD_PROXY.md, way U, user approval 2026-12-08).
 *
 *   lancap-relay IF_A IF_B
 *
 * Every frame that ARRIVES on one port is sent unchanged out of the other, as the kernel bridge br0 did; the board's
 * own frames (lancap-events: elevator poll, intercom relay) are never forwarded (they are outgoing on their port).
 * Like the bridge it does not forward STP, pause and LACP frames (01:80:c2:00:00:00..02). The ports are taken out of
 * br0 only after both sockets are ready; while a port is in a bridge again (lancap-bridge attach), nothing is forwarded
 * (no duplicate frames). On exit (crash, kill, watchdog) systemd runs "lancap-bridge attach": the kernel bridge carries
 * the wallpad's traffic again.
 *
 * Broker links (WALLPAD_PROXY.md §4.7, user 2026-12-08: "the broker answers; the wallpad's answers are handled by the
 * broker"). For the known TCP services the relay does not pass the frames on: it ends the TCP connection on each side
 * itself and copies the bytes between the two connections (the payload is never changed):
 *   - server -> wallpad, ports in RELAY_SPLICE (car alerts 7001, lobby calls 1720): the server's SYN is answered by the
 *     broker AFTER the wallpad accepted the broker's own connection (a wallpad that refuses or is off is seen by the
 *     server as before). From then on the broker acknowledges the server's data, closes, retransmits; the wallpad's
 *     segments (ACK, FIN, RST, data) end at the broker.
 *   - wallpad -> server, RELAY_ELEV_PORT (elevator 7020): the broker accepts the wallpad's connection itself. A status
 *     request (13 bytes, last byte ff) is answered from the newest status reply the server sent (to the broker's poll or
 *     to an earlier request) when it is at most RELAY_ELEV_CACHE seconds old; then nothing goes to the server. Anything
 *     else (calls, unknown requests, no fresh reply) is sent on to the server on the broker's own connection and the
 *     reply comes back the same way. A reply from the cache is followed by the broker's FIN (as a server that answers one
 *     request and closes).
 * Toward the server the broker uses the wallpad's addresses (IP, MAC: as the wallpad's own frames carry them), toward
 * the wallpad the server's. Which port faces the wallpad is where frames from the wallpad's MAC arrive. The wallpad's
 * IP and MAC come from the learned set (RELAY_LEARNED, written by lancap-events from the wallpad's own request); without
 * it, or when the wallpad's port shows another IP for that MAC or that IP from another MAC (address guard), new
 * connections are passed on unchanged as before. RELAY_STATE (a file) exists while the broker links are active.
 * The same initial sequence numbers are used on both sides of a connection (except an elevator connection the broker
 * accepted itself), so a connection survives the relay stopping in the middle (the kernel bridge carries it on).
 *
 * tc filters keep working: egress filters (the elevator poll filter, the intercom relay's filters) apply to the frames
 * this program sends. Ingress filters do NOT stop it (a packet socket sees a frame before ingress tc).
 *
 * systemd: Type=notify, READY=1 when forwarding, WATCHDOG=1 every second. SIGUSR1 logs the counters.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef PACKET_IGNORE_OUTGOING
#define PACKET_IGNORE_OUTGOING 23
#endif

struct port {
	const char *name;
	int fd, ix;
	unsigned long rx, tx, drop, big, ctl, vlan;
};

static volatile sig_atomic_t stop, dump;
static void on_term(int s) { (void)s; stop = 1; }
static void on_usr1(int s) { (void)s; dump = 1; }

static void logm(const char *fmt, ...)
{
	va_list a;
	va_start(a, fmt);
	fputs("lancap-relay: ", stderr);
	vfprintf(stderr, fmt, a);
	fputc('\n', stderr);
	va_end(a);
}

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void notify(const char *msg)
{
	const char *p = getenv("NOTIFY_SOCKET");
	if (!p || (p[0] != '/' && p[0] != '@'))
		return;
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	size_t n = strlen(p);
	if (n >= sizeof a.sun_path)
		return;
	memcpy(a.sun_path, p, n);
	if (a.sun_path[0] == '@')
		a.sun_path[0] = 0;
	int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return;
	sendto(fd, msg, strlen(msg), MSG_NOSIGNAL, (struct sockaddr *)&a, offsetof(struct sockaddr_un, sun_path) + n);
	close(fd);
}

static int bridged(const char *ifn)   /* the port is in a bridge (br0): the kernel forwards, this program must not */
{
	char p[128];
	struct stat st;
	snprintf(p, sizeof p, "/sys/class/net/%s/master", ifn);
	return lstat(p, &st) == 0;
}

static int run_ip_nomaster(const char *ifn)
{
	pid_t pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		execlp("ip", "ip", "link", "set", ifn, "nomaster", (char *)NULL);
		_exit(127);
	}
	int st;
	if (waitpid(pid, &st, 0) < 0)
		return -1;
	return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}

static int open_port(struct port *p)
{
	p->ix = if_nametoindex(p->name);
	if (!p->ix) {
		logm("no interface %s", p->name);
		return -1;
	}
	p->fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(ETH_P_ALL));
	if (p->fd < 0) {
		logm("socket: %s", strerror(errno));
		return -1;
	}
	struct sockaddr_ll sl = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL), .sll_ifindex = p->ix };
	if (bind(p->fd, (struct sockaddr *)&sl, sizeof sl) < 0) {
		logm("bind %s: %s", p->name, strerror(errno));
		return -1;
	}
	struct packet_mreq mr = { .mr_ifindex = p->ix, .mr_type = PACKET_MR_PROMISC };
	int one = 1, buf = 1 << 20;
	if (setsockopt(p->fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mr, sizeof mr) < 0 ||
	    setsockopt(p->fd, SOL_PACKET, PACKET_IGNORE_OUTGOING, &one, sizeof one) < 0 ||
	    setsockopt(p->fd, SOL_PACKET, PACKET_AUXDATA, &one, sizeof one) < 0) {
		logm("socket options on %s: %s", p->name, strerror(errno));
		return -1;
	}
	setsockopt(p->fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
	setsockopt(p->fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);
	return 0;
}

/* Frames that were queued before the ports left the bridge were forwarded by the kernel already: drop them. */
static void drain(struct port *p)
{
	unsigned char b[2048];
	while (recv(p->fd, b, sizeof b, MSG_DONTWAIT) > 0)
		;
}

/* ======================================================================================================== */
/* broker links (TCP ended on both sides, see the top comment)                                              */
/* ======================================================================================================== */

#define MAXFLOW 64
#define BUFSZ 16384          /* bytes held per direction (the window the broker offers) */
#define MSS_MAX 1460
#define RTO0 0.25
#define RTO_MAX 4.0
#define TRIES_MAX 9          /* about 20 s of retransmissions, then both sides get RST */
#define LINGER 5.0           /* a finished connection stays known this long (late retransmissions are answered) */
#define IDLE_MAX 900.0       /* no segment at all for this long: both sides get RST */

static struct port *ports[2];
static int link_fwd = 1;     /* not bridged */
static int wp_port = -1;     /* index of the port that faces the wallpad (frames from its MAC arrive there) */
static int have_wp;          /* learned wallpad address loaded */
static uint32_t wp_ip;       /* network order */
static unsigned char wp_mac[6];
static int guard_trip;       /* the wallpad's port showed another address: no new broker links */
static char guard_why[160];
static const char *learned_path, *state_path;
static time_t learned_mtime;
static int splice_ports[8], n_splice;
static int elev_port;        /* 0: off */
static double elev_cache_sec = 12;
static int state_on = -1;

static struct {
	int valid;
	unsigned char d[15];
	double at;
	unsigned char ttl;
	int df;
} cache;

static unsigned long n_through, n_elev_fwd, n_elev_cached, n_abort, n_full;

struct leg {
	int port;                         /* where the peer is */
	unsigned char dmac[6], smac[6];   /* frames we send: to the peer, as the device we stand in for */
	uint32_t sip, dip;                /* network order */
	uint16_t sport, dport;            /* host order */
	unsigned char ttl;
	int df;
	uint16_t ipid;
	int synsent, syn_acked, synack;   /* we sent SYN (synack: as SYN+ACK); the peer acknowledged it */
	uint32_t iss, snd_una, snd_nxt, bseq;
	uint32_t irs, rcv_nxt;
	int syn_rcvd, fin_rcvd;
	uint32_t peer_win;
	uint16_t mss;
	unsigned char buf[BUFSZ];         /* bytes to send TO this peer; buf[0] has sequence number bseq */
	size_t len;
	int fin_pending, fin_sent, fin_acked;
	uint16_t adv;                     /* the window we offered last */
	double rto_at, rto;
	int tries;
};

enum { M_THROUGH = 1, M_ELEV, M_ELEV_CACHED };

struct flow {
	int used, mode, done, r_open;
	uint32_t cip, rip;
	uint16_t cport, rport;
	struct leg c, r;                  /* c: the side that sent the SYN, r: the other one */
	double last, born, done_at;
};
static struct flow flows[MAXFLOW];

static uint16_t csum16(const void *d, size_t n, uint32_t s)
{
	const unsigned char *p = d;
	for (; n > 1; n -= 2, p += 2)
		s += (uint32_t)(p[0] << 8 | p[1]);
	if (n)
		s += (uint32_t)(p[0] << 8);
	while (s >> 16)
		s = (s & 0xffff) + (s >> 16);
	return (uint16_t)~s;
}

static int seq_lt(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static int seq_le(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }

static void ip_str(uint32_t a, char *o) { inet_ntop(AF_INET, &a, o, 16); }

/* one TCP segment on a leg; returns 0 when sent */
static int tcp_tx(struct leg *l, uint8_t flags, uint32_t seq, uint32_t ack, const unsigned char *d, size_t n, int mss)
{
	unsigned char f[14 + 20 + 24 + MSS_MAX + 4];
	size_t th = mss ? 24 : 20;
	if (n > MSS_MAX)
		n = MSS_MAX;
	memcpy(f, l->dmac, 6);
	memcpy(f + 6, l->smac, 6);
	f[12] = 0x08; f[13] = 0x00;
	unsigned char *ip = f + 14, *t = ip + 20;
	size_t tot = 20 + th + n;
	ip[0] = 0x45; ip[1] = 0;
	ip[2] = tot >> 8; ip[3] = tot & 0xff;
	l->ipid++;
	ip[4] = l->ipid >> 8; ip[5] = l->ipid & 0xff;
	ip[6] = l->df ? 0x40 : 0; ip[7] = 0;
	ip[8] = l->ttl ? l->ttl : 64; ip[9] = 6;
	ip[10] = ip[11] = 0;
	memcpy(ip + 12, &l->sip, 4);
	memcpy(ip + 16, &l->dip, 4);
	uint16_t c = csum16(ip, 20, 0);
	ip[10] = c >> 8; ip[11] = c & 0xff;
	t[0] = l->sport >> 8; t[1] = l->sport & 0xff;
	t[2] = l->dport >> 8; t[3] = l->dport & 0xff;
	t[4] = seq >> 24; t[5] = seq >> 16; t[6] = seq >> 8; t[7] = seq;
	t[8] = ack >> 24; t[9] = ack >> 16; t[10] = ack >> 8; t[11] = ack;
	t[12] = (uint8_t)((th / 4) << 4);
	t[13] = flags;
	t[14] = l->adv >> 8; t[15] = l->adv & 0xff;
	t[16] = t[17] = t[18] = t[19] = 0;
	if (mss) {
		t[20] = 2; t[21] = 4; t[22] = mss >> 8; t[23] = mss & 0xff;
	}
	if (n)
		memcpy(t + th, d, n);
	/* pseudo header sum, then the segment */
	uint32_t s = 0;
	const unsigned char *a = ip + 12;
	for (int i = 0; i < 8; i += 2)
		s += (uint32_t)(a[i] << 8 | a[i + 1]);
	s += 6 + (uint32_t)(th + n);
	c = csum16(t, th + n, s);
	t[16] = c >> 8; t[17] = c & 0xff;
	size_t len = 14 + tot;
	if (len < 60) {
		memset(f + len, 0, 60 - len);
		len = 60;
	}
	struct port *p = ports[l->port];
	if (send(p->fd, f, len, MSG_DONTWAIT) < 0) {
		p->drop++;
		return -1;
	}
	p->tx++;
	return 0;
}

#define F_FIN 0x01
#define F_SYN 0x02
#define F_RST 0x04
#define F_PSH 0x08
#define F_ACK 0x10

static struct leg *other(struct flow *fl, struct leg *l) { return l == &fl->c ? &fl->r : &fl->c; }

static uint16_t window_for(struct flow *fl, struct leg *l)   /* what this peer may still send: room in the other leg's buffer */
{
	struct leg *o = other(fl, l);
	size_t room = BUFSZ - o->len;
	return room > 65535 ? 65535 : (uint16_t)room;
}

static void send_ack(struct flow *fl, struct leg *l)
{
	l->adv = window_for(fl, l);
	tcp_tx(l, F_ACK, l->snd_nxt, l->rcv_nxt, NULL, 0, 0);
}

static void arm(struct leg *l)
{
	if (l->snd_una != l->snd_nxt) {
		if (l->rto_at == 0) {
			l->rto = RTO0;
			l->rto_at = now() + l->rto;
		}
	} else {
		l->rto_at = 0;
		l->tries = 0;
	}
}

static void send_syn(struct flow *fl, struct leg *l)
{
	l->adv = window_for(fl, l);
	if (l->synack)
		tcp_tx(l, F_SYN | F_ACK, l->iss, l->rcv_nxt, NULL, 0, MSS_MAX);
	else
		tcp_tx(l, F_SYN, l->iss, 0, NULL, 0, MSS_MAX);
}

static void open_leg(struct flow *fl, struct leg *l, uint32_t iss, int synack)
{
	l->iss = iss;
	l->snd_una = iss;
	l->snd_nxt = iss + 1;
	l->bseq = iss + 1;
	l->synsent = 1;
	l->synack = synack;
	send_syn(fl, l);
	arm(l);
}

/* data, then FIN, as far as the peer's window allows */
static void output(struct flow *fl, struct leg *l)
{
	if (!l->syn_acked)
		return;
	for (;;) {
		uint32_t off = l->snd_nxt - l->bseq;
		if (off >= l->len)
			break;
		uint32_t win_end = l->snd_una + (l->peer_win ? l->peer_win : 1);
		if (!seq_lt(l->snd_nxt, win_end))
			break;
		size_t n = l->len - off;
		size_t mss = l->mss ? l->mss : 536;
		if (n > mss)
			n = mss;
		uint32_t room = win_end - l->snd_nxt;
		if (n > room)
			n = room;
		l->adv = window_for(fl, l);
		if (tcp_tx(l, F_ACK | F_PSH, l->snd_nxt, l->rcv_nxt, l->buf + off, n, 0) < 0)
			break;
		l->snd_nxt += (uint32_t)n;
	}
	if (l->fin_pending && !l->fin_sent && l->snd_nxt - l->bseq == l->len) {
		l->adv = window_for(fl, l);
		tcp_tx(l, F_FIN | F_ACK, l->snd_nxt, l->rcv_nxt, NULL, 0, 0);
		l->snd_nxt++;
		l->fin_sent = 1;
	}
	arm(l);
}

static void rst_leg(struct leg *l)
{
	if (l->synsent && l->syn_rcvd)
		tcp_tx(l, F_RST | F_ACK, l->snd_nxt, l->rcv_nxt, NULL, 0, 0);
	else if (l->syn_rcvd)   /* the peer's SYN was not answered yet: refuse it */
		tcp_tx(l, F_RST | F_ACK, 0, l->rcv_nxt, NULL, 0, 0);
}

static const char *mode_name(int m) { return m == M_THROUGH ? "through" : m == M_ELEV ? "elevator" : "elevator (cached)"; }

static void flow_log(struct flow *fl, const char *what)
{
	char a[16], b[16];
	ip_str(fl->cip, a);
	ip_str(fl->rip, b);
	logm("link %s:%u > %s:%u (%s): %s", a, fl->cport, b, fl->rport, mode_name(fl->mode), what);
}

static void flow_finish(struct flow *fl)
{
	if (!fl->done) {
		fl->done = 1;
		fl->done_at = now();
		fl->c.rto_at = fl->r.rto_at = 0;
	}
}

static void flow_abort(struct flow *fl, const char *why)
{
	if (fl->done)
		return;
	rst_leg(&fl->c);
	if (fl->r_open)
		rst_leg(&fl->r);
	n_abort++;
	flow_log(fl, why);
	flow_finish(fl);
}

static int leg_closed(struct leg *l) { return l->fin_rcvd && l->fin_sent && l->fin_acked; }

static void check_done(struct flow *fl)
{
	if (fl->done)
		return;
	if (leg_closed(&fl->c) && (!fl->r_open || leg_closed(&fl->r)))
		flow_finish(fl);
}

static void elev_decide(struct flow *fl);

/* a segment from the peer of leg l */
static void on_seg(struct flow *fl, struct leg *l, uint8_t flags, uint32_t seq, uint32_t ack, uint16_t win,
                   const unsigned char *d, size_t n, int mss)
{
	struct leg *o = other(fl, l);
	fl->last = now();
	if (fl->done) {   /* late retransmissions: acknowledge, nothing else */
		if ((flags & (F_FIN | F_RST)) == F_FIN || n)
			send_ack(fl, l);
		return;
	}
	if (flags & F_RST) {
		if (!l->syn_rcvd || (seq_le(l->rcv_nxt, seq) && seq_lt(seq, l->rcv_nxt + 65536))) {
			if (l == &fl->r || fl->r_open)
				rst_leg(o);
			flow_log(fl, l == &fl->c ? "RST from the connecting side" : "RST from the other side");
			flow_finish(fl);
		}
		return;
	}
	if (flags & F_SYN) {
		if (!(flags & F_ACK)) {   /* the connecting side again: our SYN+ACK went missing */
			if (l == &fl->c && l->synsent)
				send_syn(fl, l);
			return;
		}
		/* SYN+ACK: the answer to our SYN */
		if (!l->synsent || l->synack || ack != l->iss + 1)
			return;
		if (!l->syn_rcvd) {
			l->syn_rcvd = 1;
			l->irs = seq;
			l->rcv_nxt = seq + 1;
			l->mss = mss ? (uint16_t)(mss < MSS_MAX ? mss : MSS_MAX) : 536;
		}
		l->peer_win = win;
		if (!l->syn_acked) {
			l->syn_acked = 1;
			l->snd_una = ack;
		}
		arm(l);
		send_ack(fl, l);
		if (fl->mode == M_THROUGH && l == &fl->r && !fl->c.synsent)   /* the wallpad accepted: now the server */
			open_leg(fl, &fl->c, seq, 1);   /* the same initial sequence number on both sides */
		output(fl, l);
		return;
	}
	if (!(flags & F_ACK))
		return;
	/* acknowledgement */
	if (l->synsent && seq_lt(l->snd_una, ack) && seq_le(ack, l->snd_nxt)) {
		if (!l->syn_acked)
			l->syn_acked = 1;
		if (seq_lt(l->bseq, ack)) {
			uint32_t k = ack - l->bseq;
			if (k > l->len)
				k = (uint32_t)l->len;
			if (k) {
				memmove(l->buf, l->buf + k, l->len - k);
				l->len -= k;
				l->bseq += k;
			}
		}
		if (l->fin_sent && ack == l->snd_nxt)
			l->fin_acked = 1;
		l->snd_una = ack;
		l->rto_at = 0;
		l->tries = 0;
		arm(l);
		/* room again in this leg's buffer: the other peer may send more */
		if (o->syn_rcvd && o->adv < BUFSZ / 2 && window_for(fl, o) >= BUFSZ / 2)
			send_ack(fl, o);
	}
	if (l->syn_acked)
		l->peer_win = win;
	if (!l->syn_rcvd)
		return;
	int need_ack = 0;
	if (n) {
		need_ack = 1;
		uint32_t skip = l->rcv_nxt - seq;   /* bytes we have already */
		if (seq_le(seq, l->rcv_nxt) && skip < n) {
			size_t take = n - skip, room = BUFSZ - o->len;
			if (take > room) {
				take = room;
				n_full++;
			}
			memcpy(o->buf + o->len, d + skip, take);
			o->len += take;
			l->rcv_nxt += (uint32_t)take;
			if (take < n - skip)
				flags &= (uint8_t)~F_FIN;   /* its FIN comes after bytes we did not take */
		}
	}
	if ((flags & F_FIN) && seq + (uint32_t)n == l->rcv_nxt && !l->fin_rcvd) {
		l->fin_rcvd = 1;
		l->rcv_nxt++;
		need_ack = 1;
		if (fl->mode == M_ELEV_CACHED)
			fl->c.fin_pending = 1;     /* the broker answered as the server: it closes too */
		else
			o->fin_pending = 1;
	} else if ((flags & F_FIN) && l->fin_rcvd)
		need_ack = 1;
	if (need_ack)
		send_ack(fl, l);
	if (fl->mode == M_ELEV && !fl->r_open && l == &fl->c)
		elev_decide(fl);
	if (fl->mode != M_ELEV_CACHED && (fl->mode != M_ELEV || fl->r_open))
		output(fl, o);
	output(fl, l);
	check_done(fl);
}

/* elevator: the wallpad's request is in fl->r.buf; answer it from the cache, or open the connection to the server */
static void elev_decide(struct flow *fl)
{
	struct leg *c = &fl->c, *r = &fl->r;
	if (r->len < 13 && !c->fin_rcvd && now() - fl->born < 1.0)
		return;   /* the request is not complete yet */
	const unsigned char *q = r->buf;
	if (r->len == 13 && q[0] == 0x2f && q[12] == 0xff && cache.valid && now() - cache.at <= elev_cache_sec) {
		fl->mode = M_ELEV_CACHED;
		r->len = 0;
		memcpy(c->buf + c->len, cache.d, 15);
		c->len += 15;
		c->fin_pending = 1;   /* one request, one reply, then the server closes: FIN right after the reply */
		r->fin_pending = 0;
		n_elev_cached++;
		output(fl, c);
		return;
	}
	fl->r_open = 1;
	n_elev_fwd++;
	open_leg(fl, r, c->irs, 0);   /* as the wallpad, with its own initial sequence number */
}

static void leg_hdr(struct leg *l, int port, const unsigned char *dmac, const unsigned char *smac, uint32_t sip, uint32_t dip,
                    uint16_t sport, uint16_t dport, unsigned char ttl, int df, uint16_t ipid)
{
	l->port = port;
	memcpy(l->dmac, dmac, 6);
	memcpy(l->smac, smac, 6);
	l->sip = sip; l->dip = dip;
	l->sport = sport; l->dport = dport;
	l->ttl = ttl; l->df = df; l->ipid = ipid;
}

static struct flow *flow_find(uint32_t sip, uint16_t sp, uint32_t dip, uint16_t dpt, struct leg **lp)
{
	for (int i = 0; i < MAXFLOW; i++) {
		struct flow *fl = &flows[i];
		if (!fl->used)
			continue;
		if (fl->cip == sip && fl->cport == sp && fl->rip == dip && fl->rport == dpt) {
			*lp = &fl->c;
			return fl;
		}
		if (fl->rip == sip && fl->rport == sp && fl->cip == dip && fl->cport == dpt) {
			*lp = &fl->r;
			return fl;
		}
	}
	return NULL;
}

static struct flow *flow_new(void)
{
	struct flow *best = NULL;
	for (int i = 0; i < MAXFLOW; i++)
		if (!flows[i].used)
			return &flows[i];
	for (int i = 0; i < MAXFLOW; i++)   /* full: the oldest finished one, else the longest idle */
		if (flows[i].done && (!best || flows[i].done_at < best->done_at))
			best = &flows[i];
	if (!best)
		for (int i = 0; i < MAXFLOW; i++)
			if (!best || flows[i].last < best->last)
				best = &flows[i];
	if (!best->done)
		flow_abort(best, "dropped: too many connections");
	return best;
}

static int is_splice_port(int p)
{
	for (int i = 0; i < n_splice; i++)
		if (splice_ports[i] == p)
			return 1;
	return 0;
}

static int splice_active(void) { return link_fwd && have_wp && wp_port >= 0 && !guard_trip; }

static void state_update(void)
{
	int on = splice_active();
	if (on == state_on || !state_path)
		return;
	state_on = on;
	if (on) {
		char tmp[256];
		snprintf(tmp, sizeof tmp, "%s.tmp", state_path);
		FILE *f = fopen(tmp, "w");
		if (f) {
			fprintf(f, "WALLPAD_IF=%s\nAPARTMENT_IF=%s\nSPLICE=", ports[wp_port]->name, ports[!wp_port]->name);
			for (int i = 0; i < n_splice; i++)
				fprintf(f, "%s%d", i ? " " : "", splice_ports[i]);
			fprintf(f, "\nELEV_PORT=%d\nELEV_CACHE=%g\n", elev_port, elev_cache_sec);
			fclose(f);
			rename(tmp, state_path);
		}
		logm("broker links on: wallpad port %s", ports[wp_port]->name);
	} else {
		unlink(state_path);
		logm("broker links off (%s)", !link_fwd ? "bridged" : !have_wp ? "wallpad address not learned" :
		     wp_port < 0 ? "wallpad port not seen yet" : guard_why);
	}
}

static void load_learned(int force)
{
	struct stat st;
	if (!learned_path)
		return;
	if (stat(learned_path, &st) < 0) {
		if (have_wp)
			logm("learned set %s gone: broker links off", learned_path);
		have_wp = 0;
		learned_mtime = 0;
		return;
	}
	if (!force && st.st_mtime == learned_mtime)
		return;
	learned_mtime = st.st_mtime;
	FILE *f = fopen(learned_path, "r");
	if (!f)
		return;
	char line[256], ip[64] = "", mac[64] = "";
	while (fgets(line, sizeof line, f)) {
		if (!strncmp(line, "WP_IP=", 6))
			sscanf(line + 6, "%63s", ip);
		else if (!strncmp(line, "WP_MAC=", 7))
			sscanf(line + 7, "%63s", mac);
	}
	fclose(f);
	unsigned int m[6];
	struct in_addr a;
	if (inet_pton(AF_INET, ip, &a) != 1 ||
	    sscanf(mac, "%2x:%2x:%2x:%2x:%2x:%2x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6) {
		logm("learned set %s: no wallpad IP/MAC", learned_path);
		have_wp = 0;
		return;
	}
	unsigned char nm[6];
	for (int i = 0; i < 6; i++)
		nm[i] = (unsigned char)m[i];
	if (!have_wp || wp_ip != a.s_addr || memcmp(wp_mac, nm, 6)) {
		wp_ip = a.s_addr;
		memcpy(wp_mac, nm, 6);
		have_wp = 1;
		wp_port = -1;
		logm("wallpad %s %s (learned set)", ip, mac);
	}
	if (guard_trip) {
		guard_trip = 0;
		logm("address guard reset (learned set changed)");
	}
}

static void guard(const char *why)
{
	if (guard_trip)
		return;
	guard_trip = 1;
	snprintf(guard_why, sizeof guard_why, "address guard: %s", why);
	logm("%s; new connections are passed on unchanged until the learned set changes", guard_why);
}

/* every frame that arrived on port pi (no VLAN tag); returns 1 when the broker took it (not to be forwarded) */
static int broker_frame(int pi, const unsigned char *f, size_t len)
{
	if (!have_wp || len < 14)
		return 0;
	int from_wp = !memcmp(f + 6, wp_mac, 6);
	uint16_t et = (uint16_t)(f[12] << 8 | f[13]);
	if (from_wp && wp_port != pi) {
		if (wp_port >= 0) {
			logm("the wallpad MAC now arrives on %s: connections dropped", ports[pi]->name);
			for (int i = 0; i < MAXFLOW; i++)
				if (flows[i].used && !flows[i].done)
					flow_finish(&flows[i]);
		}
		wp_port = pi;
	}
	/* address guard: on the wallpad's port, the learned MAC with another IP, or the learned IP from another MAC */
	if (pi == wp_port && !guard_trip) {
		char a[16], b[16], why[120];
		if (et == 0x0806 && len >= 42) {
			uint32_t spa;
			memcpy(&spa, f + 28, 4);
			if (!memcmp(f + 22, wp_mac, 6) && spa && spa != wp_ip) {
				ip_str(spa, a); ip_str(wp_ip, b);
				snprintf(why, sizeof why, "the wallpad MAC announces %s (learned %s)", a, b);
				guard(why);
			} else if (spa == wp_ip && memcmp(f + 22, wp_mac, 6)) {
				ip_str(spa, a);
				snprintf(why, sizeof why, "another MAC announces the wallpad address %s", a);
				guard(why);
			}
		} else if (et == 0x0800 && len >= 34) {
			uint32_t sip;
			memcpy(&sip, f + 26, 4);
			if (from_wp && sip && sip != wp_ip) {
				ip_str(sip, a); ip_str(wp_ip, b);
				snprintf(why, sizeof why, "the wallpad MAC sends from %s (learned %s)", a, b);
				guard(why);
			} else if (!from_wp && sip == wp_ip) {
				ip_str(sip, a);
				snprintf(why, sizeof why, "another MAC sends from the wallpad address %s", a);
				guard(why);
			}
		}
	}
	if (et != 0x0800 || len < 14 + 40)
		return 0;
	const unsigned char *ip = f + 14;
	if ((ip[0] >> 4) != 4 || ip[9] != 6)
		return 0;
	size_t ihl = (size_t)(ip[0] & 15) * 4, tot = (size_t)(ip[2] << 8 | ip[3]);
	if (ihl < 20 || tot > len - 14 || tot < ihl + 20 || (ip[6] & 0x3f) || ip[7])   /* fragments: not ours */
		return 0;
	const unsigned char *t = ip + ihl;
	size_t thl = (size_t)(t[12] >> 4) * 4;
	if (thl < 20 || tot < ihl + thl)
		return 0;
	uint32_t sip, dip;
	memcpy(&sip, ip + 12, 4);
	memcpy(&dip, ip + 16, 4);
	uint16_t sp = (uint16_t)(t[0] << 8 | t[1]), dpt = (uint16_t)(t[2] << 8 | t[3]);
	uint32_t seq = (uint32_t)t[4] << 24 | (uint32_t)t[5] << 16 | (uint32_t)t[6] << 8 | t[7];
	uint32_t ack = (uint32_t)t[8] << 24 | (uint32_t)t[9] << 16 | (uint32_t)t[10] << 8 | t[11];
	uint8_t flags = t[13];
	uint16_t win = (uint16_t)(t[14] << 8 | t[15]);
	const unsigned char *d = t + thl;
	size_t n = tot - ihl - thl;
	int mss = 0;
	for (size_t o = 20; o + 1 < thl;) {
		uint8_t k = t[o];
		if (k == 0)
			break;
		if (k == 1) { o++; continue; }
		uint8_t kl = t[o + 1];
		if (kl < 2 || o + kl > thl)
			break;
		if (k == 2 && kl == 4)
			mss = t[o + 2] << 8 | t[o + 3];
		o += kl;
	}
	/* the newest elevator status reply from the server, to the broker's poll or to a request passed on */
	if (elev_port && pi != wp_port && wp_port >= 0 && sp == elev_port && dip == wp_ip && n == 15 && d[9] == 0x03) {
		memcpy(cache.d, d, 15);
		cache.at = now();
		cache.ttl = ip[8];
		cache.df = (ip[6] & 0x40) != 0;
		cache.valid = 1;
	}
	struct leg *l;
	struct flow *fl = flow_find(sip, sp, dip, dpt, &l);
	if (fl && fl->done && (flags & (F_SYN | F_ACK | F_RST)) == F_SYN && l == &fl->c && seq != fl->c.irs) {
		fl->used = 0;   /* the same addresses and ports again: a new connection */
		fl = NULL;
	}
	if (fl) {
		if (l->port != pi)   /* the same addresses on the wrong port: not this connection's peer */
			return 0;
		on_seg(fl, l, flags, seq, ack, win, d, n, mss);
		return 1;
	}
	if ((flags & (F_SYN | F_ACK | F_RST)) != F_SYN || !splice_active())
		return 0;
	int mode = 0;
	if (pi == wp_port && from_wp && sip == wp_ip && elev_port && dpt == elev_port)
		mode = M_ELEV;
	else if (pi != wp_port && dip == wp_ip && !memcmp(f, wp_mac, 6) && is_splice_port(dpt))
		mode = M_THROUGH;
	if (!mode)
		return 0;
	fl = flow_new();
	memset(fl, 0, sizeof *fl);
	fl->used = 1;
	fl->mode = mode;
	fl->cip = sip; fl->cport = sp; fl->rip = dip; fl->rport = dpt;
	fl->born = fl->last = now();
	int other_port = !pi;
	uint16_t id = (uint16_t)(ip[4] << 8 | ip[5]);
	/* toward the connecting side: as the other end (its addresses as the connecting side used them) */
	leg_hdr(&fl->c, pi, f + 6, f, dip, sip, dpt, sp, mode == M_ELEV ? (cache.valid ? cache.ttl : 64) : 64,
	        mode == M_ELEV ? (cache.valid ? cache.df : 1) : 1, (uint16_t)rand());
	fl->c.syn_rcvd = 1;
	fl->c.irs = seq;
	fl->c.rcv_nxt = seq + 1;
	fl->c.peer_win = win;
	fl->c.mss = mss ? (uint16_t)(mss < MSS_MAX ? mss : MSS_MAX) : 536;
	/* toward the other side: as the connecting side (its own frame's addresses) */
	leg_hdr(&fl->r, other_port, f, f + 6, sip, dip, sp, dpt, ip[8], (ip[6] & 0x40) != 0, id);
	if (mode == M_THROUGH) {
		fl->r_open = 1;
		n_through++;
		open_leg(fl, &fl->r, seq, 0);   /* the connecting side's own initial sequence number */
	} else {
		uint32_t iss;
		unsigned char rb[4];
		FILE *u = fopen("/dev/urandom", "rb");
		if (!u || fread(rb, 1, 4, u) != 4)
			iss = (uint32_t)rand() * 2654435761u;
		else
			iss = (uint32_t)rb[0] << 24 | (uint32_t)rb[1] << 16 | (uint32_t)rb[2] << 8 | rb[3];
		if (u)
			fclose(u);
		open_leg(fl, &fl->c, iss, 1);
	}
	return 1;
}

static void broker_tick(void)
{
	double t = now();
	for (int i = 0; i < MAXFLOW; i++) {
		struct flow *fl = &flows[i];
		if (!fl->used)
			continue;
		if (fl->done) {
			if (t - fl->done_at > LINGER)
				fl->used = 0;
			continue;
		}
		if (t - fl->last > IDLE_MAX) {
			flow_abort(fl, "idle too long");
			continue;
		}
		if (fl->mode == M_ELEV && !fl->r_open)
			elev_decide(fl);
		for (struct leg *l = &fl->c; l; l = l == &fl->c ? &fl->r : NULL) {
			if (!l->synsent || !l->rto_at || t < l->rto_at)
				continue;
			if (++l->tries > TRIES_MAX) {
				flow_abort(fl, l == &fl->c ? "no answer from the connecting side" : "no answer from the other side");
				break;
			}
			l->rto = l->rto * 2 > RTO_MAX ? RTO_MAX : l->rto * 2;
			l->rto_at = t + l->rto;
			if (!l->syn_acked) {
				send_syn(fl, l);
				continue;
			}
			/* go back to the first unacknowledged byte */
			l->snd_nxt = l->snd_una;
			if (seq_lt(l->snd_nxt, l->bseq))
				l->snd_nxt = l->bseq;
			l->fin_sent = 0;   /* sent again by output() after the data */
			output(fl, l);
		}
		check_done(fl);
	}
}

static void parse_ports(const char *s)
{
	n_splice = 0;
	while (s && *s && n_splice < 8) {
		char *e;
		long v = strtol(s, &e, 10);
		if (e == s) {
			s++;
			continue;
		}
		if (v > 0 && v < 65536)
			splice_ports[n_splice++] = (int)v;
		s = e;
	}
}

/* ======================================================================================================== */

static void stats(struct port *a, struct port *b)
{
	logm("%s -> %s: %lu frames (%lu not sent, %lu too big, %lu link-local kept, %lu vlan); %s -> %s: %lu frames (%lu not sent, %lu too big, %lu link-local kept, %lu vlan)",
	     a->name, b->name, a->rx, a->drop, a->big, a->ctl, a->vlan, b->name, a->name, b->rx, b->drop, b->big, b->ctl, b->vlan);
	int open = 0;
	for (int i = 0; i < MAXFLOW; i++)
		open += flows[i].used && !flows[i].done;
	logm("broker links %s: %lu car/call connections, elevator %lu answered from the cache + %lu passed to the server, %lu aborted, %lu buffer full, %d open; cache %s",
	     splice_active() ? "on" : "off", n_through, n_elev_cached, n_elev_fwd, n_abort, n_full, open,
	     cache.valid ? "set" : "empty");
}

/* one frame from port pi to the other one; returns 0, or -1 when the receive failed for good */
static int pass(int pi, int forward)
{
	struct port *p = ports[pi], *q = ports[!pi];
	unsigned char buf[65536 + 4];
	union { struct cmsghdr c; char b[CMSG_SPACE(sizeof(struct tpacket_auxdata))]; } cb;
	struct iovec iov = { .iov_base = buf + 4, .iov_len = 65536 };   /* 4 bytes room for a VLAN tag */
	struct sockaddr_ll from;
	struct msghdr m = { .msg_name = &from, .msg_namelen = sizeof from, .msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = &cb, .msg_controllen = sizeof cb };
	ssize_t n = recvmsg(p->fd, &m, MSG_DONTWAIT | MSG_TRUNC);
	if (n < 0)
		return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? 0 : -1;
	if (from.sll_pkttype == PACKET_OUTGOING)
		return 0;
	p->rx++;
	if (!forward)
		return 0;
	unsigned char *f = buf + 4;
	size_t len = (size_t)n;
	if (len > 65536 || len < 14) {
		p->big++;
		return 0;
	}
	/* STP, pause, LACP: never forwarded (kernel bridge rule, group_fwd_mask 0xfff8) */
	static const unsigned char ll[5] = { 0x01, 0x80, 0xc2, 0x00, 0x00 };
	if (!memcmp(f, ll, 5) && f[5] <= 2) {
		p->ctl++;
		return 0;
	}
	/* a VLAN tag the driver took off: put it back */
	int tagged = 0;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
		if (c->cmsg_level != SOL_PACKET || c->cmsg_type != PACKET_AUXDATA)
			continue;
		struct tpacket_auxdata *ax = (struct tpacket_auxdata *)CMSG_DATA(c);
		if (ax->tp_status & TP_STATUS_VLAN_VALID) {
			unsigned short tpid = (ax->tp_status & TP_STATUS_VLAN_TPID_VALID) ? ax->tp_vlan_tpid : ETH_P_8021Q;
			memmove(buf, f, 12);
			f = buf;
			f[12] = tpid >> 8; f[13] = tpid & 0xff;
			f[14] = ax->tp_vlan_tci >> 8; f[15] = ax->tp_vlan_tci & 0xff;
			len += 4;
			p->vlan++;
			tagged = 1;
		}
	}
	if (!tagged && broker_frame(pi, f, len))
		return 0;
	if (send(q->fd, f, len, MSG_DONTWAIT) < 0) {
		if (errno == EMSGSIZE)
			p->big++;
		else
			p->drop++;
	} else
		q->tx++;
	return 0;
}

int main(int argc, char **argv)
{
	if (argc != 3 || !strcmp(argv[1], argv[2])) {
		fprintf(stderr, "usage: lancap-relay IF_A IF_B\n"
		        "  env RELAY_LEARNED (learned set: WP_IP, WP_MAC), RELAY_STATE (file while broker links are on),\n"
		        "      RELAY_SPLICE (\"7001 1720\": server -> wallpad ports), RELAY_ELEV_PORT (7020, 0 = off),\n"
		        "      RELAY_ELEV_CACHE (seconds a status reply answers the wallpad, 0 = never)\n");
		return 2;
	}
	setvbuf(stderr, NULL, _IOLBF, 0);
	srand((unsigned)time(NULL) ^ (unsigned)getpid());
	struct port a = { .name = argv[1], .fd = -1 }, b = { .name = argv[2], .fd = -1 };
	ports[0] = &a;
	ports[1] = &b;
	learned_path = getenv("RELAY_LEARNED");
	state_path = getenv("RELAY_STATE");
	parse_ports(getenv("RELAY_SPLICE"));
	elev_port = getenv("RELAY_ELEV_PORT") ? atoi(getenv("RELAY_ELEV_PORT")) : 0;
	if (elev_port < 0 || elev_port > 65535)
		elev_port = 0;
	if (getenv("RELAY_ELEV_CACHE"))
		elev_cache_sec = atof(getenv("RELAY_ELEV_CACHE"));
	if (state_path)
		unlink(state_path);
	struct sigaction sa = { .sa_handler = on_term };
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sa.sa_handler = on_usr1;
	sigaction(SIGUSR1, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	if (open_port(&a) || open_port(&b))
		return 1;
	/* both sockets read from now on: take the ports out of the bridge (the kernel stops forwarding) */
	for (int i = 0; i < 2; i++)
		if (bridged(ports[i]->name) && run_ip_nomaster(ports[i]->name)) {
			logm("could not take %s out of the bridge", ports[i]->name);
			return 1;
		}
	drain(&a);
	drain(&b);
	logm("forwarding %s <-> %s (the kernel bridge no longer does)", a.name, b.name);
	if (learned_path && (n_splice || elev_port)) {
		char ps[64] = "";
		for (int i = 0; i < n_splice; i++)
			snprintf(ps + strlen(ps), sizeof ps - strlen(ps), "%s%d", i ? " " : "", splice_ports[i]);
		logm("broker links: server -> wallpad ports [%s], elevator port %d (cache %gs), learned set %s", ps, elev_port,
		     elev_cache_sec, learned_path);
		load_learned(1);
	} else
		learned_path = NULL;   /* no broker links: plain relay */
	notify("READY=1\nSTATUS=forwarding");
	double tick = now(), check = tick, ltick = tick;
	struct pollfd pf[2] = { { .fd = a.fd, .events = POLLIN }, { .fd = b.fd, .events = POLLIN } };
	while (!stop) {
		int r = poll(pf, 2, 50);
		if (r < 0 && errno != EINTR) {
			logm("poll: %s", strerror(errno));
			return 1;
		}
		if (r > 0) {
			for (int i = 0; i < 2; i++)
				for (int k = 0; k < 64 && (pf[i].revents & POLLIN); k++) {
					if (pass(i, link_fwd) < 0) {
						logm("receive on %s: %s", ports[i]->name, strerror(errno));
						return 1;
					}
					struct pollfd t = { .fd = pf[i].fd, .events = POLLIN };
					if (poll(&t, 1, 0) <= 0)
						break;
				}
			if ((pf[0].revents | pf[1].revents) & (POLLERR | POLLNVAL)) {
				logm("socket error (interface gone?)");
				return 1;
			}
		}
		if (dump) {
			dump = 0;
			stats(&a, &b);
		}
		double t = now();
		if (learned_path)
			broker_tick();
		if (t - check >= 0.1) {   /* a port put back into the bridge: stop at once (no frame twice) */
			check = t;
			int br = bridged(a.name) || bridged(b.name);
			if (br && link_fwd) {
				logm("a port is in a bridge again: not forwarding (the kernel does)");
				for (int i = 0; i < MAXFLOW; i++)   /* the kernel carries them now (same sequence numbers) */
					flows[i].used = 0;
			} else if (!br && !link_fwd)
				logm("no port in a bridge: forwarding again");
			link_fwd = !br;
			if (learned_path)
				state_update();
		}
		if (learned_path && t - ltick >= 5) {
			ltick = t;
			load_learned(0);
		}
		if (t - tick >= 1) {
			tick = t;
			notify("WATCHDOG=1");
		}
	}
	stats(&a, &b);
	if (state_path)
		unlink(state_path);
	logm("stopped");
	return 0;
}
