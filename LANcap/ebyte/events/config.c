/* Config: lancap.conf, then local.conf (overrides), then panel.conf; each line ^\s*([A-Z_]+)=("?)([^"#\s]*)\2. */
#include "ev.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct conf CF;
char WAN_IF[64], LAN_IF[64], WLAN_IF[64], CFG_WAN[64], CFG_LAN[64];
int PANEL_PORT, BEACON_PORT, ELEV_PORT, H323_PORT, CAR_PORT, RELAY_ON;

const char *cfg(const char *k) { return conf_get(&CF, k); }

const char *cfg_or(const char *k, const char *def)
{
	const char *v = conf_get(&CF, k);
	return v ? v : def;
}

int cfg_int(const char *k, int def, int min)
{
	const char *v = conf_get(&CF, k);
	if (!v || !is_digits(v) || strlen(v) > 9)
		return def;
	long n = atol(v);
	return n >= min ? (int)n : def;
}

static const char *env_or(const char *e, const char *def)
{
	const char *v = getenv(e);
	return v && *v ? v : def;   /* Perl: $ENV{X} || default */
}

void cfg_load(void)
{
	conf_set(&CF, "LAN_IF", "eth1");
	conf_set(&CF, "WAN_IF", "eth0");
	conf_set(&CF, "WLAN_IF", "wlan0");
	conf_set(&CF, "PANEL_PORT", "8891");
	conf_set(&CF, "BEACON_PORT", "8892");
	conf_set(&CF, "ELEV_PORT", "7020");
	conf_load(&CF, env_or("LANCAP_CONF", "/etc/lancap/lancap.conf"));
	conf_load(&CF, env_or("LANCAP_LOCAL_CONF", "/var/lib/lancap/local.conf"));
	conf_load(&CF, env_or("LANCAP_PANEL_CONF", "/etc/lancap/panel.conf"));
	snprintf(WAN_IF, sizeof WAN_IF, "%s", cfg("WAN_IF"));
	snprintf(LAN_IF, sizeof LAN_IF, "%s", cfg("LAN_IF"));
	snprintf(WLAN_IF, sizeof WLAN_IF, "%s", cfg("WLAN_IF"));
	snprintf(CFG_WAN, sizeof CFG_WAN, "%s", WAN_IF);
	snprintf(CFG_LAN, sizeof CFG_LAN, "%s", LAN_IF);
	PANEL_PORT = (int)perl_num(cfg("PANEL_PORT"));
	BEACON_PORT = (int)perl_num(cfg("BEACON_PORT"));
	ELEV_PORT = (int)perl_num(cfg("ELEV_PORT"));
	H323_PORT = cfg_int("INTERCOM_PORT", 1720, 1);
	CAR_PORT = cfg_int("CAR_PORT", 7001, 1);
	RELAY_ON = !strcmp(cfg_or("INTERCOM_RELAY", "0"), "1");
}
