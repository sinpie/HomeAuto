/* Complex-server pages (user approval 2026-12-10: read-only HTTP GETs to the complex server as the wallpad, on a
 * pad's request, plus a periodic sample of the current month's energy page). See pages.c for the lines. */
#ifndef EV_PAGES_H
#define EV_PAGES_H
#include <stddef.h>

struct conn;
struct seg;

void pages_init(void);
int pages_on(void);        /* SERVER_PAGES=1 */
int elog_on(void);         /* ENERGY_POLL_MIN > 0 */
int pages_cmd(struct conn *c, const char *s, size_t n);   /* 1 = the line was ENERGY|, NOTICE|, ELOG| or EDAY| */
void pages_tick(void);
void pages_flush(void);    /* at exit: what is still to be saved */
void pages_status(char *o, size_t n);
void pages_quit(void);     /* the reply filter goes */
void pages_pkt(const struct seg *t);           /* apartment port: a segment from port 80 of a server */
void pages_wallpad_syn(const struct seg *t);   /* wallpad port: the wallpad opens port 80 (its server) */
int pages_busy(void);      /* a page connection is open */
void pages_abort(const char *why);   /* cut it (an elevator call goes first) */
/* a GET of another module (CCTV) on the same connection, as the wallpad: the request bytes exactly as they go, to host
 * port 80, no whole answer in tmo seconds = "timeout". cb gets ok, the reason when not ok (off, busy, server, timeout,
 * parse), the status, the raw answer and its body (valid only during the call). 1 = queued (cb comes later) */
typedef void (*pages_raw_cb)(int ok, const char *why, int status, const unsigned char *raw, size_t rawn,
                             const unsigned char *body, size_t bodyn, int tag);
int pages_raw(const char *host, const char *req, double tmo, pages_raw_cb cb, int tag);
const char *pages_raw_blocked(const char **code);   /* "" = a request can go now, else why not (code: off/busy/server) */
int pages_raw_wait_ms(void);           /* a queued raw request starts in this many ms (-1 = none waiting) */
void pages_kick(void);                 /* start a queued raw request now if the connection is free */

#endif
