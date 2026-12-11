/* lancap-relay: the broker's look at every frame */
#ifndef LANCAP_RELAY_BROKER_H
#define LANCAP_RELAY_BROKER_H
#include "util.h"

int is_splice_port(int p);
void broker_carrier_tick(void);   /* once a second: link changes (a cable moved) */
int broker_frame(int pi, const unsigned char *f, size_t len);   /* 1: the broker took it (not to be forwarded) */

#endif
