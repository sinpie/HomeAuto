/* Packet capture with AF_PACKET sockets and in-process classic BPF filters (no tcpdump children). Only what the
 * filter accepts is copied to user space. "-Q in" = PACKET_IGNORE_OUTGOING (and sll_pkttype checked here too). */
#ifndef EV_CAPTURE_H
#define EV_CAPTURE_H
#include "bpf.h"

struct cap {
	int fd;
	int in_only;
	unsigned char *buf;
	unsigned size;
	char ifname[32];
	int down_logged;
	unsigned long drops;   /* frames the kernel dropped (receive buffer full), since the open */
};

struct frame {
	unsigned char *d;
	unsigned len;     /* captured bytes */
	int outgoing;     /* sll_pkttype PACKET_OUTGOING: sent on this port (only in a both-directions capture) */
	double ts;        /* kernel receive time, CLOCK_REALTIME */
};

/* 0 = open; -1 with errno. rcvbuf_kib: as tcpdump -B. The program's accepted length limits the bytes copied. */
int cap_open(struct cap *c, const char *ifname, const struct bpf_prog *prog, int in_only, int rcvbuf_kib, unsigned snaplen);
/* 1 = a frame in f (valid until the next call), 0 = nothing waiting, -1 = the socket failed (errno) */
int cap_recv(struct cap *c, struct frame *f);
void cap_close(struct cap *c);
/* the kernel's drop count (PACKET_STATISTICS) added up since the open */
unsigned long cap_drops(struct cap *c);

#endif
