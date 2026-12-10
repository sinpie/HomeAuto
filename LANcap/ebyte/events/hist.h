/* Call history (2026-12-10): the last 200 lobby visits and car arrivals, kept in HIST_FILE (written like the
 * templates: when no call is on, at most every 10 s). Epoch 0 = the clock was not synchronised then.
 *   pad -> LANcap  HIST|<since epoch>
 *   LANcap -> pad  HIST|V|<epoch>|<station>|<miss|talk|open>|<wallpad|panel|->|<caller ip|->   oldest first
 *                  HIST|C|<epoch>|<in|?>|<4 digits>
 *                  HIST|END|<count>
 * Entries with epoch >= since; epoch-0 entries only when since is 0. Only to the asking pad, through its queue. */
#ifndef EV_HIST_H
#define EV_HIST_H

struct conn;
#define HIST_MAX 200

void hist_init(void);
void hist_visit(long long epoch, const char *station, const char *outcome, const char *by, const char *ip);
void hist_car(const char *kind, const char *plate);
void hist_tick(void);         /* the deferred save */
void hist_flush(void);        /* at exit */
void hist_cmd(struct conn *c, const char *since);
int hist_count(void);

#endif
