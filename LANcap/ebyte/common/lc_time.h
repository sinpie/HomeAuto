/* Clocks. Every timer uses the monotonic clock: the board starts with a wrong date and NTP moves it later. */
#ifndef LC_TIME_H
#define LC_TIME_H

/* "Long ago" for timers that have not fired yet: the monotonic clock starts near 0 at boot, so 0 would look recent. */
#define NEVER (-1000000000L)

long mono_s(void);    /* whole seconds of CLOCK_MONOTONIC (the Perl daemons' overridden time()) */
double mono_f(void);  /* CLOCK_MONOTONIC with fractions */
double real_f(void);  /* CLOCK_REALTIME with fractions (only to compare with kernel packet timestamps) */

#endif
