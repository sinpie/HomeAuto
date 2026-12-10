/* netcfg.c: see netcfg.h. */
#include "netcfg.h"
#include "clock.h"
#include "log.h"
#include "net_parse.h"
#include "run.h"

#include <stdio.h>
#include <string.h>

#define ARGV(...) ((char *const[]){ __VA_ARGS__, NULL })

static int addr_right(const struct wifi *w, int ap)
{
	struct buf out = { 0 };
	run_cmd(ARGV("ip", "-4", "-o", "addr", "show", "dev", w->c.wlan_if), T_IW_IP, RUN_CAPTURE, &out);
	int has = ip_has_setup_addr(buf_str(&out), out.len);
	buf_free(&out);
	return ap ? has : !has;
}

void reconfigure(struct wifi *w, const char *want)
{
	int fast = w->c.fast, ap = strcmp(want, "AP") == 0;
	char *ifn = w->c.wlan_if;
	struct buf out = { 0 };
	char type[64] = "";
	for (int i = 0; i < (fast ? 0 : 12); i++) {
		const char *t = NULL;
		size_t tn = 0;
		run_cmd(ARGV("iw", "dev", ifn, "info"), T_IW_IP, RUN_CAPTURE, &out);
		if (!iw_type(buf_str(&out), out.len, &t, &tn))
			type[0] = 0;
		else if (tn >= sizeof type)
			strcpy(type, "?");   /* too long: matches neither AP nor managed */
		else {
			memcpy(type, t, tn);
			type[tn] = 0;
		}
		if (strcmp(type, want) == 0)
			break;
		clock_sleep_ms(500);
	}
	buf_free(&out);
	for (int i = 0; i < (fast ? 0 : 8); i++) {
		if (addr_right(w, ap))
			break;
		clock_sleep_ms(500);
	}
	if (fast || !addr_right(w, ap)) {
		/* networkctl needs D-Bus (not on the board): then networkd is restarted (wired ports are unmanaged) */
		if (run_cmd(ARGV("networkctl", "reconfigure", ifn), T_NETWORKCTL, RUN_QUIET, NULL) != 0)
			run_cmd(ARGV("systemctl", "restart", "systemd-networkd"), T_SYSTEMCTL, RUN_INHERIT, NULL);
	}
	if (fast || ap)
		return;
	if (strcmp(type, "AP") == 0) {   /* a fresh wpa_supplicant has only the home profiles (ours come back) */
		char unit[128];
		logmsg("wlan0 still an access point: restarting wpa_supplicant");
		snprintf(unit, sizeof unit, "wpa_supplicant@%s", ifn);
		run_cmd(ARGV("systemctl", "restart", unit), T_SYSTEMCTL, RUN_INHERIT, NULL);
		w->pad_at = 0;
	}
	clock_sleep_ms(1000);
	if (!addr_right(w, 0)) {
		logmsg("10.77.0.1 left on wlan0: removed");
		run_cmd(ARGV("ip", "addr", "del", "10.77.0.1/24", "dev", ifn), T_IW_IP, RUN_INHERIT, NULL);
	}
}
