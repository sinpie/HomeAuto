#define _POSIX_C_SOURCE 200809L
#include "log.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *prog = "lancap";

void log_init(const char *p)
{
	prog = p;
}

static void put(const char *s, size_t n)
{
	while (n) {
		ssize_t w = write(2, s, n);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return;
		}
		s += w;
		n -= (size_t)w;
	}
}

void log_raw(const char *s)
{
	int e = errno;
	put(s, strlen(s));
	errno = e;
}

void logmsg(const char *fmt, ...)
{
	char st[4096], *b = st;
	size_t pl = strlen(prog);
	int e = errno, n;
	va_list ap;
	va_start(ap, fmt);
	n = vsnprintf(st + pl + 2, sizeof st - pl - 3, fmt, ap);
	va_end(ap);
	if (n < 0) {
		errno = e;
		return;
	}
	if ((size_t)n >= sizeof st - pl - 3) {   /* long line (hex dumps): built on the heap */
		b = malloc(pl + 3 + (size_t)n + 1);
		if (!b) {
			errno = e;
			return;
		}
		va_start(ap, fmt);
		vsnprintf(b + pl + 2, (size_t)n + 1, fmt, ap);
		va_end(ap);
	}
	memcpy(b, prog, pl);
	b[pl] = ':';
	b[pl + 1] = ' ';
	b[pl + 2 + n] = '\n';
	put(b, pl + 3 + (size_t)n);
	if (b != st)
		free(b);
	errno = e;
}
