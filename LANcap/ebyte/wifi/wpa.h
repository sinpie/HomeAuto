/* wpa.h: "wpa_cli -p WPA_CTRL -i WLAN_IF <command>" and the queries built on it. */
#ifndef LW_WPA_H
#define LW_WPA_H

#include "config.h"
#include "text.h"
#include "wpa_parse.h"

/* One command (NULL-terminated words); out = its stdout ("" when wpa_cli failed or timed out). */
void wpa_run(const struct cfg *c, struct buf *out, const char *const *words);
#define WPA_OUT(c, out, ...) wpa_run((c), (out), (const char *const[]){ __VA_ARGS__, NULL })
/* The same, output not wanted. */
void wpa_do(const struct cfg *c, const char *const *words);
#define WPA(c, ...) wpa_do((c), (const char *const[]){ __VA_ARGS__, NULL })
/* 1 when the answer starts with OK. */
int wpa_okw(const struct cfg *c, const char *const *words);
#define WPA_OK(c, ...) wpa_okw((c), (const char *const[]){ __VA_ARGS__, NULL })

void wpa_networks(const struct cfg *c, struct netlist *nl);
void wpa_status(const struct cfg *c, struct kvlist *kl);
void wpa_pad_ids(const struct cfg *c, struct netlist *out);   /* the networks with id_str "lancap_pad" */
/* cleanup(): every network named SETUP_SSID removed, then enable_network all. Returns how many were removed. */
int wpa_cleanup(const struct cfg *c);

#endif
