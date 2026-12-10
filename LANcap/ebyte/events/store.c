/* State broker store (BROKER.md): the last confirmed value of every topic, ST lines for v2 panels, v1 event lines. */
#include "ev.h"
#include "padlink.h"
#include "poll.h"
#include <stdio.h>
#include <string.h>

struct stats ST;
const char *const TOPICS[NTOPIC] = { "elev", "call", "wallpad", "link", "wifi", "door", "car" };

static struct {
	int exists;
	char v[96];
	long chg, chk;
} S[NTOPIC];

int topic_idx(const char *t)
{
	int i;
	for (i = 0; i < NTOPIC; i++)
		if (!strcmp(TOPICS[i], t))
			return i;
	return -1;
}

const char *store_val(int t)
{
	return S[t].exists ? S[t].v : NULL;
}

/* topic => seconds after which a value no longer counts as known: the elevator for 3 poll intervals (+3 s for the
 * loop) after its last confirmation, the Wi-Fi signal 93 s; the other topics do not go stale */
static long stale_after(int t)
{
	if (t == T_ELEV)
		return 3L * poll_interval() + 3;
	if (t == T_WIFI)
		return 93;
	return 0;
}

void st_line(const char *t, char *out, size_t n)
{
	int i = topic_idx(t);
	if (i < 0 || !S[i].exists) {
		snprintf(out, n, "ST|%s|-|-|-", t);
		return;
	}
	long now = mono_s(), ac = now - S[i].chg, ak = now - S[i].chk, lim = stale_after(i);
	snprintf(out, n, "ST|%s|%s|%ld|%ld", t, (lim && ak > lim) ? "-" : S[i].v, ac, ak);
}

void push_topic(int t)
{
	char line[160];
	struct conn *list[CONN_SNAP];
	int have = 0, i, n = conns_snapshot(list);
	for (i = 0; i < n; i++) {
		struct conn *c = list[i];
		if (!c->v2 || (!c->subs_all && !(c->subs & (1u << t))))
			continue;
		if (!have) {
			st_line(TOPICS[t], line, sizeof line);
			have = 1;
		}
		send_to(c, line);
	}
}

int store_set(int t, const char *v, int every)
{
	long now = mono_s();
	if (!S[t].exists) {
		S[t].exists = 1;
		S[t].chg = now;
		S[t].chk = 0;
		S[t].v[0] = 0;
		S[t].exists = 2;   /* created, no value yet */
	}
	int changed = S[t].exists == 2 || strcmp(S[t].v, v) != 0;
	if (changed)
		S[t].chg = now;
	snprintf(S[t].v, sizeof S[t].v, "%s", v);
	S[t].exists = 1;
	S[t].chk = now;
	if (changed || every)
		push_topic(t);
	return changed;
}

/* ---- v1 events ---- */
static long v1_elev_at = NEVER;   /* when v1 panels last got a floor (ELEV with floor != 0) */
static struct {
	char kind[16];
	char line[96];
} last_logged[16];

void event(const char *line, const struct conn *except)
{
	int n = 0, i, k;
	char kind[16];
	if (!strncmp(line, "ELEV|", 5)) {
		const char *p = line + 5;
		if (*p == '-')
			p++;
		if (*p >= '1' && *p <= '9')
			v1_elev_at = mono_s();
	}
	struct conn *list[CONN_SNAP];
	int nl = conns_snapshot(list);   /* a send may drop a panel */
	for (i = 0; i < nl; i++)
		if (!list[i]->v2 && list[i] != except && send_to(list[i], line))
			n++;
	for (k = 0; k < 15 && line[k] >= 'A' && line[k] <= 'Z'; k++)
		kind[k] = line[k];
	kind[k] = 0;
	for (i = 0; i < 16 && last_logged[i].kind[0]; i++)
		if (!strcmp(last_logged[i].kind, kind))
			break;
	if (i < 16 && last_logged[i].kind[0] && !strcmp(last_logged[i].line, line))
		return;
	if (i < 16) {
		snprintf(last_logged[i].kind, sizeof last_logged[i].kind, "%s", kind);
		snprintf(last_logged[i].line, sizeof last_logged[i].line, "%s", line);
	}
	if (n)
		logmsg("event %s -> %d panel(s)", line, n);
	else
		logmsg("event %s%s", line, NCONNS ? "" : " (no pad connected, dropped)");
}

/* v1 panels cannot be told how old a value is: while the stored floor still counts as known, they get it again from
 * the store every 20 s (Wi-Fi only, never a server query). A stale value is not repeated. */
void v1_refresh(void)
{
	char l[160], line[64];
	int i, any = 0;
	if (mono_s() - v1_elev_at < 20)
		return;
	for (i = 0; i < NCONNS; i++)
		if (!CONNS[i]->v2)
			any = 1;
	if (!any)
		return;
	st_line("elev", l, sizeof l);
	/* ST|elev|<v>|..: v must be ^(-?\d+),(-?\d)$ */
	char *v = l + strlen("ST|elev|"), *e = strchr(v, '|');
	if (!e)
		return;
	*e = 0;
	char *p = v;
	if (*p == '-')
		p++;
	if (*p < '0' || *p > '9')
		return;
	while (*p >= '0' && *p <= '9')
		p++;
	if (*p != ',')
		return;
	char *d = p + 1, *q = d;
	if (*q == '-')
		q++;
	if (*q < '0' || *q > '9' || q[1])
		return;
	*p = 0;
	snprintf(line, sizeof line, "ELEV|%s|%s|0", v, d);
	event(line, NULL);
}
