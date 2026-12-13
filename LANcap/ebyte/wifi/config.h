/* config.h: lancap-wifi's settings, read as the Perl version reads them.
 *
 * Files, later ones win: $LANCAP_CONF or /etc/lancap/lancap.conf, $LANCAP_LOCAL_CONF or /var/lib/lancap/local.conf,
 * $LANCAP_PANEL_CONF or /etc/lancap/panel.conf. Lines KEY=value (value up to "#", '"' or a space; "KEY="a b"" gives
 * ""), except SETUP_PSK=, which is taken verbatim (trailing spaces cut, one pair of surrounding quotes removed).
 * Keys: WLAN_IF, SETUP_SSID, SETUP_PSK, SETUP_AFTER, SETUP_AP_SEC, STA_TRY, SETUP_FREQ, WIFI_FILE, WPA_CTRL.
 * Environment: LANCAP_WIFI_FAST=1 (tests: every minimum 1, setup periods at most 20 s, no waiting in reconfigure),
 * LANCAP_WIFI_RUN (/run), LANCAP_WPA_CLI (wpa_cli). */
#ifndef LW_CONFIG_H
#define LW_CONFIG_H

#include <stddef.h>

struct kv {
	char *k, *v;
};
struct kvlist {
	struct kv *v;
	size_t n;
};

void kv_set(struct kvlist *l, const char *k, size_t kn, const char *v, size_t vn);   /* replaces */
const char *kv_get(const struct kvlist *l, const char *k);                          /* NULL: not set */
void kv_free(struct kvlist *l);

/* One file's text into m (Perl's two line patterns). */
void cfg_parse_text(const char *text, size_t len, struct kvlist *m);
/* num(): the value when it is all digits and >= min, else def. */
long long cfg_num(const struct kvlist *m, const char *k, long long def, long long min);

struct cfg {
	int fast;
	int setup_net;   /* SETUP_NET: 0 = the setup network never opens (user 2026-12-13) */
	char *wlan_if, *setup_ssid, *setup_psk, *wifi_file, *ctrl, *wpa_cli, *run_dir;
	char *cmd_file, *new_file, *state_file;
	long long after, ap_sec, sta_try, freq, ap_max;
};

void cfg_load(struct cfg *c);
void cfg_free(struct cfg *c);

#endif
