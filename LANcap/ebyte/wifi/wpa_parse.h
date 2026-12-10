/* wpa_parse.h: wpa_cli output, parsed with the Perl version's patterns (pure functions, unit-tested). */
#ifndef LW_WPA_PARSE_H
#define LW_WPA_PARSE_H

#include "config.h"
#include "text.h"

struct net {           /* one line of list_networks: id, SSID as wpa_supplicant prints it (escaped), flags */
	char *id, *ssid, *flags;
	size_t ssid_len;
};
struct netlist {
	struct net *v;
	size_t n;
};

/* lines /^(\d+)\t([^\t]*)\t[^\t]*\t?(.*)$/ */
void netlist_parse(const char *out, size_t len, struct netlist *nl);
void netlist_push(struct netlist *nl, const struct net *n);   /* copies */
void netlist_free(struct netlist *nl);

/* status: lines /^(\w+)=(.*)$/ (a later key wins); an empty list means wpa_supplicant did not answer */
void status_parse(const char *out, size_t len, struct kvlist *kl);

/* printf_encode undone: \xNN, \\, \", \e, \n, \r, \t; any other backslash stays */
void wpa_unescape(const char *s, size_t n, struct buf *out);

int out_ok(const char *out, size_t len);                        /* /^OK/ */
int parse_net_id(const char *out, size_t len, char **id);       /* /^(\d+)\s*$/ (add_network) */
int is_pad_tag(const char *out, size_t len);                    /* /^"lancap_pad"\s*$/ (get_network id_str) */
/* scan_results: a line whose fifth tab field (Perl split: trailing empty fields dropped) is ssid */
int scan_has_ssid(const char *out, size_t len, const char *ssid, size_t ssid_len);

#endif
