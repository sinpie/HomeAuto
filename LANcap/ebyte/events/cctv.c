/* Complex CCTV (user request 2026-12-12: "패드에 CCTV 기능", the channel check at start and about hourly, only live
 * channels shown, nothing stored on LANcap; "기본은 relay, 2개 이상(기존 월패드 포함)에서 열면 LANcap에서 읽어온 화면을
 * relay", and LANcap answers the wallpad too when it reads the pictures itself).
 *
 * What the wallpad does (seen 2026-12-12): while its CCTV screen is open it asks one camera server (one per channel,
 * CCTV_HOSTS in channel order) for one JPEG every 0.6 s, a new TCP connection each time:
 *   GET /cgi-bin/fwcamimg.cgi?FwModId=0&PortId=0&FwCgiVer=0x0001 HTTP /1.1   (sic, no headers)
 *   -> HTTP/1.1 200 OK, Server: GoAhead-Webs, Content-Length, Content-Type:image/jpeg; about 20 kB
 * Of four channels one answered; the others did not answer the SYN.
 *
 * LANcap asks the same, as the wallpad, on the page connection (pages.c, its guards: SERVER_PAGES=1, the port roles,
 * the wallpad's proven address, the reply filter, never during a lobby call):
 *   - the channel check: each channel once, 20 s after start, then every CCTV_PROBE_MIN (60) minutes;
 *     live = a 200 answer with a JPEG. A channel being watched that fails 3 times in a row is not live any more.
 *   - while a pad watches a channel: one picture at a time, at most every CCTV_PERIOD_MS (600 ms), whatever the number
 *     of pads watching it. Each picture also goes to lancap-relay (CCTVPIC), which answers the wallpad's own requests
 *     for that channel with it while LANcap is reading (one request stream to the server); with no pad watching, the
 *     wallpad's requests go through to the server unchanged.
 * Pictures are kept in memory only (the newest per channel, for a pad that starts watching), never written anywhere.
 *
 * Pad lines (pad link): CCTV|S|<flags> after CAPS and when a flag changes, flags one character per channel in order:
 *   1 live, 0 no answer, - not checked yet. No line when CCTV is off (CCTV_HOSTS empty).
 * Video link records: pad -> C<ch> (watch channel 1-4, again at least every 60 s while watching; C0 stop);
 *   -> pad J<ch>|<JPEG bytes> (a picture), Q<ch>|<why> (watching ended: off, gone (not live), call, timeout (no C in
 *   CCTV_VIEW_SEC), busy). */
#include "cctv.h"
#include "ev.h"
#include "irelay.h"
#include "padlink.h"
#include "pages.h"
#include "pkt.h"
#include "pparse.h"
#include "rlink.h"
#include "video.h"
#include <linux/sockios.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <stdlib.h>
#include <string.h>

#define NCH 4
#define NVIEW 8
#define PIC_MAX (64 * 1024)   /* a pad's video record holds at most 70000 bytes (P4); real pictures are about 20 kB */

static int on, nch, probe_min, period_ms, view_sec;
static int nextc;              /* the next channel to check */
static double blocked_since;   /* a pad watches but no request can go (kill switch, guards): since when */
static char host[NCH][16];
static char flag[NCH + 1] = "----";
static int fails[NCH];
static double next_probe, last_req[NCH];
static int pending[NCH], probing = -1;
static unsigned char *pic[NCH];
static size_t picn[NCH];
static double pic_at[NCH];
static long pics, fetch_fail, relayed, behind;
static const char REQ[] = "GET /cgi-bin/fwcamimg.cgi?FwModId=0&PortId=0&FwCgiVer=0x0001 HTTP /1.1\r\n\r\n";

static struct view {
	struct vconn *v;
	int ch;        /* 1..NCH, 0 = free */
	double at;     /* its last C */
} V[NVIEW];

int cctv_host_index(const char *ip)
{
	for (int i = 0; i < nch; i++)
		if (!strcmp(host[i], ip))
			return i;
	return -1;
}

void cctv_init(void)
{
	const char *s = cfg("CCTV_HOSTS");
	nch = 0;
	if (s) {
		char b[200];
		snprintf(b, sizeof b, "%s", s);
		char *save = NULL;
		for (char *p = strtok_r(b, " ,", &save); p && nch < NCH; p = strtok_r(NULL, " ,", &save)) {
			unsigned char a[4];
			if (ip_parse(p, a))
				snprintf(host[nch++], sizeof host[0], "%s", p);
		}
	}
	on = nch > 0 && strcmp(cfg_or("CCTV", "1"), "0") != 0 && pages_on();
	if (nch > 0 && !pages_on())
		logmsg("cctv off: it needs SERVER_PAGES=1 (the page connection)");
	probe_min = cfg_int("CCTV_PROBE_MIN", 60, 1);
	period_ms = cfg_int("CCTV_PERIOD_MS", 600, 300);
	view_sec = cfg_int("CCTV_VIEW_SEC", 120, 30);
	flag[nch] = 0;
	next_probe = mono_f() + 20;
	if (on)
		logmsg("cctv ON: %d channel(s); checked 20 s after start and every %d min", nch, probe_min);
}

static void flags_line(char *l, size_t n) { snprintf(l, n, "CCTV|S|%s", flag); }

void cctv_hello(struct conn *c)
{
	char l[32];
	if (!on)
		return;
	flags_line(l, sizeof l);
	send_to(c, l);
}

static void vend(struct view *w, const char *why)
{
	/* the slot is cleared first: the send may drop the pad, and its drop clears the slots of that link (review
	 * 2026-12-12: the log used w->v after a send that had dropped it) */
	struct vconn *v = w->v;
	int ch = w->ch;
	char r[24], peer[48];
	w->ch = 0;
	w->v = NULL;
	snprintf(peer, sizeof peer, "%s", v->peer);
	int n = snprintf(r, sizeof r, "Q%d|%s", ch, why);
	video_send(v, (const unsigned char *)r, (size_t)n, 0, 0);
	logmsg("cctv: channel %d to %s ended (%s)", ch, peer, why);
}

static void set_flag(int i, char f)
{
	if (flag[i] == f)
		return;
	flag[i] = f;
	char l[32];
	flags_line(l, sizeof l);
	struct conn *list[CONN_SNAP];
	int n = conns_snapshot(list);
	for (int k = 0; k < n; k++)
		send_to(list[k], l);
	logmsg("event %s -> %d panel(s)", l, n);
	if (f != '1')
		for (int k = 0; k < NVIEW; k++)
			if (V[k].ch == i + 1)
				vend(&V[k], "gone");
}

static int jpeg(const unsigned char *b, size_t n) { return n >= 4 && b[0] == 0xff && b[1] == 0xd8; }

/* a pad that has not taken the last picture yet (in our queue or the socket's) gets no new one: it sees the newest,
 * never a backlog (2026-12-12: the pads showed pictures seconds apart; the general limit of 256 KB was ~12 pictures) */
static int pad_behind(struct vconn *v)
{
	int unsent = 0;
	if (ioctl(v->fd, SIOCOUTQ, &unsent) < 0)
		unsent = 0;
	return video_queued(v) + (size_t)unsent > 24 * 1024;
}

static void send_pic(struct vconn *v, int i)
{
	if (pad_behind(v)) {
		behind++;
		return;
	}
	unsigned char *r = malloc(picn[i] + 8);
	if (!r)
		abort();
	int h = snprintf((char *)r, 8, "J%d|", i + 1);
	memcpy(r + h, pic[i], picn[i]);
	video_send(v, r, (size_t)h + picn[i], 1, 1);
	free(r);
}

static void to_viewers(int i)
{
	for (int k = 0; k < NVIEW; k++)
		if (V[k].ch == i + 1)
			send_pic(V[k].v, i);
}

static void to_relay(int i, const unsigned char *raw, size_t rawn)
{
	if (!*call_links() || rawn > PIC_MAX + 512)
		return;
	unsigned char *m = malloc(rawn + 32);
	if (!m)
		abort();
	int h = snprintf((char *)m, 32, "CCTVPIC %s\n", host[i]);
	memcpy(m + h, raw, rawn);
	if (lk_send_bin(m, (size_t)h + rawn))
		relayed++;
	free(m);
}

static void got(int ok, const char *why, int status, const unsigned char *raw, size_t rawn, const unsigned char *body,
                size_t bodyn, int tag)
{
	int i = tag & 0xff, probe = tag >> 8;
	pending[i] = 0;
	if (probe) {
		probing = -1;
		int recheck = !(ok && status == 200 && jpeg(body, bodyn)) && flag[i] == '1' && fails[i] < 2;
		if (recheck)   /* a live channel failed its check: the same one again in a minute (3 failures take it off) */
			next_probe = mono_f() + 60;
		else if (!(!ok && (!strcmp(why, "off") || !strcmp(why, "busy")))) {   /* answered (or not): the next channel */
			nextc = (i + 1) % nch;
			if (!nextc)
				next_probe = mono_f() + probe_min * 60.0;
		}
	}
	if (ok && status == 200 && jpeg(body, bodyn) && bodyn > PIC_MAX) {   /* the camera answers, the picture is too big */
		fails[i] = 0;
		set_flag(i, '1');
		static long logged = NEVER;
		if (mono_s() - logged >= 60) {
			logged = mono_s();
			logmsg("cctv: channel %d picture of %zu bytes skipped (more than %d)", i + 1, bodyn, PIC_MAX);
		}
		return;
	}
	int good = ok && status == 200 && jpeg(body, bodyn);
	if (!good) {
		/* off/busy: LANcap could not ask (a call, the guards): says nothing about the camera */
		if (!ok && (!strcmp(why, "off") || !strcmp(why, "busy"))) {
			if (probe)
				next_probe = mono_f() + 60;   /* the same channel again in a minute */
			return;
		}
		fetch_fail++;
		if (++fails[i] >= 3 || (probe && flag[i] != '1')) {   /* a live channel goes after 3 failures, also checked */
			if (flag[i] != '0')
				logmsg("cctv: channel %d does not answer (%s%s%d)", i + 1, ok ? "" : why, ok ? "answer " : " ", ok ? status : 0);
			set_flag(i, '0');
		}
		return;
	}
	fails[i] = 0;
	set_flag(i, '1');
	unsigned char *p = realloc(pic[i], bodyn);
	if (!p)
		abort();
	memcpy(p, body, bodyn);
	pic[i] = p;
	picn[i] = bodyn;
	pic_at[i] = mono_f();
	pics++;
	if (probe)
		return;
	to_viewers(i);
	to_relay(i, raw, rawn);
}

static int watched(int i)
{
	for (int k = 0; k < NVIEW; k++)
		if (V[k].ch == i + 1)
			return 1;
	return 0;
}

void cctv_tick(void)
{
	if (!on)
		return;
	double t = mono_f();
	for (int k = 0; k < NVIEW; k++)
		if (V[k].ch && t - V[k].at > view_sec)
			vend(&V[k], "timeout");
	if (relay_busy()) {   /* a lobby call goes first */
		for (int k = 0; k < NVIEW; k++)
			if (V[k].ch)
				vend(&V[k], "call");
	}
	int watching = 0;
	for (int i = 0; i < nch; i++)
		if (flag[i] == '1' && watched(i))
			watching = 1;
	const char *bl = "", *code = "";
	if (watching || (probing < 0 && t >= next_probe))   /* only when something would go (it checks files, the filter) */
		bl = pages_raw_blocked(&code);
	if (probing < 0 && t >= next_probe && !*bl) {   /* the channel check, one channel at a time */
		int i = nextc;
		if (pic[i] && t - pic_at[i] < 10) {   /* being watched and answering: that is the check */
			nextc = (i + 1) % nch;
			if (!nextc)
				next_probe = t + probe_min * 60.0;
		} else if (!pending[i] && pages_raw(host[i], REQ, 4, got, 1 << 8 | i)) {
			pending[i] = 1;
			probing = i;
			last_req[i] = t;
		}
	}
	int any = 0;
	for (int i = 0; i < nch; i++)
		if (flag[i] == '1' && watched(i)) {
			any = 1;
			if (*bl || pending[i] || (t - last_req[i]) * 1000 < period_ms)
				continue;
			last_req[i] = t;   /* also when the queue is full: tried again a period later */
			if (pages_raw(host[i], REQ, 3, got, i))
				pending[i] = 1;
		}
	/* no request can go: the pads are told after a while, not left waiting. "busy" (the elevator poll or a call holds the
	 * connection) passes by itself: only an off that lasts (kill switch, guards) ends the watching */
	if (any && *bl && !strcmp(code, "off")) {
		if (!blocked_since)
			blocked_since = t;
		else if (t - blocked_since > 5) {
			logmsg("cctv: no request can go (%s): watching ended", bl);
			for (int k = 0; k < NVIEW; k++)
				if (V[k].ch)
					vend(&V[k], "off");
		}
	} else {
		blocked_since = 0;
	}
	if (any)
		pages_kick();   /* a request just queued goes out now, not at the next housekeeping */
}

int cctv_wait_ms(void)
{
	int best = -1;
	double t = mono_f();
	if (!on)
		return -1;
	int pw = pages_raw_wait_ms();   /* a request queued, waiting for its moment */
	if (pw >= 0)
		best = pw;
	int w = 0;
	for (int i = 0; i < nch; i++)
		if (flag[i] == '1' && watched(i))
			w = 1;
	if (!w || *pages_raw_blocked(NULL))
		return best;
	for (int i = 0; i < nch; i++)
		if (flag[i] == '1' && watched(i) && !pending[i]) {
			double ms = period_ms - (t - last_req[i]) * 1000;
			int w = ms < 0 ? 0 : (int)ms + 1;
			if (best < 0 || w < best)
				best = w;
		}
	return best;
}

void cctv_viewer(struct vconn *v, const unsigned char *pt, int n)   /* C<ch> */
{
	int ch = n >= 2 && pt[1] >= '0' && pt[1] <= '9' ? pt[1] - '0' : -1;
	struct view *w = NULL, *fr = NULL;
	for (int k = 0; k < NVIEW; k++) {
		if (V[k].ch && V[k].v == v)
			w = &V[k];
		else if (!V[k].ch && !fr)
			fr = &V[k];
	}
	if (ch == 0) {
		if (w)
			vend(w, "stop");
		return;
	}
	char r[24];
	const char *why = !on ? "off" : ch < 1 || ch > nch ? "gone" : flag[ch - 1] != '1' ? "gone" : relay_busy() ? "call" : NULL;
	if (why) {
		if (w && w->ch != ch)
			vend(w, "stop");
		if (v->dead)
			return;
		int m = snprintf(r, sizeof r, "Q%d|%s", ch < 0 ? 0 : ch, why);
		video_send(v, (const unsigned char *)r, (size_t)m, 0, 0);
		return;
	}
	if (w && w->ch == ch) {   /* the same channel again: still watching */
		w->at = mono_f();
		return;
	}
	if (!w)
		w = fr;
	if (!w) {
		int m = snprintf(r, sizeof r, "Q%d|busy", ch);
		video_send(v, (const unsigned char *)r, (size_t)m, 0, 0);
		return;
	}
	if (w->ch)
		vend(w, "stop");
	if (v->dead)
		return;
	w->v = v;
	w->ch = ch;
	w->at = mono_f();
	logmsg("cctv: channel %d to %s", ch, v->peer);
	if (pic[ch - 1] && mono_f() - pic_at[ch - 1] < 10)   /* the newest one at once */
		send_pic(v, ch - 1);
}

void cctv_viewer_gone(struct vconn *v)
{
	for (int k = 0; k < NVIEW; k++)
		if (V[k].ch && V[k].v == v) {
			V[k].ch = 0;
			V[k].v = NULL;
		}
}

void cctv_status(char *o, size_t n)
{
	if (!on) {
		snprintf(o, n, "off%s", !nch ? " (no CCTV_HOSTS)" : !pages_on() ? " (needs SERVER_PAGES=1)" : " (CCTV=0)");
		return;
	}
	int w = 0;
	for (int k = 0; k < NVIEW; k++)
		w += V[k].ch != 0;
	snprintf(o, n, "on, channels %s; %d watching; %ld pictures, %ld failed, %ld to the relay, %ld skipped for a pad behind; next check in %.0f s", flag, w,
	         pics, fetch_fail, relayed, behind, next_probe - mono_f() > 0 ? next_probe - mono_f() : 0);
}

void cctv_quit(void)
{
	for (int i = 0; i < NCH; i++) {
		free(pic[i]);
		pic[i] = NULL;
	}
}
