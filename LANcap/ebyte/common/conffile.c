#define _POSIX_C_SOURCE 200809L
#include "conffile.h"
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *conf_get(const struct conf *c, const char *k)
{
	int i;
	for (i = 0; i < c->n; i++)
		if (!strcmp(c->a[i].k, k))
			return c->a[i].v;
	return NULL;
}

void conf_set(struct conf *c, const char *k, const char *v)
{
	int i;
	for (i = 0; i < c->n; i++)
		if (!strcmp(c->a[i].k, k)) {
			free(c->a[i].v);
			c->a[i].v = strdup(v);
			return;
		}
	struct conf_kv *a = realloc(c->a, sizeof *a * (size_t)(c->n + 1));
	if (!a)
		abort();
	c->a = a;
	c->a[c->n].k = strdup(k);
	c->a[c->n].v = strdup(v);
	c->n++;
}

int read_lines(const char *path, int (*cb)(char *line, void *ctx), void *ctx)
{
	FILE *f = fopen(path, "re");
	char *l = NULL;
	size_t cap = 0;
	ssize_t n;
	if (!f)
		return -1;
	while ((n = getline(&l, &cap, f)) >= 0) {
		if (n && l[n - 1] == '\n')
			l[n - 1] = 0;
		if (cb(l, ctx))
			break;
	}
	free(l);
	fclose(f);
	return 0;
}

char *read_file(const char *path, long *len)
{
	FILE *f = fopen(path, "re");
	char *b = NULL;
	size_t n = 0, cap = 0, r;
	if (!f)
		return NULL;
	for (;;) {
		if (cap - n < 4096) {
			cap = cap ? cap * 2 : 8192;
			char *q = realloc(b, cap + 1);
			if (!q) {
				free(b);
				fclose(f);
				return NULL;
			}
			b = q;
		}
		r = fread(b + n, 1, cap - n, f);
		n += r;
		if (r == 0)
			break;
	}
	int err = ferror(f);
	fclose(f);
	if (err) {
		free(b);
		return NULL;
	}
	b[n] = 0;
	if (len)
		*len = (long)n;
	return b;
}

static int perl_space(int c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static int conf_line(char *l, void *ctx)
{
	struct conf *c = ctx;
	char *p = l, *k, *v;
	while (perl_space((unsigned char)*p))
		p++;
	k = p;
	while ((*p >= 'A' && *p <= 'Z') || *p == '_')
		p++;
	if (p == k || *p != '=')
		return 0;
	*p++ = 0;
	/* ("?)([^"#\s]*)\2: quoted first; if the closing quote does not follow, the value is the empty run before the quote */
	if (*p == '"') {
		char *q = p + 1;
		while (*q && *q != '"' && *q != '#' && !perl_space((unsigned char)*q))
			q++;
		if (*q == '"') {
			*q = 0;
			conf_set(c, k, p + 1);
		} else {
			conf_set(c, k, "");
		}
		return 0;
	}
	v = p;
	while (*p && *p != '"' && *p != '#' && !perl_space((unsigned char)*p))
		p++;
	*p = 0;
	conf_set(c, k, v);
	return 0;
}

int conf_load(struct conf *c, const char *path)
{
	return read_lines(path, conf_line, c);
}

long perl_num(const char *s)
{
	long long v = 0;   /* 64 bits also on the 32-bit board; held at 1e11 (far above any value used) */
	int neg = 0;
	if (!s)
		return 0;
	while (perl_space((unsigned char)*s))
		s++;
	if (*s == '-' || *s == '+')
		neg = *s++ == '-';
	while (isdigit((unsigned char)*s) && v < 100000000000LL)
		v = v * 10 + (*s++ - '0');
	if (v > LONG_MAX)
		v = LONG_MAX;
	return (long)(neg ? -v : v);
}

int is_digits(const char *s)
{
	if (!s || !*s)
		return 0;
	for (; *s; s++)
		if (!isdigit((unsigned char)*s))
			return 0;
	return 1;
}
