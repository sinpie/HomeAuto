/* Shared settings (header of lancap-events "Shared settings"). Not secret, but a home location: root only like
 * learned.conf, never committed. Written only when a value changed. */
#include "settings.h"
#include "ev.h"
#include "padlink.h"
#include "persist.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char settings_file[512];
static struct { char k[17], v[49]; } S[8];
static int NS;

void settings_init(void)
{
	snprintf(settings_file, sizeof settings_file, "%s", cfg_or("SETTINGS_FILE", "/var/lib/lancap/settings.conf"));
}

/* -?\d{1,3}(?:\.\d{1,8})? at s; returns the length matched (0 = none) and the value */
static size_t num(const char *s, double *v)
{
	size_t i = 0, d;
	if (s[i] == '-')
		i++;
	for (d = 0; s[i] >= '0' && s[i] <= '9' && d < 3; i++, d++)
		;
	if (!d)
		return 0;
	if (s[i] == '.' && s[i + 1] >= '0' && s[i + 1] <= '9') {
		size_t j = i + 1;
		for (d = 0; s[j] >= '0' && s[j] <= '9' && d < 8; j++, d++)
			;
		i = j;
	}
	*v = atof(s);
	return i;
}

static int loc_ok(const char *v)   /* ^(num)\|(num)$, |lat| <= 90, |lon| <= 180 */
{
	double a, b;
	size_t n = num(v, &a), m;
	if (!n || v[n] != '|')
		return 0;
	m = num(v + n + 1, &b);
	if (!m)
		return 0;
	const char *e = v + n + 1 + m;
	if (!(*e == 0 || (e[0] == '\n' && e[1] == 0)))
		return 0;
	return (a < 0 ? -a : a) <= 90 && (b < 0 ? -b : b) <= 180;
}

static int egoal_ok(const char *v)   /* the household's monthly energy goals (Android tab, 2026-12-11): 5 x 0..9999, 0 = none */
{
	for (int i = 0; i < 5; i++) {
		int d = 0;
		while (*v >= '0' && *v <= '9' && d < 5) {
			v++;
			d++;
		}
		if (!d || d > 4 || *v != (i < 4 ? '|' : 0))
			return 0;
		if (i < 4)
			v++;
	}
	return 1;
}

static int setting_ok(const char *k, const char *v)
{
	size_t n = strlen(v);
	if (n && v[n - 1] == '\n')
		n--;
	char t[64];
	if (n >= sizeof t)
		return 0;
	memcpy(t, v, n);
	t[n] = 0;
	if (!strcmp(k, "loc"))
		return loc_ok(v);
	if (!strcmp(k, "egoal"))
		return egoal_ok(t);
	return 0;
}

static int find(const char *k)
{
	int i;
	for (i = 0; i < NS; i++)
		if (!strcmp(S[i].k, k))
			return i;
	return -1;
}

static void set(const char *k, const char *v)
{
	int i = find(k);
	if (i < 0) {
		if (NS == 8)
			return;
		i = NS++;
		snprintf(S[i].k, sizeof S[i].k, "%s", k);
	}
	snprintf(S[i].v, sizeof S[i].v, "%s", v);
}

static int by_key(const void *a, const void *b)
{
	return strcmp(((const char *)a), ((const char *)b));
}

static void sort_keys(void)
{
	qsort(S, (size_t)NS, sizeof S[0], by_key);
}

static int settings_line(char *l, void *ctx)   /* ^([a-z]{1,16})=(\S{1,48})\s*$ */
{
	(void)ctx;
	char *e = strchr(l, '=');
	size_t kl = e ? (size_t)(e - l) : 0;
	if (!e || kl < 1 || kl > 16)
		return 0;
	for (size_t i = 0; i < kl; i++)
		if (l[i] < 'a' || l[i] > 'z')
			return 0;
	char *v = e + 1, *p = v;
	while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\f' && *p != '\v')
		p++;
	size_t vl = (size_t)(p - v);
	if (vl < 1 || vl > 48)
		return 0;
	for (char *q = p; *q; q++)
		if (!(*q == ' ' || *q == '\t' || *q == '\r' || *q == '\f' || *q == '\v'))
			return 0;
	*e = 0;
	*p = 0;
	if (setting_ok(l, v))
		set(l, v);
	else
		logmsg("settings: ignoring a bad line for '%s' in %s", l, settings_file);
	return 0;
}

void load_settings(void)
{
	if (read_lines(settings_file, settings_line, NULL) < 0)
		return;
	sort_keys();
	if (NS) {
		struct buf b = { 0 };
		for (int i = 0; i < NS; i++) {
			if (i)
				buf_adds(&b, ",");
			buf_adds(&b, S[i].k);
		}
		logmsg("settings loaded: %s", buf_cstr(&b));
		buf_free(&b);
	}
}

void settings_tick(void)   /* stored values to panels that connected 1-2 s ago */
{
	struct conn *list[CONN_SNAP];
	int n = conns_snapshot(list), i, j;
	char l[96];
	for (i = 0; i < n; i++) {
		struct conn *c = list[i];
		if (!c->set_due_on || c->set_due > mono_s())
			continue;
		c->set_due_on = 0;
		for (j = 0; j < NS; j++) {
			if (have_get(c, S[j].k, NULL))   /* it sent its own value or got a newer one in the meantime */
				continue;
			have_set(c, S[j].k, S[j].v);
			snprintf(l, sizeof l, "SET|%s|%s", S[j].k, S[j].v);
			send_to(c, l);
		}
	}
}

void setting_from(struct conn *c, const char *k, const char *v)
{
	struct conn *list[CONN_SNAP];
	int n, i, sent = 0;
	char l[96];
	if (!setting_ok(k, v)) {
		ST.set_bad++;
		logmsg("SET from %s: '%s' not allowed or bad value (ignored)", c->peer, k);
		return;
	}
	ST.sets++;
	have_set(c, k, v);   /* what this panel has: its own value is not sent back */
	i = find(k);
	if (i >= 0 && !strcmp(S[i].v, v))   /* nothing new: nothing to send or save */
		return;
	set(k, v);
	sort_keys();
	snprintf(l, sizeof l, "SET|%s|%s", k, v);
	n = conns_snapshot(list);
	for (i = 0; i < n; i++) {
		if (list[i] == c)
			continue;
		have_set(list[i], k, v);
		if (send_to(list[i], l))
			sent++;
	}
	logmsg("setting %s changed by %s -> %d other panel(s)", k, c->peer, sent);
	struct buf b = { 0 };
	for (i = 0; i < NS; i++)
		buf_addf(&b, "%s=%s\n", S[i].k, S[i].v);
	save_file(settings_file, (const char *)BUF_D(&b), b.len, "settings");
	buf_free(&b);
}

void settings_status(struct buf *out)
{
	int i;
	if (!NS) {
		buf_adds(out, "none");
		return;
	}
	for (i = 0; i < NS; i++)
		buf_addf(out, "%s%s=%s", i ? ", " : "", S[i].k, S[i].v);
}
