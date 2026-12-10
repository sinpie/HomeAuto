/* net_parse.c: see net_parse.h. */
#include "net_parse.h"
#include "text.h"

#include <string.h>

static const char *find(const char *s, size_t len, size_t from, const char *pat)
{
	size_t pn = strlen(pat);
	for (size_t i = from; i + pn <= len; i++)
		if (memcmp(s + i, pat, pn) == 0)
			return s + i;
	return NULL;
}

int iw_type(const char *out, size_t len, const char **type, size_t *tn)
{
	for (const char *p = find(out, len, 0, "type "); p; p = find(out, len, (size_t)(p - out) + 1, "type ")) {
		if (p > out && is_word((unsigned char)p[-1]))
			continue;
		const char *v = p + 5, *e = v;
		while (e < out + len && !is_space((unsigned char)*e))
			e++;
		if (e > v) {
			*type = v;
			*tn = (size_t)(e - v);
			return 1;
		}
	}
	return 0;
}

int iw_has_station(const char *out, size_t len)
{
	for (const char *p = find(out, len, 0, "Station "); p; p = find(out, len, (size_t)(p - out) + 1, "Station "))
		if (p == out || p[-1] == '\n')
			return 1;
	return 0;
}

int ip_has_setup_addr(const char *out, size_t len)
{
	return find(out, len, 0, "inet 10.77.0.1/") != NULL;
}
