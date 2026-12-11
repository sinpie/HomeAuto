/* The wallpad's RS485 bus (Samsung SDS EZON family; docs/RS485_PROTOCOL.md in the repository root): splitting the byte
 * stream into packets and the list of commands a pad may send. No I/O here (events/tests/unit.c tests it). */
#ifndef EV_RSBUS_H
#define EV_RSBUS_H
#include <stddef.h>

#define RS_PKT_MAX 23   /* the longest packet (the new entrance switch's clock push) */

struct rsbus {
	unsigned char buf[64];
	int len;
	unsigned char qh, qc;   /* head and command of the last wallpad packet: a reply's length follows from it */
	unsigned long packets, bad;   /* packets accepted, bytes that fit no packet (unsigned: wraps, never overflows) */
	void (*pkt)(void *ctx, const unsigned char *p, int n);
	void *ctx;
};

unsigned char rsbus_sum(const unsigned char *p, int n);   /* the checksum byte of n bytes before it */
int rsbus_sum_ok(const unsigned char *p, int n);          /* p[n-1] is the checksum of the rest */
void rsbus_feed(struct rsbus *b, const unsigned char *d, size_t n);
void rsbus_idle(struct rsbus *b);   /* the line went quiet (30 ms): the last packet of a burst has no next header byte */
void rsbus_query(struct rsbus *b, unsigned char head, unsigned char cmd);   /* our own packet went out: replies answer it */

/* A command body (no checksum) a pad may send: only the forms the user approved (heating power and set temperature,
 * gas close, light, outlet power, ventilation). 1 = allowed; then the reply that confirms it (second byte r1 or r2,
 * third byte grp unless 0xff) and what it is for (the pacing key). */
struct rs_cmd {
	unsigned char r1, r2, grp;
	unsigned char kind, target;
};
int rsbus_cmd_ok(const unsigned char *body, int n, struct rs_cmd *ci);

#endif
