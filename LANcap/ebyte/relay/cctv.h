/* lancap-relay: the wallpad's CCTV screen answered from lancap-events' pictures (cctv.c) */
#ifndef LANCAP_RELAY_CCTV_H
#define LANCAP_RELAY_CCTV_H
#include "flow.h"

int cctv_index(uint32_t ip);                       /* a camera server (network order): its channel - 1, else -1 */
void cctv_decide(struct flow *fl);                 /* the wallpad's request is in fl->r.buf: answer, wait, or pass on */
void cctv_refill(struct flow *fl);                 /* more of a picture into the wallpad's buffer */
void cctv_picture(const unsigned char *m, size_t n);   /* CCTVPIC from lancap-events */
void cctv_flow_free(struct flow *fl);

#endif
