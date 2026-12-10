/* log.c: see log.h. */
#include "log.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>

int logmsg(const char *fmt, ...)
{
	char line[1024];
	int n = snprintf(line, sizeof line, "lancap-wifi: ");
	va_list ap;
	va_start(ap, fmt);
	int m = vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
	va_end(ap);
	if (m < 0)
		m = 0;
	if ((size_t)(n + m) > sizeof line - 2)
		m = (int)(sizeof line - 2) - n;   /* truncated (no line here is that long) */
	n += m;
	line[n++] = '\n';
	for (int off = 0; off < n;) {
		ssize_t w = write(2, line + off, (size_t)(n - off));
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return 0;
		off += (int)w;
	}
	return 1;
}
