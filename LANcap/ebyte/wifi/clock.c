/* clock.c: see clock.h. */
#include "clock.h"

#include <time.h>

int64_t clock_now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec + CLOCK_OFFSET;
}

int64_t clock_wall(void)
{
	return (int64_t)time(NULL);
}

void clock_sleep_ms(int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
	nanosleep(&ts, NULL);   /* not resumed after a signal */
}
