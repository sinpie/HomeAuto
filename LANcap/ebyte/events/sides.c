/* Port roles (header of lancap-events "port roles"). Evidence, from frames ARRIVING on a port:
 *   - the learned wallpad MAC -> that port faces the wallpad; the learned next-hop MAC -> the apartment;
 *   - nothing learned yet: ARP requests for 4 or more different addresses within 60 s -> the apartment side.
 * Nothing is sent on the wired side until the roles are confirmed, and again after a link went down or up. Roles the
 * other way round: swap (SIDES=auto: the sides file, the reply filter moved, this program started again) or keep not
 * sending (SIDES=fixed). */
#include "sides.h"
#include "hist.h"
#include "pages.h"
#include "rec.h"
#include "elev.h"
#include "ev.h"
#include "irelay.h"
#include "video.h"
#include "wallpad.h"
#include "../common/proc.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef LANCAP_SBIN
#define LANCAP_SBIN "/usr/local/sbin"
#endif

int SIDES_OK, SIDES_AUTO, SIDES_WARNED;
char SIDES_HOW[160], SIDES_OFF[200], SIDES_STORED[64], SIDES_FILE[512];
long SIDES_AT = NEVER;
static int fixed_warned, stored_swap, rec_valid;
static char rec_wan[64], rec_lan[64], rec_swaps[32], rec_at[32];   /* the sides file read at start */
static long carrier_at = NEVER;   /* last link change: frames captured before it may still be queued */
static char carrier[2][32];
static int carrier_known[2];

/* ARP requests per port: address -> when */
static struct {
	char ifn[32];
	struct { char ip[16]; long t; } a[64];
	int n;
} arp_t[2];

static int word_val(const char *v)   /* [\w.:-]+ */
{
	if (!*v)
		return 0;
	for (; *v; v++)
		if (!((*v >= 'a' && *v <= 'z') || (*v >= 'A' && *v <= 'Z') || (*v >= '0' && *v <= '9') || *v == '_' || *v == '.' ||
		      *v == ':' || *v == '-'))
			return 0;
	return 1;
}

static void trim_ws(char *v)
{
	size_t n = strlen(v);
	while (n && (v[n - 1] == ' ' || v[n - 1] == '\t' || v[n - 1] == '\r' || v[n - 1] == '\f' || v[n - 1] == '\v'))
		v[--n] = 0;
}

static int sides_line(char *l, void *ctx)   /* ^([A-Z_]+)=([\w.:-]+)\s*$ */
{
	(void)ctx;
	char *e = strchr(l, '=');
	if (!e || e == l)
		return 0;
	for (char *p = l; p < e; p++)
		if (!((*p >= 'A' && *p <= 'Z') || *p == '_'))
			return 0;
	*e = 0;
	char *v = e + 1;
	trim_ws(v);
	if (!word_val(v) || strlen(v) >= 32)
		return 0;
	rec_valid = 1;
	if (!strcmp(l, "WAN_IF"))
		snprintf(rec_wan, sizeof rec_wan, "%s", v);
	else if (!strcmp(l, "LAN_IF"))
		snprintf(rec_lan, sizeof rec_lan, "%s", v);
	else if (!strcmp(l, "SWAPS"))
		snprintf(rec_swaps, sizeof rec_swaps, "%s", v);
	else if (!strcmp(l, "AT"))
		snprintf(rec_at, sizeof rec_at, "%s", v);
	return 0;
}

static int wpif_line(char *l, void *ctx)   /* ^WP_IF=([\w.:-]+)\s*$ (the last one counts) */
{
	int *found = ctx;
	if (strncmp(l, "WP_IF=", 6))
		return 0;
	char *v = l + 6;
	trim_ws(v);
	if (word_val(v) && strlen(v) < sizeof SIDES_STORED) {
		snprintf(SIDES_STORED, sizeof SIDES_STORED, "%s", v);
		*found = 1;
	}
	return 0;
}

static int at_int(const char *s)   /* ^-?\d+$ */
{
	if (*s == '-')
		s++;
	return is_digits(s);
}

void sides_init_early(void)
{
	const char *e = getenv("LANCAP_SIDES");
	snprintf(SIDES_FILE, sizeof SIDES_FILE, "%s", e && *e ? e : "/run/lancap-sides");
	SIDES_AUTO = strcmp(cfg_or("SIDES", "auto"), "fixed") != 0;
	if (SIDES_AUTO && read_lines(SIDES_FILE, sides_line, NULL) == 0) {
		/* the same two ports only */
		int same = (!strcmp(rec_wan, CFG_WAN) && !strcmp(rec_lan, CFG_LAN)) || (!strcmp(rec_wan, CFG_LAN) && !strcmp(rec_lan, CFG_WAN));
		if (rec_valid && same) {
			snprintf(WAN_IF, sizeof WAN_IF, "%s", rec_wan);
			snprintf(LAN_IF, sizeof LAN_IF, "%s", rec_lan);
		} else {
			rec_valid = 0;
			rec_wan[0] = rec_lan[0] = rec_swaps[0] = rec_at[0] = 0;
		}
	}
	/* The wallpad's port kept in the learned set: used from the start when the RAM file has nothing newer. */
	if (SIDES_AUTO && !rec_valid) {
		int found = 0;
		if (read_lines(cfg_or("LEARN_FILE", "/var/lib/lancap/learned.conf"), wpif_line, &found) == 0) {
			if (found && !strcmp(SIDES_STORED, CFG_WAN)) {
				snprintf(WAN_IF, sizeof WAN_IF, "%s", CFG_LAN);
				snprintf(LAN_IF, sizeof LAN_IF, "%s", CFG_WAN);
				stored_swap = 1;
			} else if (!found || strcmp(SIDES_STORED, CFG_LAN)) {
				SIDES_STORED[0] = 0;
			}
		}
	}
}

const char *bridge_path(void)
{
	static char p[600];
	char exe[512];
	ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
	if (n > 0) {
		exe[n] = 0;
		char *s = strrchr(exe, '/');
		if (s) {
			*s = 0;
			snprintf(p, sizeof p, "%s/lancap-bridge", exe);
			if (access(p, R_OK) == 0)
				return p;
		}
	}
	snprintf(p, sizeof p, "%s/lancap-bridge", LANCAP_SBIN);
	return p;
}

static int bridge_filter(void)
{
	const char *argv[] = { "sh", bridge_path(), "filter", NULL };
	return run_argv(argv) == 0;
}

static int write_sides(const char *wan, const char *lan, long swaps, char *err, size_t en)
{
	char tmp[600];
	snprintf(tmp, sizeof tmp, "%s.tmp", SIDES_FILE);
	FILE *f = fopen(tmp, "we");
	if (!f) {
		snprintf(err, en, "%s", strerror(errno));
		return -1;
	}
	fprintf(f, "WAN_IF=%s\nLAN_IF=%s\nSWAPS=%ld\nAT=%ld\n", wan, lan, swaps, mono_s());
	fclose(f);
	if (rename(tmp, SIDES_FILE)) {
		snprintf(err, en, "%s", strerror(errno));
		return -2;
	}
	return 0;
}

void sides_init_late(void)
{
	char err[160];
	if (SIDES_STORED[0]) {
		SIDES_OK = 1;
		snprintf(SIDES_HOW, sizeof SIDES_HOW, "stored: wallpad on %s", SIDES_STORED);
		SIDES_AT = mono_s();
	}
	if (stored_swap) {   /* the stored port is the other way round from lancap.conf: tell lancap-bridge, move the filter */
		write_sides(WAN_IF, LAN_IF, 0, err, sizeof err);
		if (!bridge_filter())
			logmsg("ports: lancap-bridge filter failed (the poll stays off until the filter is seen)");
		logmsg("ports: stored wallpad port %s (the other way round from lancap.conf): sides file written, reply filter moved", LAN_IF);
	}
	/* Started again by a swap moments ago: the roles were just proven by the frames that caused it. */
	if (SIDES_AUTO && rec_valid && at_int(rec_at) && mono_s() - perl_num(rec_at) < 15) {
		SIDES_OK = 1;
		snprintf(SIDES_HOW, sizeof SIDES_HOW, "found just before this start");
		SIDES_AT = perl_num(rec_at);
	}
}

int sides_ready(void) { return SIDES_OK && !SIDES_OFF[0]; }
void sides_store_current(void) { snprintf(SIDES_STORED, sizeof SIDES_STORED, "%s", LAN_IF); }
const char *other_if(const char *ifn) { return !strcmp(ifn, WAN_IF) ? LAN_IF : WAN_IF; }

static void sides_swap(const char *how)
{
	char wan[64], lan[64], err[160];
	snprintf(wan, sizeof wan, "%s", LAN_IF);
	snprintf(lan, sizeof lan, "%s", WAN_IF);
	long n = (rec_valid && at_int(rec_at) && mono_s() - perl_num(rec_at) < 600) ? perl_num(rec_swaps) + 1 : 1;
	if (n > 3) {   /* the evidence keeps flipping: something is wrong with the wiring, a person has to look */
		snprintf(SIDES_OFF, sizeof SIDES_OFF, "the port roles changed %ld times within 10 minutes (%s)", n, how);
		logmsg("ports: %s; nothing is sent until restart", SIDES_OFF);
		return;
	}
	logmsg("ports: the cables are the other way round (%s): apartment %s, wallpad %s; moving the reply filter and starting again",
	       how, wan, lan);
	int r = write_sides(wan, lan, n, err, sizeof err);
	if (r == -2) {
		logmsg("ports: could not write %s (%s); nothing is sent", SIDES_FILE, err);
		return;
	}
	if (r == -1) {
		snprintf(SIDES_OFF, sizeof SIDES_OFF, "could not write %s (%s)", SIDES_FILE, err);
		logmsg("ports: %s; nothing is sent", SIDES_OFF);
		return;
	}
	if (!bridge_filter())
		logmsg("ports: lancap-bridge filter failed (the poll stays off until the filter is seen)");
	relay_cleanup();   /* a call the relay holds: filters off (nothing can be sent now: the roles are not confirmed) */
	video_stop("");
	hist_flush();   /* the visits kept so far (the new process reads them back) */
	pages_flush();
	rec_quit();   /* a call being recorded: what is buffered on the card, the head closed */
	execv("/proc/self/exe", MAIN_ARGV);
	die("lancap-events: could not start again: %s\n", strerror(errno));   /* systemd starts it again */
}

static int frames_confirmed;   /* the roles were confirmed by frames (not only the stored value) in this run */

static void side_vote(const char *ifn, int wallpad_role, const char *how)
{
	if (mono_s() - carrier_at < 3)   /* may be a frame captured before the link change (old cable layout) */
		return;
	const char *wall = wallpad_role ? ifn : other_if(ifn);
	/* A real swap needs the cables re-plugged (a link change). Once frames confirmed the roles in this run, evidence
	 * against them without a link change in the last 60 s is ignored: a host on the complex network could otherwise
	 * send one frame with the wallpad's MAC, swap the roles, restart this daemon and, the third time, stop the wired
	 * side until a restart (security pass 2026-12-11). */
	if (strcmp(wall, LAN_IF) && frames_confirmed && mono_s() - carrier_at > 60) {
		static long logged = NEVER;
		if (mono_s() - logged > 60) {
			logged = mono_s();
			logmsg("ports: %s against the confirmed roles without a link change: ignored (a copied address?)", how);
		}
		return;
	}
	if (!strcmp(wall, LAN_IF)) {
		frames_confirmed = 1;
		if (!(SIDES_OK && strncmp(SIDES_HOW, "stored", 6)))
			logmsg("ports confirmed: apartment %s, wallpad %s (%s)", WAN_IF, LAN_IF, how);
		SIDES_OK = 1;
		snprintf(SIDES_HOW, sizeof SIDES_HOW, "%s", how);
		SIDES_AT = mono_s();
		SIDES_WARNED = 0;
		fixed_warned = 0;
		/* keep the direction in the learned set (flash) once the wallpad's address is known there too */
		if (HAVE_REQ && strcmp(SIDES_STORED, LAN_IF)) {
			snprintf(SIDES_STORED, sizeof SIDES_STORED, "%s", LAN_IF);
			save_learned();
		}
		return;
	}
	SIDES_OK = 0;
	if (SIDES_AUTO && !SIDES_OFF[0]) {
		sides_swap(how);
		return;
	}
	if (!fixed_warned++)
		logmsg("ports: the cables look the other way round (%s) but SIDES=fixed: nothing is sent on the wired side", how);
}

static void ip4s(const unsigned char *p, char *out)
{
	snprintf(out, 16, "%u.%u.%u.%u", p[0], p[1], p[2], p[3]);
}

static void macs(const unsigned char *p, char *out)
{
	snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", p[0], p[1], p[2], p[3], p[4], p[5]);
}

static int arp_slot(const char *ifn)
{
	int i;
	for (i = 0; i < 2; i++)
		if (!strcmp(arp_t[i].ifn, ifn))
			return i;
	for (i = 0; i < 2; i++)
		if (!arp_t[i].ifn[0]) {
			snprintf(arp_t[i].ifn, sizeof arp_t[i].ifn, "%s", ifn);
			arp_t[i].n = 0;
			return i;
		}
	return 0;
}

/* One frame ARRIVING on port ifn (as "tcpdump -e -Q in" printed it: source MAC, ethertype, then ARP or IPv4). */
void side_frame(const char *ifn, const unsigned char *f, unsigned len)
{
	char smac[18], ip[16] = "", ta[16], sa[16];
	int is_arp = 0, arp_req = 0, arp_req_plain = 0, arp_reply = 0;
	if (len < 14)
		return;
	unsigned et = (unsigned)f[12] << 8 | f[13];
	if (et < 0x0600 || et == 0x8100 || et == 0x88a8 || et == 0x9100)   /* 802.3 length / VLAN tags: no "ethertype <name>" line */
		return;
	macs(f + 6, smac);
	if (et == 0x0806 && len >= 14 + 28) {
		const unsigned char *a = f + 14;
		unsigned pro = (unsigned)a[2] << 8 | a[3], hln = a[4], pln = a[5], op = (unsigned)a[6] << 8 | a[7];
		if ((pro == 0x0800 || pro == 0x1000) && pln == 4 && hln == 6) {
			is_arp = 1;
			ip4s(a + 8 + 6, sa);            /* sender protocol address */
			ip4s(a + 8 + 6 + 4 + 6, ta);    /* target protocol address */
			if (op == 1) {
				int tha = 0;
				for (int i = 0; i < 6; i++)
					tha |= a[8 + 6 + 4 + i];
				arp_req = 1;
				arp_req_plain = !tha;   /* "who-has T tell S" (with a target MAC: "who-has T (mac) tell S") */
			} else if (op == 2) {
				arp_reply = 1;
			}
		}
	}
	(void)is_arp;
	arrived_set(smac, ifn);
	if (WP_MAC[0] && !strcmp(smac, WP_MAC)) {
		char how[96];
		snprintf(how, sizeof how, "the wallpad MAC arrives on %s", ifn);
		side_vote(ifn, 1, how);
	} else if (HOP_MAC[0] && !strcmp(smac, HOP_MAC)) {
		char how[96];
		snprintf(how, sizeof how, "the gateway MAC arrives on %s", ifn);
		side_vote(ifn, 0, how);
	} else if (!WP_MAC[0] && arp_req) {
		int s = arp_slot(ifn), i;
		long now = mono_s();
		for (i = 0; i < arp_t[s].n; i++)
			if (!strcmp(arp_t[s].a[i].ip, ta))
				break;
		if (i == arp_t[s].n && arp_t[s].n < 64)
			snprintf(arp_t[s].a[arp_t[s].n++].ip, 16, "%s", ta);
		if (i < arp_t[s].n)
			arp_t[s].a[i].t = now;
		for (i = 0; i < arp_t[s].n;)
			if (arp_t[s].a[i].t < now - 60)
				arp_t[s].a[i] = arp_t[s].a[--arp_t[s].n];
			else
				i++;
		if (arp_t[s].n >= 4) {
			int n = arp_t[s].n;
			char how[96];
			memset(arp_t, 0, sizeof arp_t);
			snprintf(how, sizeof how, "ARP requests for %d addresses arrive on %s", n, ifn);
			side_vote(ifn, 0, how);
		}
	}
	/* The wallpad's address: only from frames arriving on the confirmed wallpad port. */
	if (!(sides_ready() && !strcmp(ifn, LAN_IF)))
		return;
	if (arp_reply) {
		snprintf(ip, sizeof ip, "%s", sa);
	} else if (arp_req && arp_req_plain) {
		if (strcmp(ta, sa))   /* an address the wallpad side asks for is someone else (not a gratuitous ARP) */
			not_wallpad_add(ta);
		snprintf(ip, sizeof ip, "%s", sa);
	} else if (et == 0x0800 && len >= 14 + 20 && (f[14] >> 4) == 4 && (f[14] & 15) >= 5) {
		ip4s(f + 14 + 12, ip);
	}
	if (ip[0]) {
		set_wallpad(ip, smac, "seen");
		learn_seen(ip, smac);   /* LEARN_WAIT: the learned address again, or another one that has to last */
	}
}

void carrier_tick(void)   /* a link went down or up: the cables may have been moved, confirm the roles again */
{
	const char *ifs[2] = { WAN_IF, LAN_IF };
	int i;
	for (i = 0; i < 2; i++) {
		char path[160], v[32] = "";
		snprintf(path, sizeof path, "/sys/class/net/%s/carrier_changes", ifs[i]);
		FILE *f = fopen(path, "re");
		if (!f)
			continue;
		if (!fgets(v, sizeof v, f))
			v[0] = 0;
		fclose(f);
		v[strcspn(v, "\n")] = 0;
		int had = carrier_known[i];
		int same = had && !strcmp(carrier[i], v);
		snprintf(carrier[i], sizeof carrier[i], "%s", v);
		carrier_known[i] = 1;
		if (!had || same)
			continue;
		memset(arp_t, 0, sizeof arp_t);
		arrived_clear();
		carrier_at = mono_s();
		if (!SIDES_OK)
			continue;
		SIDES_OK = 0;
		logmsg("ports: the link on %s went down or up; nothing is sent until the roles are confirmed again", ifs[i]);
	}
}
