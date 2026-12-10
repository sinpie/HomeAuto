/* lancap-relay: one TCP leg of a broker link */
#ifndef LANCAP_RELAY_TCP_H
#define LANCAP_RELAY_TCP_H
#include "flow.h"

struct leg *other(struct flow *fl, struct leg *l);
uint16_t window_for(struct flow *fl, struct leg *l);   /* what this peer may still send: room in the other leg's buffer */
void send_ack(struct flow *fl, struct leg *l);
void arm(struct leg *l);
void send_syn(struct flow *fl, struct leg *l);
void open_leg(struct flow *fl, struct leg *l, uint32_t iss, int synack);
void output(struct flow *fl, struct leg *l);         /* data, then FIN, as far as the peer's window allows */
void rst_leg(struct leg *l);

#endif
