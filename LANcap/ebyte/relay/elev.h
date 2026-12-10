/* lancap-relay: elevator status cache (RELAY_ELEV_PORT) */
#ifndef LANCAP_RELAY_ELEV_H
#define LANCAP_RELAY_ELEV_H
#include "flow.h"

struct elev_cache {
	int valid;
	unsigned char d[15];
	double at;
	unsigned char ttl;
	int df;
};

/* elevator: the wallpad's request is in fl->r.buf; answer it from the cache, or open the connection to the server */
void elev_decide(struct flow *fl);
/* a TCP segment on port pi (ip: its IP header, d/n: its payload): the server's status reply is kept */
void elev_seen(int pi, uint16_t sp, uint32_t dip, const unsigned char *ip, const unsigned char *d, size_t n);

#endif
