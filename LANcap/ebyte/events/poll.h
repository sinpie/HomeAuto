/* Elevator status poll and CALL (header of lancap-events "elevator status poll"; user-approved READ-ONLY status
 * query and the call request, nothing else). */
#ifndef EV_POLL_H
#define EV_POLL_H

#include <stdint.h>

struct conn;
struct seg;
extern int POLL_ON, POLL_SEC, POLL_FAST, POLL_HOLD, POLL_VIEW, PBASE, CALL_ON;
extern long POLL_NEXT;
extern char POLL_OFF[200];   /* "" = not switched off */

void poll_init(void);
int poll_interval(void);
void poll_fresh_data(void);          /* the learned set changed: "failures in a row" no longer holds */
void poll_check_port(int sport);     /* the wallpad's own source port inside the poll range: poll off */
const char *poll_mode(void);
void poll_tick(void);
void on_poll_pkt(struct seg *t);
void call_request(struct conn *c, char d);
int call_waiters_n(void);
int call_pending(char *d);
int call_on_its_way(char *d);

int poll_idle(void);       /* no poll or call connection open */
uint32_t poll_isn(void);   /* a connection's first sequence number (rises with time: TIME_WAIT on the server) */
int poll_take_port(void);  /* the next source port of the range (pages.c uses the same range) */

#endif
