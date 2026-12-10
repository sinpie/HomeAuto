/* netcfg.h: the interface follows the mode (iw, ip, networkctl, systemctl).
 * The address comes from systemd-networkd: 19-lancap-wlan-ap.network (10.77.0.1) for the AP type,
 * 20-lancap-wlan.network (DHCP) for managed. */
#ifndef LW_NETCFG_H
#define LW_NETCFG_H

#include "wifi.h"

/* reconfigure('AP' | 'managed'): wait (up to 6 s) for the type, then (up to 4 s) for the address, networkctl
 * reconfigure or else a networkd restart; back to managed: a left-over AP type restarts wpa_supplicant (pad_at = 0),
 * a left-over 10.77.0.1 is removed. LANCAP_WIFI_FAST: only networkctl/networkd. */
void reconfigure(struct wifi *w, const char *want);

#endif
