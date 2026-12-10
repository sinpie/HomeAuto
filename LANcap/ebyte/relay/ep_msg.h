/* lancap-relay: the lobby call endpoint's messages */
#ifndef LANCAP_RELAY_EP_MSG_H
#define LANCAP_RELAY_EP_MSG_H
#include "ep.h"

size_t ep_fill(const struct cx *x, int k, unsigned char *o);
int ep_ras(const struct cx *x, int k, uint16_t seq, int pi);
int ep_is(const struct cx *x, int k, const unsigned char *m, size_t n, size_t tail);
int ep_put(struct leg *l, const unsigned char *m, size_t n);
int ep_msg(struct cx *x, struct leg *l, int k, long last);
void ep_msg_w(struct cx *x, int k, long last);
int msd_master(uint32_t local, uint32_t remote);
#define MSD_ACK(receiver_master) ((receiver_master) ? 0x80 : 0xa0)   /* MSDAck tells the receiver its role */
long msd_any(const struct cx *x, int k, const unsigned char *m, size_t n);
int q931_type(const unsigned char *m, size_t n);
int ep_ras_wallpad(const unsigned char *pl, size_t n);
int ep_ras_reply(const unsigned char *pl, size_t n);

#endif
