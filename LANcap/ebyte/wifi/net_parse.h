/* net_parse.h: iw and ip output, parsed with the Perl version's patterns (pure functions, unit-tested). */
#ifndef LW_NET_PARSE_H
#define LW_NET_PARSE_H

#include <stddef.h>

/* "iw dev IF info": /\btype (\S+)/ -> 1, the match at *type (*tn bytes, inside out) */
int iw_type(const char *out, size_t len, const char **type, size_t *tn);
/* "iw dev IF station dump": /^Station /m (a pad is joined to the setup network) */
int iw_has_station(const char *out, size_t len);
/* "ip -4 -o addr show dev IF": /inet 10\.77\.0\.1\// (the setup network's address) */
int ip_has_setup_addr(const char *out, size_t len);

#endif
