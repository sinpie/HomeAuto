/* Wi-Fi (header of lancap-events "Wi-Fi setup network", "Discovery") and LANcap's own signal ("iw dev wlan0 link"). */
#include "wifi.h"
#include "door.h"
#include "ev.h"
#include "irelay.h"
#include "padlink.h"
#include "persist.h"
#include "../common/proc.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/file.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

char WMODE_LINE[256];
static char wifi_run[400], wifi_file[512];
static long wmode_at, wapply_at, wifi_next, last_beacon = NEVER;
static struct {
	int on;
	char own[16], brd[16];
	long at;
	int fd;
} bc = { 0, "", "", 0, -1 };

void wifi_init(void)
{
	snprintf(wifi_run, sizeof wifi_run, "%s", cfg_or("WIFI_RUN", "/run"));
	snprintf(wifi_file, sizeof wifi_file, "%s", cfg_or("WIFI_FILE", "/var/lib/lancap/wifi.conf"));
}

static void bcast_forget(void)
{
	if (bc.fd >= 0)
		close(bc.fd);
	bc.fd = -1;
	bc.on = 0;
}

struct wst {
	char mode[32], ssid[96], last[64];
};

static int state_line(char *l, void *ctx)   /* ^([A-Z]+)=(\S*) */
{
	struct wst *s = ctx;
	char *e = strchr(l, '=');
	if (!e || e == l)
		return 0;
	for (char *p = l; p < e; p++)
		if (*p < 'A' || *p > 'Z')
			return 0;
	*e = 0;
	char *v = e + 1;
	v[strcspn(v, " \t\r\f\v")] = 0;
	if (!strcmp(l, "MODE"))
		snprintf(s->mode, sizeof s->mode, "%s", v);
	else if (!strcmp(l, "SSID"))
		snprintf(s->ssid, sizeof s->ssid, "%s", v);
	else if (!strcmp(l, "LAST"))
		snprintf(s->last, sizeof s->last, "%s", v);
	return 0;
}

int wifi_mode_lines(char out[2][96])
{
	char path[512];
	struct wst s;
	int n = 0;
	memset(&s, 0, sizeof s);
	snprintf(path, sizeof path, "%s/lancap-wifi.state", wifi_run);
	if (read_lines(path, state_line, &s) < 0)
		return 0;
	if (strcmp(s.mode, "sta") && strcmp(s.mode, "setup"))
		return 0;
	/* ^((?:[0-9a-f]{2}){0,23}) */
	size_t h = 0;
	while (h < 46 && ((s.ssid[h] >= '0' && s.ssid[h] <= '9') || (s.ssid[h] >= 'a' && s.ssid[h] <= 'f')))
		h++;
	h &= ~(size_t)1;
	snprintf(out[n++], 96, "WIFI|MODE|%s|%.*s", s.mode, (int)h, s.ssid);
	/* ^fail:([a-z_]{1,16})$ */
	if (!strcmp(s.mode, "setup") && !strncmp(s.last, "fail:", 5)) {
		const char *r = s.last + 5;
		size_t k = strspn(r, "abcdefghijklmnopqrstuvwxyz_");
		if (k >= 1 && k <= 16 && r[k] == 0)
			snprintf(out[n++], 96, "WIFI|LAST|fail|%s", r);
	}
	return n;
}

void wifi_mode_tick(void)
{
	char l[2][96], j[256];
	int n, i;
	if (mono_s() - wmode_at < 2)
		return;
	wmode_at = mono_s();
	n = wifi_mode_lines(l);
	j[0] = 0;
	for (i = 0; i < n; i++) {
		if (i)
			strcat(j, "\n");
		strcat(j, l[i]);
	}
	if (!strcmp(j, WMODE_LINE))
		return;
	int first = WMODE_LINE[0] == 0;
	snprintf(WMODE_LINE, sizeof WMODE_LINE, "%s", j);
	bcast_forget();   /* the address follows the mode (10.77.0.1 on the setup network): the beacon reads it again now */
	if (!n)
		return;
	char mode[32] = "?";
	sscanf(l[0], "WIFI|MODE|%31[A-Za-z0-9_]", mode);
	if (n > 1)
		logmsg("wifi: %s (last try: %s)", mode, l[1] + strlen("WIFI|LAST|fail|"));
	else
		logmsg("wifi: %s", mode);
	if (first && !NCONNS)
		return;
	struct conn *list[CONN_SNAP];
	int nc = conns_snapshot(list);
	for (int c = 0; c < nc; c++)
		for (i = 0; i < n; i++)
			send_to(list[c], l[i]);
}

static int at_end(size_t i, const char *s, size_t n) { return i == n || (i + 1 == n && s[i] == '\n'); }

static int xdig(int c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

static void wf_drop(struct conn *c)
{
	c->wf_on = 0;
	buf_free(&c->wf_s);
	buf_free(&c->wf_p);
}

void wifi_line(struct conn *c, const char *pt, size_t n)
{
	char err[16] = "";
	if (n == 10 && !memcmp(pt, "WIFI|BEGIN", 10)) {
		wf_drop(c);
		c->wf_on = 1;
		c->wf_at = mono_s();
		return;
	}
	int w = c->wf_on;
	if (w && mono_s() - c->wf_at > 30) {   /* a profile older than 30 s is thrown away */
		wf_drop(c);
		w = 0;
	}
	/* ^WIFI\|(SSID|PSK)\|((?:[0-9a-fA-F]{2}){1,24})$ */
	int is_s = n > 10 && !memcmp(pt, "WIFI|SSID|", 10), is_p = n > 9 && !memcmp(pt, "WIFI|PSK|", 9);
	if (is_s || is_p) {
		size_t at = is_s ? 10 : 9, h = 0;
		while (at + h < n && xdig((unsigned char)pt[at + h]))
			h++;
		if (h > 48)
			h = 48;
		h &= ~(size_t)1;
		if (h >= 2 && at_end(at + h, pt, n)) {
			if (!w)   /* no BEGIN: dropped (APPLY answers) */
				return;
			struct buf *b = is_s ? &c->wf_s : &c->wf_p;
			for (size_t i = 0; i < h; i++) {
				char ch = pt[at + i];
				buf_addc(b, (unsigned char)(ch >= 'A' && ch <= 'F' ? ch - 'A' + 'a' : ch));
			}
			if (b->len > 128)   /* longer than any valid value: the whole profile goes */
				wf_drop(c);
			return;
		}
	}
	/* ^WIFI\|APPLY\|(\d{1,3})\|(\d{1,3})$ */
	size_t i = 11, d1, d2;
	int sn = 0, pn = 0, ok = n > 11 && !memcmp(pt, "WIFI|APPLY|", 11);
	if (ok) {
		for (d1 = 0; i < n && pt[i] >= '0' && pt[i] <= '9'; i++, d1++)
			sn = sn * 10 + pt[i] - '0';
		ok = d1 >= 1 && d1 <= 3 && i < n && pt[i] == '|';
		i++;
		if (ok) {
			for (d2 = 0; i < n && pt[i] >= '0' && pt[i] <= '9'; i++, d2++)
				pn = pn * 10 + pt[i] - '0';
			ok = d2 >= 1 && d2 <= 3 && at_end(i, pt, n);
		}
	}
	if (!ok) {
		logmsg("unknown WIFI line from %s (ignored)", c->peer);
		return;
	}
	struct buf s = c->wf_s, p = c->wf_p;   /* taken over: the profile is deleted from the link */
	memset(&c->wf_s, 0, sizeof c->wf_s);
	memset(&c->wf_p, 0, sizeof c->wf_p);
	c->wf_on = 0;
	if (!w)
		snprintf(err, sizeof err, "nobegin");
	else if (s.len != (size_t)(2 * sn) || p.len != (size_t)(2 * pn))
		snprintf(err, sizeof err, "length");
	unsigned char psk[64];
	if (!err[0]) {
		size_t pl = p.len / 2, k;
		hex_dec((const char *)BUF_D(&p), p.len, psk);
		int printable = pl >= 8;
		/* ^[\x20-\x7e]{8,63}$ (Perl's $ also before a final newline) */
		size_t body = pl;   /* a newline is no part of a passphrase (wpa_supplicant would refuse the profile) */
		for (k = 0; k < body; k++)
			if (psk[k] < 0x20 || psk[k] > 0x7e)
				printable = 0;
		printable = printable && body >= 8 && body <= 63;
		int hex64 = body == 64;
		for (k = 0; hex64 && k < 64; k++)
			if (!xdig(psk[k]))
				hex64 = 0;
		char st[512];
		snprintf(st, sizeof st, "%s/lancap-wifi.state", wifi_run);
		if (!(sn >= 1 && sn <= 32))
			snprintf(err, sizeof err, "ssid");
		else if (!printable && !hex64)
			snprintf(err, sizeof err, "psk");
		else if (access(st, F_OK) != 0)   /* lancap-wifi is not running */
			snprintf(err, sizeof err, "nowifi");
		else if (mono_s() - wapply_at < 10)
			snprintf(err, sizeof err, "busy");
	}
	if (err[0]) {
		char l[32];
		ST.wifi_bad++;
		logmsg("wifi: profile from %s refused (%s)", c->peer, err);
		snprintf(l, sizeof l, "WIFI|ERR|%s", err);
		send_to(c, l);
		buf_free(&s);
		buf_free(&p);
		return;
	}
	ST.wifi_ok++;
	wapply_at = mono_s();
	struct buf body = { 0 };
	buf_adds(&body, "SSID=");
	buf_add(&body, BUF_D(&s), s.len);
	buf_adds(&body, "\nPSK=");
	buf_add(&body, BUF_D(&p), p.len);
	buf_adds(&body, "\n");
	logmsg("wifi: profile from %s (%d-byte name): saved, switching to it", c->peer, sn);
	send_to(c, "WIFI|OK");   /* before the switch: the link drops when wlan0 changes networks */
	mode_t old = umask(077);
	char path[512];
	snprintf(path, sizeof path, "%s/lancap-wifi.new", wifi_run);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
	if (fd >= 0) {
		if (write(fd, BUF_D(&body), body.len) < 0) {
		}
		close(fd);
	}
	snprintf(path, sizeof path, "%s/lancap-wifi.cmd", wifi_run);
	fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
	if (fd >= 0) {   /* under flock: lancap-wifi unlinks the name under the same lock and reads the kept fd */
		flock(fd, LOCK_EX);
		if (write(fd, "apply\n", 6) < 0) {
		}
		flock(fd, LOCK_UN);
		close(fd);
	}
	umask(old);
	save_file(wifi_file, (const char *)BUF_D(&body), body.len, "Wi-Fi profile");
	buf_free(&body);
	buf_free(&s);
	buf_free(&p);
}

/* LANcap's own Wi-Fi signal, every 30 s; sent after each connect and on a change of 3 dB or more */
void wifi_tick(void)
{
	if (mono_s() < wifi_next || relay_busy() || DOOR.on)   /* "iw" holds the loop for a moment: not during a call */
		return;
	wifi_next = mono_s() + 30;
	char cmd[160];
	snprintf(cmd, sizeof cmd, "timeout 2 iw dev %s link 2>/dev/null", WLAN_IF);   /* a hung driver must not hold the loop */
	char *o = run_capture(cmd);
	if (!o)
		return;
	int d = 0, found = 0;
	for (char *p = strstr(o, "signal:"); p; p = strstr(p + 1, "signal:")) {
		if (p > o && ((p[-1] >= 'a' && p[-1] <= 'z') || (p[-1] >= 'A' && p[-1] <= 'Z') || (p[-1] >= '0' && p[-1] <= '9') || p[-1] == '_'))
			continue;   /* \bsignal */
		char *q = p + 7;
		while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r' || *q == '\f' || *q == '\v')
			q++;
		if (*q != '-' || q[1] < '0' || q[1] > '9')
			continue;
		char *e;
		long v = strtol(q, &e, 10);
		while (*e == ' ' || *e == '\t' || *e == '\n' || *e == '\r' || *e == '\f' || *e == '\v')
			e++;
		if (strncmp(e, "dBm", 3))
			continue;
		d = (int)v;
		found = 1;
		break;
	}
	free(o);
	if (!found || d < -100 || d > -1)   /* not connected: the stored value goes stale */
		return;
	const char *old = store_val(T_WIFI);
	char v[16];
	if (old && abs(d - atoi(old)) < 3) {   /* confirmed, not worth a push */
		snprintf(v, sizeof v, "%s", old);
		store_set(T_WIFI, v, 0);
		return;
	}
	snprintf(v, sizeof v, "%d", d);
	store_set(T_WIFI, v, 0);
	char l[32];
	snprintf(l, sizeof l, "WIFI|%d", d);
	event(l, NULL);
}

/* Beacon: UDP broadcast on the wlan0 subnet only (source = wlan0's address, so it cannot leave by a wired port). */
void beacon(void)
{
	long now = mono_s();
	if (now - last_beacon < (NCONNS ? 5 : 3))
		return;
	last_beacon = now;
	if (!bc.on || (now - bc.at >= 30 && !relay_busy())) {   /* read again every 30 s, not for every beacon */
		char cmd[160], own[16], brd[16];
		snprintf(cmd, sizeof cmd, "ip -4 -o addr show dev %s 2>/dev/null", WLAN_IF);
		char *ai = run_capture(cmd);
		int got = 0;
		/* inet (\d+\.\d+\.\d+\.\d+)\/\d+ .*?brd (\d+\.\d+\.\d+\.\d+) (on one line) */
		for (char *p = ai ? strstr(ai, "inet ") : NULL; p && !got; p = strstr(p + 1, "inet ")) {
			unsigned a, b, c, d, pre;
			int k = 0;
			if (sscanf(p, "inet %u.%u.%u.%u/%u %n", &a, &b, &c, &d, &pre, &k) != 5 || !k || p[k - 1] != ' ')
				continue;
			snprintf(own, sizeof own, "%u.%u.%u.%u", a, b, c, d);
			char *eol = strchr(p, '\n'), *q = strstr(p + k, "brd ");
			if (!q || (eol && q > eol))
				continue;
			if (sscanf(q, "brd %u.%u.%u.%u", &a, &b, &c, &d) != 4)
				continue;
			snprintf(brd, sizeof brd, "%u.%u.%u.%u", a, b, c, d);
			got = 1;
		}
		free(ai);
		int keep = got && bc.on && bc.fd >= 0 && !strcmp(bc.own, own) && !strcmp(bc.brd, brd);
		if (!keep)   /* the same addresses: keep the socket (one socket for all beacons) */
			bcast_forget();
		if (!got)
			return;
		bc.on = 1;
		snprintf(bc.own, sizeof bc.own, "%s", own);
		snprintf(bc.brd, sizeof bc.brd, "%s", brd);
		bc.at = now;
	}
	if (bc.fd < 0) {
		struct sockaddr_in l, r;
		int one = 1, fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
		memset(&l, 0, sizeof l);
		memset(&r, 0, sizeof r);
		l.sin_family = r.sin_family = AF_INET;
		inet_pton(AF_INET, bc.own, &l.sin_addr);
		inet_pton(AF_INET, bc.brd, &r.sin_addr);
		r.sin_port = htons((uint16_t)BEACON_PORT);
		if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one) < 0 || bind(fd, (struct sockaddr *)&l, sizeof l) < 0 ||
		    connect(fd, (struct sockaddr *)&r, sizeof r) < 0) {   /* the address went away: read it again next time */
			if (fd >= 0)
				close(fd);
			bcast_forget();
			return;
		}
		bc.fd = fd;
	}
	char m[40];
	int n = snprintf(m, sizeof m, "LANCAP|1|%d\n", PANEL_PORT);
	if (send(bc.fd, m, (size_t)n, MSG_DONTWAIT | MSG_NOSIGNAL) < 0)   /* e.g. the address went away */
		bcast_forget();
}
