/* Wall clock and its synchronisation state (see wclock.h). */
#include "wclock.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/timex.h>
#include <time.h>

#ifdef LANCAP_TEST_HOOKS
static long long test_clock(int *has)
{
	static long long v;
	static struct timespec mt;
	static int ok;
	const char *p = getenv("LANCAP_TEST_CLOCK");
	struct stat st;
	*has = 0;
	if (!p || !*p || stat(p, &st) != 0)
		return 0;
	if (st.st_mtim.tv_sec != mt.tv_sec || st.st_mtim.tv_nsec != mt.tv_nsec) {
		FILE *f = fopen(p, "re");
		char b[32] = "";
		mt = st.st_mtim;
		ok = 0;
		if (f) {
			if (fgets(b, sizeof b, f))
				ok = 1;
			fclose(f);
		}
		v = ok ? atoll(b) : 0;
	}
	*has = ok;
	return v;
}
#endif

long long wall_now(void)
{
#ifdef LANCAP_TEST_HOOKS
	int has;
	long long t = test_clock(&has);
	if (has)
		return t;
#endif
	return (long long)time(NULL);
}

int wall_synced(void)
{
#ifdef LANCAP_TEST_HOOKS
	const char *e = getenv("LANCAP_TEST_SYNCED");
	if (e && *e)
		return !strcmp(e, "1");
#endif
	struct timex tx;
	memset(&tx, 0, sizeof tx);
	int r = adjtimex(&tx);
	return r >= 0 && r != TIME_ERROR && !(tx.status & STA_UNSYNC);
}

long long wall_epoch(void)
{
	return wall_synced() ? wall_now() : 0;
}
