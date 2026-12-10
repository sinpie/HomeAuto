/* Pad protocol additions (2026-12-10, agreed with both pad sessions; additive, old pads ignore them):
 *   CAPS|1|<list>               right after the first PING: what this LANcap offers (relay, video, hist, stat, door2,
 *                               anycall, energy, notice, elog, eday)
 *   CALLER|<station>|<ip>       right after every DOOR|ring (station may be ?, ip - when unknown)
 *   DOOR|idle  or  DOOR|ring|<st> / DOOR|talk|<st>|<by> + CALLER    once after connecting (the call now)
 *   STAT|<uptime s>|<wallpad 0/1>|<broker 0/1/->   on connect and when the wallpad or broker field changes
 * and the queue for long replies (HIST, ELOG, NOTICE ...): lines wait in the panel's own queue and are sealed only as
 * its socket takes them, so a healthy pad is never dropped for them and other pads' lines are never held up. */
#ifndef EV_PADX_H
#define EV_PADX_H

struct conn;

void padx_caps(struct conn *c);            /* CAPS (right after the first PING) */
void padx_connected(struct conn *c);       /* the call now, STAT (after the old first lines) */
void padx_caller(void);                    /* CALLER for the call that rings now (after DOOR|ring) */
void padx_tick(void);                      /* STAT when a field changed */
/* lines that belong together (sent back to back); 0 = the queue is full (nothing queued) */
int queue_lines(struct conn *c, const char *const *lines, int n);
int queue_line(struct conn *c, const char *line);
void conn_pump(struct conn *c);            /* move queued lines to the socket as it takes them */
int conn_wants_out(const struct conn *c);  /* something to write */

#endif
