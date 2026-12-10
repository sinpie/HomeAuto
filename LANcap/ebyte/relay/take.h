/* lancap-relay: call takeover by lancap-events (INTERCOM_RELAY.md §10) */
#ifndef LANCAP_RELAY_TAKE_H
#define LANCAP_RELAY_TAKE_H
#include "flow.h"

void tp_feed(struct leg *l, const unsigned char *d, size_t n);
size_t tp_to_end(struct leg *l, const unsigned char *d, size_t n);   /* bytes of d that finish the current message */
int take_ack_track(struct flow *fl, int id, int fin);
void take_try(struct flow *fl);

#endif
