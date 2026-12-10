/* check.h: a tiny test harness for wifi/tests. */
#ifndef LW_CHECK_H
#define LW_CHECK_H

#include <stdio.h>

extern int check_fails, check_count;

#define CHECK(cond, ...)                                                                                              \
	do {                                                                                                          \
		check_count++;                                                                                        \
		if (!(cond)) {                                                                                        \
			check_fails++;                                                                                \
			printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                   \
			printf(__VA_ARGS__);                                                                          \
			printf("\n");                                                                                 \
		}                                                                                                     \
	} while (0)

#define CHECK_DONE(name)                                                                                              \
	(printf("%s: %d checks, %d failed\n", (name), check_count, check_fails), check_fails ? 1 : 0)

#endif
