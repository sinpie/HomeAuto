/* Pad protocol additions and the queue for long replies (see padx.h). */
#include "padx.h"
#include "elev.h"
#include "crypto.h"
#include "door.h"
#include "ev.h"
#include "padlink.h"
#include "pages.h"
#include "rs485.h"
#include "rlink.h"
#include "video.h"
#include "wallpad.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The queue: records [2 bytes length][lines joined by "\n"]; a record is moved to the socket whole once the panel's
 * sealed bytes not yet taken by its socket are below LOW (so one record never splits around another line, and the
 * send queue limit of send_to is never near for a pad that reads). */
#define LOW 2048
#define QMAX (160 * 1024)

int queue_lines(struct conn *c, const char *const *lines, int n)
{
	size_t len = 0;
	int i;
	if (!conn_live(c) || n <= 0)
		return 0;
	for (i = 0; i < n; i++) {
		size_t l = strlen(lines[i]);
		if (l > 63 || memchr(lines[i], '\n', l)) {
			logmsg("line too long, not sent: %s", lines[i]);
			return 0;
		}
		len += l + 1;
	}
	/* the last kB is kept for the closing line of a reply (…|END|n, NOTICE|BEND): a full queue drops lines in the middle,
	 * counted in n, but never the end the pad waits for (review 2026-12-11) */
	int end = n == 1 && (strstr(lines[0], "|END|") || strstr(lines[0], "|BEND|") || strstr(lines[0], "|LEND|"));
	if (len > 0xffff || c->bulk.len + len + 2 > (size_t)(end ? QMAX : QMAX - 1024))
		return 0;
	unsigned char h[2] = { (unsigned char)(len >> 8), (unsigned char)len };
	buf_add(&c->bulk, h, 2);
	for (i = 0; i < n; i++) {
		buf_adds(&c->bulk, lines[i]);
		buf_addc(&c->bulk, '\n');
	}
	conn_pump(c);
	return 1;
}

int queue_line(struct conn *c, const char *line)
{
	return queue_lines(c, &line, 1);
}

void conn_pump(struct conn *c)
{
	while (conn_live(c) && c->bulk.len >= 2 && c->out.len < LOW) {
		const unsigned char *d = BUF_D(&c->bulk);
		size_t len = (size_t)d[0] << 8 | d[1];
		char *rec = malloc(len + 1);
		if (!rec)
			abort();
		memcpy(rec, d + 2, len);
		rec[len] = 0;
		buf_drop(&c->bulk, len + 2);
		char *save = NULL;
		for (char *l = strtok_r(rec, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
			seal_line(&c->kenc, &c->kmac, ++c->seq, l, &c->out);
			c->sent++;
		}
		free(rec);
		if (!conn_flush(c))
			return;
	}
}

int conn_wants_out(const struct conn *c)
{
	return c->out.len || c->bulk.len;
}

static void caps_text(char *o, size_t n)
{
	char t[160] = "";
	size_t l = 0;
#define TOK(cond, s)                                                                                                       \
	do {                                                                                                               \
		if (cond)                                                                                                  \
			l += (size_t)snprintf(t + l, sizeof t - l, "%s%s", l ? "," : "", s);                               \
	} while (0)
	TOK(RELAY_ON, "relay");
	TOK(VIDEO_ON, "video");
	TOK(1, "hist");
	TOK(1, "stat");
	TOK(RELAY_ON && LINKS_MAYBE, "anycall");
	TOK(pages_on(), "energy");
	TOK(pages_on(), "notice");
	TOK(pages_on() && elog_on(), "elog");
	TOK(pages_on() && elog_on(), "eday");
	TOK(rs485_on(), "rs");   /* the RS485 bus (RS|SUB, RS|C): whenever it is configured; RS|S tells whether the port is there */
#undef TOK
	snprintf(o, n, "CAPS|1|%s", t);
}

static void stat_fields(int *wp, char *br)
{
	*wp = wallpad_known() ? 1 : 0;
	*br = !LINKS_MAYBE ? '-' : links_on() ? '1' : '0';
}

static void stat_line(char *o, size_t n)
{
	int wp;
	char br;
	stat_fields(&wp, &br);
	snprintf(o, n, "STAT|%ld|%d|%c", mono_s() - STARTED, wp, br);
}

static void caller_line(char *o, size_t n)
{
	snprintf(o, n, "CALLER|%s|%s", DOOR.station[0] ? DOOR.station : "?", DOOR.peer[0] ? DOOR.peer : "-");
}

void padx_caps(struct conn *c)
{
	char l[96];
	caps_text(l, sizeof l);
	send_to(c, l);
}

void padx_connected(struct conn *c)
{
	char l[96];
	if (DOOR.on && !strcmp(DOOR.state, "ring")) {
		snprintf(l, sizeof l, "DOOR|ring|%s|%lld", DOOR.station, DOOR.id);
		send_to(c, l);
		caller_line(l, sizeof l);
		send_to(c, l);
	} else if (DOOR.on) {   /* answered (talk, or the door opened during it) */
		snprintf(l, sizeof l, "DOOR|talk|%s|%s|%lld", DOOR.station, DOOR.by[0] ? DOOR.by : "-", DOOR.id);
		send_to(c, l);
		caller_line(l, sizeof l);
		send_to(c, l);
	} else {
		send_to(c, "DOOR|idle");
	}
	stat_line(l, sizeof l);
	send_to(c, l);
	{   /* the elevator's last move (user 2026-12-11): at connect, and to every pad when it changes (elev.c) */
		long long e;
		int f, d;
		if (elev_last_move(&e, &f, &d))
			snprintf(l, sizeof l, "ELEVLAST|%lld|%d|%d", e, f, d);
		else
			snprintf(l, sizeof l, "ELEVLAST|0|0|0");
		send_to(c, l);
	}
}

void padx_caller(void)
{
	char l[64];
	caller_line(l, sizeof l);
	event(l, NULL);
}

void padx_tick(void)
{
	static int last_wp = -1;
	static char last_br;
	int wp;
	char br;
	stat_fields(&wp, &br);
	if (wp == last_wp && br == last_br)
		return;
	int first = last_wp < 0;
	last_wp = wp;
	last_br = br;
	if (first)   /* the pads got it on connect */
		return;
	char l[48];
	stat_line(l, sizeof l);
	struct conn *list[CONN_SNAP];
	int n = conns_snapshot(list);
	for (int i = 0; i < n; i++)
		send_to(list[i], l);
}
