/* lancap-relay: learned set, address guard, state file */
#ifndef LANCAP_RELAY_LEARNED_H
#define LANCAP_RELAY_LEARNED_H
#include "util.h"

int splice_active(void);
void state_update(void);
void load_learned(int force);
void guard(const char *why);

#endif
