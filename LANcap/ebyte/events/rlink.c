/* Calls on the broker link: when lancap-relay carries the call port (its state file names CALL_PORT and CTL), the
 * takeover, the bytes to the caller, acknowledgements and resending are its job, asked for on its control socket.
 * Its events come to the abstract unix socket "\0lancap-events-relay". */
#include "rlink.h"
#include "door.h"
#include "ev.h"
#include "irelay.h"
#include "itpl.h"
#include "padlink.h"
#include "ctl.h"
#include "video.h"
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

int LINKS_MAYBE;
static char links_file[512], lk_ctl[256];
static int links_v, lk_sock = -1;
static long links_t = NEVER, lk_t = NEVER;
static uint64_t lk_id;
static struct { char ck[32], num[24], cip[16], kind[12]; long t; } lk_ep[32];
/* STATUS (lancap-ctl status): the relay's answer lines, asked from the events socket (the relay answers the asker only
 * and does not move its events) */
static struct buf st_lines;
static int st_asked, st_done;
static double st_at;
static int nlk_ep;

void rlink_init(void)
{
	snprintf(links_file, sizeof links_file, "%s", cfg_or("RELAY_STATE", "/run/lancap-relay.state"));
	LINKS_MAYBE = !strcmp(cfg_or("WIRE_RELAY", "0"), "1") && !strcmp(cfg_or("BROKER_LINKS", "1"), "1");
}

int links_on(void)
{
	struct stat st;
	if (!LINKS_MAYBE)
		return 0;
	if (mono_s() != links_t) {
		links_v = stat(links_file, &st) == 0;
		links_t = mono_s();
	}
	return links_v;
}

struct st_ctx {
	char ctl[256], port[32];
	int has_ctl, has_port;
};

static int state_line(char *l, void *ctx)   /* ^([A-Z_]+)=(.*)$ */
{
	struct st_ctx *c = ctx;
	char *e = strchr(l, '=');
	if (!e || e == l)
		return 0;
	for (char *p = l; p < e; p++)
		if (!((*p >= 'A' && *p <= 'Z') || *p == '_'))
			return 0;
	*e = 0;
	if (!strcmp(l, "CTL") && strlen(e + 1) < sizeof c->ctl) {
		snprintf(c->ctl, sizeof c->ctl, "%s", e + 1);
		c->has_ctl = 1;
	} else if (!strcmp(l, "CALL_PORT") && strlen(e + 1) < sizeof c->port) {
		snprintf(c->port, sizeof c->port, "%s", e + 1);
		c->has_port = 1;
	}
	return 0;
}

static int path_ok(const char *s)   /* ^/[\w./-]+$ */
{
	if (s[0] != '/' || !s[1])
		return 0;
	for (s++; *s; s++)
		if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || *s == '_' || *s == '.' ||
		      *s == '/' || *s == '-'))
			return 0;
	return 1;
}

const char *call_links(void)
{
	if (!links_on())
		return "";
	if (mono_s() != lk_t) {
		struct st_ctx c;
		char hp[16];
		lk_t = mono_s();
		lk_ctl[0] = 0;
		memset(&c, 0, sizeof c);
		snprintf(hp, sizeof hp, "%d", H323_PORT);
		if (read_lines(links_file, state_line, &c) == 0 && c.has_port && !strcmp(c.port, hp) && c.has_ctl && path_ok(c.ctl))
			snprintf(lk_ctl, sizeof lk_ctl, "%s", c.ctl);
	}
	return lk_ctl;
}

int lk_fd(void) { return lk_sock; }
uint64_t lk_next_id(void) { return ++lk_id; }

int lk_open(void)   /* the socket the relay's events come to (its name is the relay's default address for them) */
{
	struct sockaddr_un a;
	if (lk_sock >= 0)
		return 1;
	lk_sock = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (lk_sock < 0) {
		logmsg("relay: control socket: %s", strerror(errno));
		return 0;
	}
	memset(&a, 0, sizeof a);
	a.sun_family = AF_UNIX;
	memcpy(a.sun_path, "\0lancap-events-relay", 20);
	if (bind(lk_sock, (struct sockaddr *)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 20)) < 0) {
		logmsg("relay: control socket bind: %s", strerror(errno));
		close(lk_sock);
		lk_sock = -1;
		return 0;
	}
	/* an abstract name has no file permissions: every datagram carries its sender's uid and only our own uid (root,
	 * as lancap-relay) is read; any other local program could forge EP/END/TAKEN (security pass 2026-12-11) */
	int one = 1;
	setsockopt(lk_sock, SOL_SOCKET, SO_PASSCRED, &one, sizeof one);
	return 1;
}

int lk_send(const char *line)
{
	const char *ctl = RL && RL->links[0] ? RL->links : lk_ctl;
	struct sockaddr_un a;
	if (!ctl[0] || !lk_open())
		return 0;
	memset(&a, 0, sizeof a);
	a.sun_family = AF_UNIX;
	snprintf(a.sun_path, sizeof a.sun_path, "%s", ctl);
	if (sendto(lk_sock, line, strlen(line), MSG_DONTWAIT, (struct sockaddr *)&a, sizeof a) >= 0)
		return 1;
	logmsg("relay: to lancap-relay (%s): %s", ctl, strerror(errno));
	return 0;
}

int lk_send_bin(const void *d, size_t n)
{
	const char *ctl = RL && RL->links[0] ? RL->links : lk_ctl;
	struct sockaddr_un a;
	if (!ctl[0] || !lk_open())
		return 0;
	memset(&a, 0, sizeof a);
	a.sun_family = AF_UNIX;
	snprintf(a.sun_path, sizeof a.sun_path, "%s", ctl);
	if (sendto(lk_sock, d, n, MSG_DONTWAIT, (struct sockaddr *)&a, sizeof a) >= 0)
		return 1;
	static long logged = NEVER;
	if (mono_s() - logged >= 60) {
		logged = mono_s();
		logmsg("relay: picture to lancap-relay (%s): %s", ctl, strerror(errno));
	}
	return 0;
}

/* STATUS to the relay (lancap-ctl status): 1 = asked (or an answer is on its way), 0 = no relay to ask */
int lk_status_ask(void)
{
	if (!*call_links())
		return 0;
	if (st_asked && !st_done && mono_f() - st_at < 1)
		return 1;
	buf_clear(&st_lines);
	st_done = 0;
	st_at = mono_f();
	st_asked = lk_send("STATUS");
	return st_asked;
}

int lk_status_done(void) { return st_asked && st_done; }

void lk_status_text(struct buf *o)   /* what the relay answered, as status lines */
{
	char *s = buf_cstr(&st_lines), *save = NULL;
	if (!st_asked) {
		return;
	}
	if (!st_done && !st_lines.len) {
		buf_adds(o, "relay status: no answer from lancap-relay\n");
		return;
	}
	for (char *l = strtok_r(s, "\n", &save); l; l = strtok_r(NULL, "\n", &save))
		buf_addf(o, "relay status: %s\n", l);
	if (!st_done)
		buf_adds(o, "relay status: (incomplete)\n");
	buf_clear(&st_lines);
	st_asked = 0;
}

/* the EP line of a call: number, caller address, own|template ("" = not an endpoint call) */
const char *lk_ep_kind(const char *ck)
{
	for (int i = 0; i < nlk_ep; i++)
		if (!strcmp(lk_ep[i].ck, ck))
			return lk_ep[i].kind;
	return "";
}

int lk_ep_has(const char *ck)
{
	int i;
	for (i = 0; i < nlk_ep; i++)
		if (!strcmp(lk_ep[i].ck, ck))
			return 1;
	return 0;
}

static int lk_ep_take(const char *ck)   /* delete; was it there */
{
	int i;
	for (i = 0; i < nlk_ep; i++)
		if (!strcmp(lk_ep[i].ck, ck)) {
			lk_ep[i] = lk_ep[--nlk_ep];
			return 1;
		}
	return 0;
}

static int lkcb_take(const char *id, struct ack_cb *out)
{
	int i;
	char *e;
	unsigned long long v;
	if (!RL || !id[0])
		return 0;
	v = strtoull(id, &e, 10);
	if (*e)
		return 0;
	for (i = 0; i < RL->nlkcb; i++)
		if (RL->lkcb[i].id == v) {
			char chk[32];
			snprintf(chk, sizeof chk, "%llu", v);
			if (strcmp(chk, id))   /* the key must be the same string */
				return 0;
			*out = RL->lkcb[i].cb;
			RL->lkcb[i] = RL->lkcb[--RL->nlkcb];
			return 1;
		}
	return 0;
}

void lk_read(void)   /* events from the relay */
{
	char m[513];
	static int foreign_logged;
	for (;;) {
		union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(struct ucred))]; } cb;
		struct iovec iov = { m, 512 };
		struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cb.b, .msg_controllen = sizeof cb.b };
		ssize_t n = recvmsg(lk_sock, &mh, MSG_DONTWAIT);
		if (n <= 0)
			break;
		m[n] = 0;
		const struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
		struct ucred uc = { 0, (uid_t)-1, (gid_t)-1 };
		if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS && c->cmsg_len >= CMSG_LEN(sizeof uc))
			memcpy(&uc, CMSG_DATA(c), sizeof uc);
		if (uc.uid != geteuid()) {
			if (!foreign_logged++)
				logmsg("relay: control datagram from uid %d dropped (only lancap-relay's uid is read)", (int)uc.uid);
			continue;
		}
		if (!strncmp(m, "STATUS", 6) && (m[6] == ' ' || !m[6] || m[6] == '\n')) {   /* the answer to our STATUS */
			char *e = m + n;
			while (e > m && (e[-1] == '\n' || e[-1] == '\r'))
				*--e = 0;
			const char *r = m[6] ? m + 7 : "";
			if (!strcmp(r, "end")) {
				st_done = 1;
				ctl_relay_status_done();
			} else if (st_asked && !st_done && st_lines.len < 4096) {
				buf_addf(&st_lines, "%s\n", r);
			}
			continue;
		}
		char *w[8], *save = NULL;
		int nw = 0;
		for (char *p = strtok_r(m, " \t\n\r\f\v", &save); p && nw < 8; p = strtok_r(NULL, " \t\n\r\f\v", &save))
			w[nw++] = p;
		if (nw < 2)
			continue;
		const char *ev = w[0], *k = w[1], *a0 = nw > 2 ? w[2] : NULL;
		char why[160];
		if (!strcmp(ev, "EP")) {   /* the broker answers this call as the wallpad (the wallpad is its client) */
			int i;
			long now = mono_s();
			for (i = 0; i < nlk_ep;)
				if (now - lk_ep[i].t > 900)
					lk_ep[i] = lk_ep[--nlk_ep];
				else
					i++;
			for (i = 0; i < nlk_ep; i++)
				if (!strcmp(lk_ep[i].ck, k))
					break;
			if (i == nlk_ep && nlk_ep < 32)
				nlk_ep++;
			/* EP k <number|-> <caller ip> <own|template> (INTERCOM_RELAY.md §12.3; older relays send only k) */
			const char *num = nw > 2 ? w[2] : "-", *cip = nw > 3 ? w[3] : "-", *kind = nw > 4 ? w[4] : "-";
			if (i < 32) {
				snprintf(lk_ep[i].ck, sizeof lk_ep[i].ck, "%s", k);
				snprintf(lk_ep[i].num, sizeof lk_ep[i].num, "%s", num);
				snprintf(lk_ep[i].cip, sizeof lk_ep[i].cip, "%s", cip);
				snprintf(lk_ep[i].kind, sizeof lk_ep[i].kind, "%s", kind);
				lk_ep[i].t = now;
			}
			if (nw > 4)
				logmsg("relay: the broker is the endpoint of the call from %s (number %s, %s)", k, num,
				       !strcmp(kind, "own") ? "its own script" : !strcmp(kind, "template") ? "through a template" : kind);
			else
				logmsg("relay: the broker is the endpoint of the call from %s", k);
			continue;
		}
		int ep = !strcmp(ev, "END") ? lk_ep_take(k) : 0;
		char mk[64] = "";
		if (RL)
			snprintf(mk, sizeof mk, "%s:%d", RL->cip, RL->cport);
		int mine = RL && RL->links[0] && !strcmp(k, mk);
		if (!mine && ep) {   /* an endpoint call no panel has: its end is the call's end */
			snprintf(why, sizeof why, "the call ended (%s)", a0 ? a0 : "?");
			if (DOOR.on && !strcmp(DOOR.ck, k))
				door_end(k, why);
			if (RL && !strcmp(RL->ck, k) && RL->state == RL_WATCH)
				relay_cleanup();
			continue;
		}
		if (!mine) {   /* a call this program no longer follows: end it, never leave it taken */
			if (!strcmp(ev, "TAKEN")) {
				char l[80], ip[64];
				logmsg("relay: the broker took a call that is no longer followed (%s): dropped", k);
				snprintf(ip, sizeof ip, "%s", k);
				char *c = strchr(ip, ':'), *pt = "";
				if (c) {
					*c = 0;
					pt = c + 1;
					char *c2 = strchr(pt, ':');
					if (c2)
						*c2 = 0;
				}
				snprintf(l, sizeof l, "DROP %s %s", ip, pt);
				lk_send(l);
			}
			continue;
		}
		char l[96];
		if (!strcmp(ev, "TAKEN")) {
			if (RL->state == RL_TAKING) {
				lk_taken();
			} else {
				logmsg("relay: the broker took a call that was given up meanwhile: dropped");
				snprintf(l, sizeof l, "DROP %s %d", RL->cip, RL->cport);
				lk_send(l);
				if (DOOR.on && !strcmp(DOOR.ck, RL->ck)) {
					char ck[32];
					snprintf(ck, sizeof ck, "%s", RL->ck);
					door_end(ck, "given up");
				}
			}
		} else if (!strcmp(ev, "TAKEFAIL")) {
			const char *y = a0 ? a0 : "?";
			RL->take_sent = 0;   /* nothing pending in the relay any more */
			if (RL->state == RL_TAKING) {
				snprintf(why, sizeof why, "the broker could not take the call (%s)", y);
				relay_cancel(!strcmp(y, "over")	     ? "FAIL|over"
					     : !strcmp(y, "wallpad") ? "LOST|wallpad"
					     : !strcmp(y, "full")    ? "FAIL|full"   /* no room on the station's side: it keeps ringing */
								     : "FAIL|busy",
					     why);
			}
		} else if (!strcmp(ev, "CANCELLED")) {
			RL->take_sent = 0;
		} else if (!strcmp(ev, "ACK")) {
			struct ack_cb cb;
			if (lkcb_take(a0 ? a0 : "", &cb))
				relay_run_cb(&cb);
		} else if (!strcmp(ev, "END")) {
			logmsg("relay: the call's broker link ended (%s)", a0 ? a0 : "?");
			if (RL->state == RL_RELAY || ep) {
				struct conn *p = conn_by_id(RL->panel);
				if (RL->state == RL_RELAY && !RL->ok && p && !RL->over_sent)
					relay_res(p, "RES|ANSWER|FAIL|over", "the call connection ended");
				if (RL->state == RL_RELAY && !RL->ok)
					RL->over_sent = 1;   /* door_end below must not say it again */
				if (RL && DOOR.on && !strcmp(DOOR.ck, RL->ck)) {
					char ck[32];
					snprintf(ck, sizeof ck, "%s", RL->ck);
					door_end(ck, "the call connection ended");
				}
			}
			if (RL && RL->state == RL_TAKING)   /* the pad that asked gets its answer */
				relay_cancel("FAIL|over", "the call connection ended");
			if (RL && RL->state != RL_WATCH)
				relay_cleanup();
		} else if (!strcmp(ev, "ERR")) {
			logmsg("relay: lancap-relay refused a command (%s)", a0 ? a0 : "?");
		}
	}
}

void lk_taken(void)   /* the relay sent the caller our CONNECT and the wallpad the caller's RELEASE */
{
	if (!RL || RL->state != RL_TAKING)
		return;
	RL->state = RL_RELAY;
	RL->has_fwall = 1;
	RL->fwall = real_f();   /* the wallpad's RTP after this does not reach the caller (the relay holds it back) */
	logmsg("relay: the broker took the call over");
	char ck[32], peer[48];
	snprintf(ck, sizeof ck, "%s", RL->ck);
	snprintf(peer, sizeof peer, "%s", RL->panel_peer);
	door_state(ck, "talk", "panel", conn_by_id(RL->panel));
	video_end_others(peer, "Eanswered on another panel");
}

void lk_go(void)   /* ask the relay for the takeover (between messages, it waits up to 1.5 s) */
{
	capture_drain();
	if (!(RL && RL->state == RL_TAKING && !RL->take_sent))
		return;
	struct h323c *hc = h323_conn(RL->ck);
	uint64_t id = lk_next_id();
	RL->lkcb = realloc(RL->lkcb, sizeof *RL->lkcb * (size_t)(RL->nlkcb + 1));
	if (!RL->lkcb)
		abort();
	RL->lkcb[RL->nlkcb].id = id;
	memset(&RL->lkcb[RL->nlkcb].cb, 0, sizeof RL->lkcb[0].cb);
	RL->lkcb[RL->nlkcb].cb.kind = CB_ANSWER;
	RL->nlkcb++;
	RL->take_sent = 1;
	RL->until = mono_f() + 3;
	logmsg("relay: asking the broker to %s", RL->ep ? "answer the call" : "take the call over");
	struct buf l = { 0 };
	if (RL->ep) {
		buf_addf(&l, "ANSWER %s %d %llu", RL->cip, RL->cport, (unsigned long long)id);
	} else {
		int tl, rl, rml;
		unsigned char *t = tpkt(RL->msg, RL->msglen, &tl);
		unsigned char *rm = release_msg("RELC", hc, &rml);
		unsigned char *r = tpkt(rm, rml, &rl);
		char *th = malloc((size_t)tl * 2 + 1), *rh = malloc((size_t)rl * 2 + 1);
		if (!th || !rh)
			abort();
		hex_enc(t, (size_t)tl, th);
		hex_enc(r, (size_t)rl, rh);
		buf_addf(&l, "TAKE %s %d %llu %s %s", RL->cip, RL->cport, (unsigned long long)id, th, rh);
		free(t);
		free(rm);
		free(r);
		free(th);
		free(rh);
	}
	if (!lk_send(buf_cstr(&l)))
		relay_cancel("FAIL|busy", "lancap-relay did not get the request");
	buf_free(&l);
}
