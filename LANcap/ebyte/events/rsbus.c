/* See rsbus.h. The rules are those of the pads' own bus code (HomePanel/wallpad_link.cpp: parse, flushIdle, the command
 * builders), so a pad sees the same packets whether it reads the bus through an EW11 or through LANcap. */
#include "rsbus.h"
#include <string.h>

unsigned char rsbus_sum(const unsigned char *p, int n)
{
	unsigned char x = 0;
	for (int i = 0; i < n; i++)
		x ^= p[i];
	return x & 0x7f;
}

int rsbus_sum_ok(const unsigned char *p, int n) { return n >= 2 && rsbus_sum(p, n - 1) == p[n - 1]; }

/* The length the context gives (outlet packets are 10 bytes, fan 6, meter 7, the clock push 23); 0 = not known. */
static int expected(const struct rsbus *b)
{
	if (b->len < 2)
		return 0;
	unsigned char head = b->buf[0], cmd = b->buf[1];
	if (head == 0xc6 && (cmd == 0x4a || cmd == 0x4b || cmd == 0x6e))
		return 10;
	if (head == 0xc2 && (cmd == 0x4e || cmd == 0x4f))
		return 6;
	if (head == 0xaa && cmd == 0x6f)
		return 4;
	if (head == 0xcc && cmd == 0x01)
		return 23;
	if (head == 0xb0) {
		if (b->qh == 0xc6 && (cmd == 0x4a || cmd == 0x4b || cmd == 0x6e))
			return 10;
		if (b->qh == 0xc2 && (cmd == 0x4e || cmd == 0x4f))
			return 6;
		if (b->qh == 0xaa && cmd == 0x6f)
			return 7;
	}
	return 0;
}

static void drop(struct rsbus *b, int n)
{
	memmove(b->buf, b->buf + n, (size_t)(b->len - n));
	b->len -= n;
}

static void accept(struct rsbus *b, int n)
{
	unsigned char p[RS_PKT_MAX];
	memcpy(p, b->buf, (size_t)n);
	drop(b, n);
	b->packets++;
	if (p[0] != 0xb0) {
		b->qh = p[0];
		b->qc = p[1];
	}
	if (b->pkt)
		b->pkt(b->ctx, p, n);
}

static const int LENGTHS[] = { 4, 5, 8, 6, 7, 9, 10 };
#define NLEN ((int)(sizeof LENGTHS / sizeof *LENGTHS))

/* A packet is accepted when its checksum is right and the next byte starts a new packet (or the line went idle). */
static void parse(struct rsbus *b)
{
	while (b->len > 0) {
		if (b->buf[0] < 0x80) {
			drop(b, 1);
			b->bad++;
			continue;
		}
		int hint = expected(b), found = 0;
		if (hint && b->len < hint + 1)
			return;   /* wait: a shorter prefix could pass the checksum by chance */
		if (hint && b->buf[hint] >= 0x80 && rsbus_sum_ok(b->buf, hint)) {
			accept(b, hint);
			continue;
		}
		for (int i = 0; i < NLEN && !found; i++) {
			int L = LENGTHS[i];
			if (b->len >= L + 1 && b->buf[L] >= 0x80 && rsbus_sum_ok(b->buf, L)) {
				accept(b, L);
				found = 1;
			}
		}
		if (found)
			continue;
		if (b->len >= (hint > 12 ? hint + 1 : 13)) {
			drop(b, 1);
			b->bad++;
			continue;
		}
		return;   /* wait for more bytes */
	}
}

void rsbus_feed(struct rsbus *b, const unsigned char *d, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (b->len == (int)sizeof b->buf) {
			drop(b, 1);
			b->bad++;
		}
		b->buf[b->len++] = d[i];
		parse(b);
	}
}

void rsbus_idle(struct rsbus *b)
{
	if (!b->len)
		return;
	int hint = expected(b);
	if (hint && b->len == hint && b->buf[0] >= 0x80 && rsbus_sum_ok(b->buf, hint)) {
		accept(b, hint);
		return;
	}
	for (int i = 0; i < NLEN; i++)
		if (b->len == LENGTHS[i] && b->buf[0] >= 0x80 && rsbus_sum_ok(b->buf, LENGTHS[i])) {
			accept(b, LENGTHS[i]);
			return;
		}
	/* called after 30 ms of quiet: a packet's bytes come back to back, so what is left now can never become one (a
	 * byte lost to a parity error, noise). Kept, it made the loop wake every 1 ms until the next byte (review 2026-12-11). */
	b->bad += b->len;
	b->len = 0;
}

void rsbus_query(struct rsbus *b, unsigned char head, unsigned char cmd)
{
	b->qh = head;
	b->qc = cmd;
}

static int zeros(const unsigned char *p, int n)
{
	for (int i = 0; i < n; i++)
		if (p[i])
			return 0;
	return 1;
}

enum { RK_GAS = 1, RK_HEAT_POWER, RK_HEAT_SET, RK_LIGHT, RK_OUTLET, RK_VENT };

int rsbus_cmd_ok(const unsigned char *b, int n, struct rs_cmd *ci)
{
	struct rs_cmd c = { 0, 0, 0xff, 0, 0 };
	if (n == 3 && b[0] == 0xab && b[1] == 0x78 && b[2] == 0x00) {   /* gas: close (it cannot be opened from the bus) */
		c.r1 = c.r2 = 0x78;
		c.kind = RK_GAS;
	} else if (n == 7 && b[0] == 0xae && b[1] == 0x7d && b[2] >= 1 && b[2] <= 8 && b[3] <= 1 && zeros(b + 4, 3)) {   /* heating on/off */
		c.r1 = c.r2 = 0x7d;
		c.grp = c.target = b[2];
		c.kind = RK_HEAT_POWER;
	} else if (n == 7 && b[0] == 0xae && b[1] == 0x7f && b[2] >= 1 && b[2] <= 8 && b[3] >= 10 && b[3] <= 30 && zeros(b + 4, 3)) {   /* set temperature */
		c.r1 = c.r2 = 0x7f;
		c.grp = c.target = b[2];
		c.kind = RK_HEAT_SET;
	} else if (n == 4 && b[0] == 0xac && b[1] == 0x7a && b[2] <= 8 && b[3] <= 1 && !(b[2] == 0 && b[3])) {   /* light (group 0: all off) */
		c.r1 = 0x79;
		c.r2 = 0x7a;
		c.grp = c.target = b[2];
		c.kind = RK_LIGHT;
	} else if (n == 9 && b[0] == 0xc6 && b[1] == 0x6e && b[2] >= 1 && b[2] <= 8 && b[3] <= 1 && zeros(b + 4, 5)) {   /* outlet power */
		c.r1 = c.r2 = 0x6e;
		c.grp = c.target = b[2];
		c.kind = RK_OUTLET;
	} else if (n == 5 && b[0] == 0xc2 && b[1] == 0x4f && b[2] >= 1 && b[2] <= 6 && zeros(b + 3, 2)) {   /* ventilation */
		c.r1 = c.r2 = 0x4f;
		c.kind = RK_VENT;
	} else {
		return 0;
	}
	if (ci)
		*ci = c;
	return 1;
}
