/* sm.c: see sm.h. The Perl version's ap_on, sta_on, fail_reason and main loop, except: the try is judged from one
 * status reading (fail_reason). */
#include "sm.h"
#include "clock.h"
#include "log.h"
#include "netcfg.h"
#include "net_parse.h"
#include "profile.h"
#include "run.h"
#include "state.h"
#include "wpa.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int ap_fail(struct wifi *w, const char *msg)
{
	logmsg("%s", msg);
	w->mode = M_STA;
	w->bad_since = clock_now();
	state_write(w);
	return 0;
}

int ap_on(struct wifi *w, long long sec, const char *sectext, const char *why)
{
	const struct cfg *c = &w->c;
	if (!c->setup_net) {   /* switched off (SETUP_NET=0): stay on the home network, say so once per program run */
		static int said;
		if (strcmp(why, "asked") == 0)
			return ap_fail(w, "no setup network: switched off (SETUP_NET=0)");
		w->bad_since = clock_now();
		if (!said++)
			logmsg("no setup network: switched off (SETUP_NET=0), the home network is tried on");
		return 0;
	}
	if (!psk_printable(c->setup_psk, strlen(c->setup_psk)))
		return ap_fail(w, "no setup network: SETUP_PSK (8-63 characters) is not set");
	wpa_cleanup(c);
	struct buf out = { 0 }, ssid = { 0 }, psk = { 0 };
	char *id = NULL, freq[24];
	WPA_OUT(c, &out, "add_network");
	int got = parse_net_id(buf_str(&out), out.len, &id);
	buf_free(&out);
	if (!got)
		return ap_fail(w, "add_network failed");
	snprintf(freq, sizeof freq, "%lld", c->freq);
	buf_addc(&ssid, '"');
	buf_adds(&ssid, c->setup_ssid);
	buf_addc(&ssid, '"');
	buf_addc(&psk, '"');
	buf_adds(&psk, c->setup_psk);
	buf_addc(&psk, '"');
	int ok = WPA_OK(c, "set_network", id, "ssid", buf_str(&ssid)) && WPA_OK(c, "set_network", id, "mode", "2")
		&& WPA_OK(c, "set_network", id, "frequency", freq) && WPA_OK(c, "set_network", id, "key_mgmt", "WPA-PSK")
		&& WPA_OK(c, "set_network", id, "proto", "RSN") && WPA_OK(c, "set_network", id, "pairwise", "CCMP")
		&& WPA_OK(c, "set_network", id, "group", "CCMP") && WPA_OK(c, "set_network", id, "psk", buf_str(&psk))
		/* no WPS in the beacon (Android 10's network request did not match an AP with [WPS], 2026-12-09) */
		&& (WPA_OK(c, "set_network", id, "wps_disabled", "1")
			|| (logmsg("wps_disabled not accepted (WPS stays advertised)"), 1))
		&& WPA_OK(c, "select_network", id);
	buf_free(&ssid);
	memset(psk.p, 0, psk.len);
	buf_free(&psk);
	if (!ok) {
		WPA(c, "remove_network", id);
		WPA(c, "enable_network", "all");
		free(id);
		return ap_fail(w, "the setup network could not be started (wpa_supplicant refused)");
	}
	free(id);
	w->mode = M_SETUP;
	w->until = clock_now() + sec;
	w->hard = clock_now() + (sec > c->ap_max ? sec : c->ap_max);
	w->forced = strcmp(why, "asked") == 0;
	logmsg("setup network '%s' on (%s), for %ss", c->setup_ssid, why, sectext);
	reconfigure(w, "AP");
	state_write(w);
	return 1;
}

void sta_on(struct wifi *w, const char *why, const char *first)
{
	const struct cfg *c = &w->c;
	char *f = first ? xstrdup(first) : NULL;
	wpa_cleanup(c);
	if (f)
		WPA(c, "select_network", f);
	WPA(c, "reassociate");
	w->mode = M_TRY;
	w->saw_wrong = 0;
	logmsg("home network (%s)", why);
	reconfigure(w, "managed");
	w->try_until = clock_now() + c->sta_try;   /* after the switch, which can take some seconds */
	state_write(w);
	free(f);
}

/* pad_flags(): the pad's network as list_networks shows it (list_networks runs even when no id is known) */
static int pad_flags(struct wifi *w, struct netlist *nl)
{
	wpa_networks(&w->c, nl);
	for (size_t i = 0; i < nl->n; i++)
		if (w->pad_id && strcmp(nl->v[i].id, w->pad_id) == 0)
			return (int)i;
	return -1;
}

static int completed_station(const struct kvlist *s)
{
	const char *st = kv_get(s, "wpa_state"), *m = kv_get(s, "mode");
	return st && strcmp(st, "COMPLETED") == 0 && strcmp(m ? m : "station", "station") == 0;
}

const char *fail_reason(struct wifi *w, const struct kvlist *s)
{
	struct netlist nl = { 0 };
	struct buf out = { 0 };
	const char *r = "timeout";
	/* from the same status reading that found the home network not joined (the Perl version read it again:
	 * a network that came back in between was recorded as fail:no_dhcp although it was joined) */
	if (completed_station(s))
		return "no_dhcp";
	int i = pad_flags(w, &nl);
	if (w->saw_wrong || (i >= 0 && strstr(nl.v[i].flags, "TEMP-DISABLED")))
		r = "wrong_key";
	else if (i >= 0) {
		WPA_OUT(&w->c, &out, "scan_results");
		if (!scan_has_ssid(buf_str(&out), out.len, nl.v[i].ssid, nl.v[i].ssid_len))
			r = "not_found";
	}
	buf_free(&out);
	netlist_free(&nl);
	return r;
}

void sm_start(struct wifi *w)
{
	struct kvlist s = { 0 };
	int n0 = wpa_cleanup(&w->c);
	char removed[64] = "";
	if (n0)
		snprintf(removed, sizeof removed, " (removed %d left over)", n0);
	if (w->c.setup_net)
		logmsg("start: setup network '%s' after %llds without the home network%s", w->c.setup_ssid, w->c.after, removed);
	else
		logmsg("start: setup network switched off (SETUP_NET=0), home network only%s", removed);
	/* already on the home network (a restart of this program): the state names it at once */
	wpa_status(&w->c, &s);
	const char *ssid = kv_get(&s, "ssid");
	if (completed_station(&s) && ssid)
		wpa_unescape(ssid, strlen(ssid), &w->cur_ssid);
	kv_free(&s);
	state_write(w);
}

static void tick_setup(struct wifi *w, int64_t t)
{
	if (w->until < t + 60 && w->until < w->hard) {
		struct buf out = { 0 };
		run_cmd((char *const[]){ "iw", "dev", w->c.wlan_if, "station", "dump", NULL }, T_IW_IP, RUN_CAPTURE, &out);
		if (iw_has_station(buf_str(&out), out.len))   /* a pad is on it */
			w->until = t + 60 < w->hard ? t + 60 : w->hard;
		buf_free(&out);
	}
	if (t >= w->until)
		sta_on(w, w->forced ? "the asked time is over" : "the setup time is over", NULL);
}

/* The home network is joined (and it is not our own setup network). */
static int home_up(const struct wifi *w, const struct kvlist *s, const struct buf *ssid)
{
	const char *ip = kv_get(s, "ip_address");
	return completed_station(s) && !bytes_eq(ssid->p, ssid->len, w->c.setup_ssid, strlen(w->c.setup_ssid)) && ip
		&& strncmp(ip, "10.77.0.", 8) != 0;
}

static void tick_station(struct wifi *w, int64_t t, struct kvlist *s)
{
	const struct cfg *c = &w->c;
	struct buf ssid = { 0 };
	if (w->wpa_ok == 0)
		logmsg("wpa_supplicant reachable");
	if (w->wpa_ok != 1 || t - w->pad_at >= (c->fast ? 2 : 30))   /* first contact, then every 30 s */
		pad_ensure(w);
	w->wpa_ok = 1;
	if (w->mode == M_TRY && !w->saw_wrong) {
		struct netlist nl = { 0 };
		int i = pad_flags(w, &nl);
		if (i >= 0 && strstr(nl.v[i].flags, "TEMP-DISABLED"))
			w->saw_wrong = 1;
		netlist_free(&nl);
	}
	const char *raw = kv_get(s, "ssid");
	wpa_unescape(raw ? raw : "", raw ? strlen(raw) : 0, &ssid);
	if (home_up(w, s, &ssid)) {
		w->bad_since = t;
		if (w->mode != M_STA || !bytes_eq(w->cur_ssid.p, w->cur_ssid.len, ssid.p, ssid.len)) {
			buf_clear(&w->cur_ssid);
			buf_add(&w->cur_ssid, ssid.p, ssid.len);
			if (w->mode == M_TRY)
				strcpy(w->last, "ok");
			w->mode = M_STA;
			WPA(c, "enable_network", "all");   /* after a pad's profile was tried first: the others again */
			logmsg("home network joined");
			state_write(w);
		}
	} else if (w->mode == M_TRY) {
		if (t >= w->try_until) {
			snprintf(w->last, sizeof w->last, "fail:%s", fail_reason(w, s));
			WPA(c, "enable_network", "all");
			logmsg("home network not joined within %llds (%s)", c->sta_try, w->last);
			char sec[24];
			snprintf(sec, sizeof sec, "%lld", c->ap_sec);
			ap_on(w, c->ap_sec, sec, "the home network failed");
		}
	} else if (t - w->bad_since >= c->after) {
		char sec[24], why[64];
		snprintf(sec, sizeof sec, "%lld", c->ap_sec);
		snprintf(why, sizeof why, "no home network for %llds", c->after);
		ap_on(w, c->ap_sec, sec, why);
	}
	buf_free(&ssid);
}

void sm_tick(struct wifi *w, int64_t t)
{
	int64_t every = w->c.fast ? 1 : w->mode == M_TRY ? 2 : w->mode == M_SETUP ? 5 : 10;
	if (t - w->st_at < every)
		return;
	w->st_at = t;
	if (w->mode == M_SETUP) {
		tick_setup(w, t);
		return;
	}
	struct kvlist s = { 0 };
	wpa_status(&w->c, &s);
	if (s.n == 0) {   /* no wpa_supplicant (no dongle yet): nothing to switch; counted from when it is back */
		if (w->wpa_ok != 0)
			logmsg("wpa_supplicant not reachable (no dongle?): waiting");
		w->wpa_ok = 0;
		w->bad_since = t;
	} else
		tick_station(w, t, &s);
	kv_free(&s);
}

void sm_finish(struct wifi *w, const char *tail)
{
	int n = wpa_cleanup(&w->c);
	if (n) {
		WPA(&w->c, "reassociate");
		reconfigure(w, "managed");
	}
	unlink(w->c.state_file);
	if (tail)
		logmsg("%s", tail);
	else
		logmsg("cleanup: setup network removed (%d), home profiles enabled", n);
}
