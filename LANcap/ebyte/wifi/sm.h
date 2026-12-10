/* sm.h: the state machine (sta -> setup after SETUP_AFTER s without the home network; setup -> try after
 * SETUP_AP_SEC s, longer while a pad is joined, at most ap_max s in one go; try -> sta when joined, else setup). */
#ifndef LW_SM_H
#define LW_SM_H

#include "wifi.h"

/* The setup network now, for sec s (sectext: sec as it is to be logged). 0 when it could not be opened (then sta). */
int ap_on(struct wifi *w, long long sec, const char *sectext, const char *why);
/* Back to the home network(s), judged after STA_TRY s; first: a network id tried alone first (NULL: all). */
void sta_on(struct wifi *w, const char *why, const char *first);
/* Why the try failed, from the status reading s that found the home network not joined:
 * no_dhcp | wrong_key | not_found | timeout. */
const char *fail_reason(struct wifi *w, const struct kvlist *s);

/* Start (after the command file was removed): our networks out, the state named. */
void sm_start(struct wifi *w);
/* One periodic check at t (gated: every 10 s in sta, 5 s in setup, 2 s in try; every second with FAST). */
void sm_tick(struct wifi *w, int64_t t);
/* Stop / "lancap-wifi cleanup": setup network out, home network back, state file removed; logs tail. */
void sm_finish(struct wifi *w, const char *tail);

#endif
