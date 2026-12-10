/* clock.h: whole seconds for the timers (monotonic) and the state file (wall clock), and the loop's sleeps.
 * The tests (wifi/tests) link their own clock.c: virtual time that the sleeps advance. */
#ifndef LW_CLOCK_H
#define LW_CLOCK_H

#include <stdint.h>

/* Monotonic seconds plus a large offset, so "0" (the Perl version's never/long ago) is always far in the past. */
#define CLOCK_OFFSET 1000000000LL

int64_t clock_now(void);
int64_t clock_wall(void);        /* time(): the state file's AT= only */
void clock_sleep_ms(int ms);     /* returns early when a signal arrives (as Perl's sleep and select do) */

#endif
