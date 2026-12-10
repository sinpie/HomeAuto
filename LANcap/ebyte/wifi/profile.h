/* profile.h: the profile a pad gave (WIFI_FILE, /run/lancap-wifi.new: SSID=<hex>, PSK=<hex>) and its network in
 * wpa_supplicant (priority 10, scan_ssid 1, id_str "lancap_pad": found and replaced, never piled up). */
#ifndef LW_PROFILE_H
#define LW_PROFILE_H

#include "text.h"
#include "wifi.h"

/* /^[\x20-\x7e]{8,63}$/ and /^[0-9a-fA-F]{64}$/ (Perl "$": a final "\n" is allowed) */
int psk_printable(const char *p, size_t n);
int psk_hex64(const char *p, size_t n);

/* The file's text: 1 with ssid_hex (2-64 hex digits) and psk (bytes, 8-63 printable or 64 hex) when valid. */
int profile_parse(const char *text, size_t len, struct buf *ssid_hex, struct buf *psk);
int profile_read(const char *path, struct buf *ssid_hex, struct buf *psk);

/* pad_profile_add(): 1 when wpa_supplicant took the profile, 0 when not (add_network or a set_network refused).
 * (The Perl version returned its log line's result there, true, so its "apply" went on to the home network.) */
int pad_profile_add(struct wifi *w, const char *ssid_hex, const struct buf *psk);
/* pad_ensure(): the saved profile is in wpa_supplicant (after its restart or a dongle re-plug it is gone). */
void pad_ensure(struct wifi *w);

#endif
