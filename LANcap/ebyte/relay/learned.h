/* lancap-relay: learned set, address guard, state file */
#ifndef LANCAP_RELAY_LEARNED_H
#define LANCAP_RELAY_LEARNED_H
#include "util.h"

int splice_active(void);
void state_update(void);
void load_learned(int force);
enum { GUARD_SELF = 1, GUARD_OTHER = 2 };
void guard(const char *why, int kind);
void guard_seen_good(void);
void guard_tick(double t);

#endif
