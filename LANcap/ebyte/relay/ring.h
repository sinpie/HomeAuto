/* lancap-relay: the ring sound to the lobby station (relay/ringback.h) */
#ifndef LANCAP_RELAY_RING_H
#define LANCAP_RELAY_RING_H
#include "ep.h"

void ep_ring(struct cx *x, double t);
int ep_ringing(void);   /* a call is ringing: the main loop wakes every 10 ms */

#endif
