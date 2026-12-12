/* lancap-relay: the control socket (RELAY_CTL) to lancap-events */
#include "state.h"
#include "tcp.h"
#include "take.h"
#include "ep.h"
#include "ep_msg.h"
#include "ctl.h"
#include "cctv.h"

static struct sockaddr_un ctl_peer;
static socklen_t ctl_peer_len;

void ctl_event(const char *fmt, ...)
{
	if (rs.ctl_fd < 0 || !ctl_peer_len)
		return;
	char b[256];
	va_list a;
	va_start(a, fmt);
	int n = vsnprintf(b, sizeof b, fmt, a);
	va_end(a);
	if (n > 0)
		sendto(rs.ctl_fd, b, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1, MSG_DONTWAIT, (struct sockaddr *)&ctl_peer, ctl_peer_len);
}

/* lancap-events -> relay (one datagram, one line; the sender's address gets the events):
 *   TAKE <caller ip> <caller port> <id> <hex to the caller> <hex to the wallpad>   take the call over between messages
 *   SEND <caller ip> <caller port> <id> <hex> <fin 0|1>                             more to the caller (after TAKEN)
 *   DROP <caller ip> <caller port>                                                  end it at once (RST)
 * a call the broker is the endpoint of (EP k, see "lobby call endpoint"):
 *   ANSWER <caller ip> <caller port> <id>   a panel answers: "CONNECT" to the station, the wallpad is released
 *   OPEN <caller ip> <caller port> <id>     "OPEN" to the station (ACK k id when it has it)
 *   BYE <caller ip> <caller port>           the panel hung up: endSession, RELEASE COMPLETE, DRQ
 * relay -> lancap-events: TAKEN k | TAKEFAIL k why | ACK k id (the caller acknowledged those bytes) | FIN k (the caller
 * closed) | END k why (the connection is gone) | ERR k why |
 * EP k <number> <caller ip> <own|template> (the broker is this call's endpoint: the caller's number from its SETUP, "-"
 * when it has none; answered with the station's own script or another station's as the template);
 * k = <caller ip>:<caller port>
 * lancap-events -> relay: CCTVPIC <camera ip>\n<the camera's whole answer> (a picture for the wallpad, cctv.c)
 * any sender: STATUS (the scripts, the template, the recent lobby calls; see status_send) */
#define CTL_FAIL(...) do { ctl_event(__VA_ARGS__); return; } while (0)

/* STATUS (any sender, not made the peer): one datagram per line, "STATUS <what> ...", the last "STATUS end":
 *   STATUS script <path> caller=<ip> conf=<n> ok=<0|1> [template]
 *   STATUS template <path> | STATUS template - <why>
 *   STATUS call <seconds ago> <caller ip>:<port> <number|-> <own|template|wallpad> [<why>]   (newest first, up to 8) */
static const struct sockaddr_un *st_to;
static socklen_t st_to_len;
static void status_line(const char *line)
{
	char b[400];
	int n = snprintf(b, sizeof b, "STATUS %s", line);
	if (n > 0)
		sendto(rs.ctl_fd, b, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1, MSG_DONTWAIT, (const struct sockaddr *)st_to, st_to_len);
}
static void status_send(void)
{
	scr_status(status_line);
	ep_status(status_line);
	status_line("end");
}

/* room on the station's side for a panel's answer: CONNECT and the wallpad's first H.245 (if not sent yet) and the
 * "CONNECT" INFORMATION, each with its TPKT header */
static int answer_fits(const struct cx *x, const struct leg *c)
{
	size_t need = x->sc->n[K_W_INFOC] + 4;
	if (!x->connected)
		need += x->sc->n[K_W_CONNECT] + x->sc->n[K_W_TCS] + x->sc->n[K_W_MSD] + 2 * x->sc->n[K_W_FC] + x->sc->n[K_W_MISC] + 6 * 4;
	return c->len + need <= BUFSZ;   /* as ep_put */
}
static struct flow *call_find(const char *ips, int port)
{
	struct in_addr a;
	if (inet_pton(AF_INET, ips, &a) != 1)
		return NULL;
	for (int i = 0; i < MAXFLOW; i++) {
		struct flow *fl = &flows[i];
		if (fl->used && !fl->done && fl->call && fl->cip == a.s_addr && fl->cport == port)
			return fl;
	}
	return NULL;
}

void ctl_read(void)
{
	static char b[140 * 1024];   /* a CCTV picture is one datagram (cctv.c) */
	struct sockaddr_un from;
	socklen_t fl_len = sizeof from;
	ssize_t n = recvfrom(rs.ctl_fd, b, sizeof b - 1, MSG_DONTWAIT, (struct sockaddr *)&from, &fl_len);
	if (n <= 0)
		return;
	b[n] = 0;
	if (n > 8 && !memcmp(b, "CCTVPIC ", 8)) {   /* not a command: the peer stays */
		cctv_picture((const unsigned char *)b, (size_t)n);
		return;
	}
	if (!strncmp(b, "STATUS", 6) && (!b[6] || b[6] == ' ' || b[6] == '\n')) {   /* a query: answered to its sender, */
		if (fl_len > offsetof(struct sockaddr_un, sun_path)) {                   /* which does not become the peer */
			st_to = &from;
			st_to_len = fl_len;
			status_send();
		}
		return;
	}
	/* the peer rule (kept): the sender of the last command gets the events (lancap-events after a restart sends from a
	 * new address). The socket is 0600, so only root can send. A STATUS query does not move the events. */
	if (fl_len > offsetof(struct sockaddr_un, sun_path)) {
		ctl_peer = from;
		ctl_peer_len = fl_len;
	}
	char cmd[8], ips[16], h1[3000], h2[3000];
	int port = 0, id = 0, fin = 0;
	h1[0] = h2[0] = 0;
	if (sscanf(b, "%7s %15s %d", cmd, ips, &port) != 3)
		return;
	char k[32];
	snprintf(k, sizeof k, "%s:%d", ips, port);
	struct flow *fl = call_find(ips, port);
	struct cx *x = fl && fl->cx ? &cxs[fl->cx - 1] : NULL;
	if (!strcmp(cmd, "TAKE")) {
		if (sscanf(b, "%*s %*s %*d %d %2999s %2999s", &id, h1, h2) != 3)
			CTL_FAIL("TAKEFAIL %s bad", k);
		if (x)
			CTL_FAIL("TAKEFAIL %s ep", k);   /* the broker is the endpoint: ANSWER */
		if (!fl || !fl->r_open || !fl->c.syn_acked)
			CTL_FAIL("TAKEFAIL %s nolink", k);
		if (fl->take)
			CTL_FAIL("TAKEFAIL %s already", k);
		size_t cn = unhex(h1, fl->take_c, sizeof fl->take_c), wn = unhex(h2, fl->take_w, sizeof fl->take_w);
		if (cn == (size_t)-1 || wn == (size_t)-1)
			CTL_FAIL("TAKEFAIL %s bad", k);
		fl->take_cn = cn;
		fl->take_wn = wn;
		fl->take_id = id;
		fl->take_info = fl->r.tp.info;
		fl->take = T_PENDING;
		fl->take_until = now() + 1.5;
		take_try(fl);
	} else if (!strcmp(cmd, "SEND")) {
		unsigned char d[1400];
		if (sscanf(b, "%*s %*s %*d %d %2999s %d", &id, h1, &fin) != 3)
			CTL_FAIL("ERR %s bad", k);
		if (!fl || fl->take != T_TAKEN)
			CTL_FAIL("ERR %s notaken", k);
		size_t dn = unhex(h1, d, sizeof d);
		if (dn == (size_t)-1 || fl->c.len + dn > BUFSZ || fl->c.fin_pending)
			CTL_FAIL("ERR %s %s", k, fl->c.fin_pending ? "closed" : "bad");
		memcpy(fl->c.buf + fl->c.len, d, dn);
		fl->c.len += dn;
		if (fin)
			fl->c.fin_pending = 1;
		if (!take_ack_track(fl, id, fin))   /* a FIN counts in the sequence: the id is told when that is acknowledged too */
			ctl_event("ERR %s acks", k);
		output(fl, &fl->c);
	} else if (!strcmp(cmd, "CANCEL")) {   /* lancap-events gave the takeover up: only while it is still waiting */
		if (fl && fl->take == T_PENDING) {
			fl->take = 0;
			ctl_event("CANCELLED %s", k);
			send_ack(fl, &fl->c);
			send_ack(fl, &fl->r);
		} else if ((fl && fl->take == T_TAKEN) || (x && x->answer == A_PAD))
			ctl_event("TAKEN %s", k);   /* too late: lancap-events ends it (DROP or RELEASE) */
	} else if (!strcmp(cmd, "DROP")) {
		if (fl)
			flow_abort(fl, "dropped by lancap-events");
	} else if (!strcmp(cmd, "ANSWER")) {
		if (sscanf(b, "%*s %*s %*d %d", &id) != 1)
			CTL_FAIL("TAKEFAIL %s bad", k);
		if (!x || !x->setup_n)
			CTL_FAIL("TAKEFAIL %s noep", k);
		if (x->answer == A_PAD)
			CTL_FAIL("TAKEN %s", k);
		if (x->answer == A_WALLPAD)
			CTL_FAIL("TAKEFAIL %s wallpad", k);
		if (x->bye || fl->c.fin_rcvd || fl->c.fin_pending)
			CTL_FAIL("TAKEFAIL %s over", k);
		/* the station's side cannot take the answer (it does not read: its buffer is full): nothing is sent, the call
		 * goes on as before (ringing) and lancap-events hears why */
		if (!answer_fits(x, &fl->c))
			CTL_FAIL("TAKEFAIL %s full", k);
		if (!x->connected)
			ep_connect(x);
		if (ep_msg(x, &fl->c, K_W_INFOC, -1) < 0) {   /* not expected after answer_fits: never a half-answered call */
			ctl_event("TAKEFAIL %s over", k);
			flow_abort(fl, "the panel's answer could not be sent to the station");
			return;
		}
		x->answer = A_PAD;
		take_ack_track(fl, id, 0);
		ep_wrel(x);
		rs.media_ip = fl->cip;
		cnt.n_taken++;
		flow_log(fl, "answered on a panel (the wallpad is released)");
		ctl_event("TAKEN %s", k);
		output(fl, &fl->c);
		output(fl, &fl->r);
	} else if (!strcmp(cmd, "OPEN")) {
		if (sscanf(b, "%*s %*s %*d %d", &id) != 1)
			CTL_FAIL("ERR %s bad", k);
		if (!x || x->answer != A_PAD || x->bye)
			CTL_FAIL("ERR %s notaken", k);
		if (ep_msg(x, &fl->c, K_W_INFOO, -1) < 0)   /* not queued: no ACK for an OPEN that never left */
			CTL_FAIL("ERR %s full", k);
		if (!take_ack_track(fl, id, 0))
			ctl_event("ERR %s acks", k);
		output(fl, &fl->c);
	} else if (!strcmp(cmd, "BYE")) {
		if (x && x->answer == A_PAD) {
			ep_bye(x, "the panel hung up");
			output(fl, &fl->c);
			output(fl, &fl->r);
		}
	}
}

/* RELAY_CTL: the datagram socket lancap-events sends to */
void ctl_open(void)
{
	cfg.ctl_path = getenv("RELAY_CTL");
	if (cfg.ctl_path && *cfg.ctl_path) {
		struct sockaddr_un ua = { .sun_family = AF_UNIX };
		if (strlen(cfg.ctl_path) >= sizeof ua.sun_path)
			logm("control socket %s: the path is too long (%zu bytes at most): no control socket", cfg.ctl_path,
			     sizeof ua.sun_path - 1);
		else {
			strcpy(ua.sun_path, cfg.ctl_path);
			unlink(cfg.ctl_path);
			rs.ctl_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
			if (rs.ctl_fd < 0)
				logm("control socket %s: socket: %s", cfg.ctl_path, strerror(errno));
			else {
				mode_t um = umask(077);   /* 0600 from the start: only root may command the relay */
				int r = bind(rs.ctl_fd, (struct sockaddr *)&ua, sizeof ua);
				umask(um);
				if (r < 0 || chmod(cfg.ctl_path, 0600) < 0) {
					logm("control socket %s: %s", cfg.ctl_path, strerror(errno));
					close(rs.ctl_fd);
					rs.ctl_fd = -1;
				}
			}
			/* events go to lancap-events' socket (an abstract name) until it sends from somewhere else */
			ctl_peer.sun_family = AF_UNIX;
			memcpy(ctl_peer.sun_path, "\0lancap-events-relay", 20);
			ctl_peer_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 20);
		}
	}
}
