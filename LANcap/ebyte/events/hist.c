/* Call history: lobby visits and car arrivals (see hist.h). */
#include "hist.h"
#include "door.h"
#include "elev.h"
#include "ev.h"
#include "irelay.h"
#include "padlink.h"
#include "padx.h"
#include "persist.h"
#include "wclock.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct hent {
	char kind;          /* V visit, C car */
	long long epoch;
	char a[17], b[8], c[8], d[16];   /* V: station, outcome, by, ip;  C: in|?, plate */
};
static struct hent H[HIST_MAX];
static int nh, dirty;
static long saved_at = NEVER;
static char hist_file[512];

int hist_count(void) { return nh; }

static int okw(const char *s, size_t max, const char *extra)   /* [0-9A-Za-z_] and extra, 1..max */
{
	size_t n = strlen(s);
	if (!n || n > max)
		return 0;
	for (size_t i = 0; i < n; i++)
		if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') || s[i] == '_' ||
		      strchr(extra, s[i])))
			return 0;
	return 1;
}

static void add(const struct hent *e)
{
	if (nh == HIST_MAX) {
		memmove(H, H + 1, sizeof *H * (HIST_MAX - 1));
		nh--;
	}
	H[nh++] = *e;
}

static int load_line(char *l, void *ctx)
{
	(void)ctx;
	struct hent e;
	char a[32], b[32], c[32], d[32];
	memset(&e, 0, sizeof e);
	if (sscanf(l, "V %lld %31s %31s %31s %31s", &e.epoch, a, b, c, d) == 5 && okw(a, 16, "?") &&
	    (!strcmp(b, "miss") || !strcmp(b, "talk") || !strcmp(b, "open")) && (!strcmp(c, "wallpad") || !strcmp(c, "panel") || !strcmp(c, "-")) &&
	    okw(d, 15, ".-") && e.epoch >= 0) {
		e.kind = 'V';
		snprintf(e.a, sizeof e.a, "%s", a);
		snprintf(e.b, sizeof e.b, "%s", b);
		snprintf(e.c, sizeof e.c, "%s", c);
		snprintf(e.d, sizeof e.d, "%s", d);
		add(&e);
	} else if (sscanf(l, "C %lld %31s %31s", &e.epoch, a, b) == 3 && (!strcmp(a, "in") || !strcmp(a, "?")) && strlen(b) == 4 &&
		   okw(b, 4, "?") && e.epoch >= 0) {
		e.kind = 'C';
		snprintf(e.a, sizeof e.a, "%s", a);
		snprintf(e.b, sizeof e.b, "%s", b);
		add(&e);
	}
	return 0;
}

void hist_init(void)
{
	const char *s = cfg("HIST_FILE");
	if (s && *s) {
		snprintf(hist_file, sizeof hist_file, "%s", s);
	} else {   /* next to the learned set */
		const char *sl = strrchr(LEARN_FILE, '/');
		size_t dl = sl ? (size_t)(sl - LEARN_FILE + 1) : 0;
		snprintf(hist_file, sizeof hist_file, "%.*shistory.conf", (int)dl, LEARN_FILE);
	}
	nh = 0;
	read_lines(hist_file, load_line, NULL);
	if (nh)
		logmsg("history: %d entries from %s", nh, hist_file);
}

void hist_visit(long long epoch, const char *station, const char *outcome, const char *by, const char *ip)
{
	struct hent e;
	memset(&e, 0, sizeof e);
	e.kind = 'V';
	e.epoch = epoch;
	snprintf(e.a, sizeof e.a, "%s", okw(station, 16, "?") ? station : "?");
	snprintf(e.b, sizeof e.b, "%s", outcome);
	snprintf(e.c, sizeof e.c, "%s", by && *by ? by : "-");
	snprintf(e.d, sizeof e.d, "%s", ip && okw(ip, 15, ".") ? ip : "-");
	add(&e);
	dirty = 1;
}

void hist_car(const char *kind, const char *plate)
{
	struct hent e;
	memset(&e, 0, sizeof e);
	e.kind = 'C';
	e.epoch = wall_epoch();
	snprintf(e.a, sizeof e.a, "%s", !strcmp(kind, "in") ? "in" : "?");
	for (int i = 0; i < 4; i++)   /* the plate's 4 digits (anything else: ?) */
		e.b[i] = plate[i] >= '0' && plate[i] <= '9' ? plate[i] : '?';
	add(&e);
	dirty = 1;
}

static void write_now(void)
{
	struct buf o = { 0 };
	buf_adds(&o, "# lancap-events call history (last 200 visits and car arrivals; epoch 0 = clock not synchronised)\n");
	for (int i = 0; i < nh; i++)
		if (H[i].kind == 'V')
			buf_addf(&o, "V %lld %s %s %s %s\n", H[i].epoch, H[i].a, H[i].b, H[i].c, H[i].d);
		else
			buf_addf(&o, "C %lld %s %s\n", H[i].epoch, H[i].a, H[i].b);
	save_file(hist_file, (const char *)BUF_D(&o), o.len, "history");
	buf_free(&o);
	dirty = 0;
	saved_at = mono_s();
}

void hist_tick(void)
{
	if (!dirty || DOOR.on || relay_busy() || mono_s() - saved_at < 10)
		return;
	write_now();
}

void hist_flush(void)
{
	if (dirty)
		write_now();
}

void hist_cmd(struct conn *c, const char *since_s)
{
	long long since = atoll(since_s);
	char l[96];
	int n = 0;
	for (int i = 0; i < nh; i++) {
		const struct hent *e = &H[i];
		if (e->epoch < since || (since > 0 && e->epoch == 0))
			continue;
		if (e->kind == 'V')
		{   /* the kind last (8 fields); the caller's address gives way when the line would pass 63 bytes */
			int k = snprintf(l, sizeof l, "HIST|V|%lld|%s|%s|%s|%s|%s", e->epoch, e->a, e->b, e->c, e->d, door_kind(e->a));
			if (k > 63)
				snprintf(l, sizeof l, "HIST|V|%lld|%s|%s|%s|-|%s", e->epoch, e->a, e->b, e->c, door_kind(e->a));
		}
		else
			snprintf(l, sizeof l, "HIST|C|%lld|%s|%s", e->epoch, e->a, e->b);
		if (!queue_line(c, l))
			break;
		n++;
	}
	snprintf(l, sizeof l, "HIST|END|%d", n);
	queue_line(c, l);
}
