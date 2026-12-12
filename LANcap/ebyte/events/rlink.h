/* The broker (lancap-relay) link: its state file, its control socket for the calls (INTERCOM_RELAY.md §10, §12). */
#ifndef EV_RLINK_H
#define EV_RLINK_H
#include "../common/buf.h"
#include <stdint.h>

extern int LINKS_MAYBE;
void rlink_init(void);
int links_on(void);               /* lancap-relay ends the wallpad's TCP connections itself (checked once a second) */
const char *call_links(void);     /* the relay's control socket while it carries the call port, else "" */
int lk_open(void);
int lk_fd(void);
int lk_send(const char *line);
int lk_send_bin(const void *d, size_t n);   /* one datagram as it is (CCTVPIC: a text head line, then bytes) */
void lk_read(void);
uint64_t lk_next_id(void);
int lk_ep_has(const char *ck);    /* the broker is the endpoint of this call */
const char *lk_ep_kind(const char *ck);   /* own | template | - from its EP line, "" = not an endpoint call */
int lk_status_ask(void);          /* STATUS to the relay: 1 = asked */
int lk_status_done(void);         /* its "STATUS end" came */
void lk_status_text(struct buf *o);   /* the answer as "relay status: ..." lines (then forgotten) */

#endif
