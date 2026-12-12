/* lancap-relay: broker links (TCP ended on both sides, see main.c): connection and leg types, the connection table */
#ifndef LANCAP_RELAY_FLOW_H
#define LANCAP_RELAY_FLOW_H
#include "util.h"

#define MAXFLOW 64
#define BUFSZ 16384          /* bytes held per direction (the window the broker offers) */
#define MSS_MAX 1460
#define RTO0 0.25
#define RTO_MAX 4.0
#define TRIES_MAX 9          /* about 20 s of retransmissions, then both sides get RST */
#define LINGER 5.0           /* a finished connection stays known this long (late retransmissions are answered) */
#define WP_LINGER 60.0       /* ... and up to this long while the wallpad has not sent its own FIN yet: it closes its end
                              * about 9 s after ours (a car notice, 2026-12-09); without the connection known, that FIN
                              * went on to the server (which answered RST) */
#define IDLE_MAX 900.0       /* no segment at all for this long: both sides get RST */

#define F_FIN 0x01
#define F_SYN 0x02
#define F_RST 0x04
#define F_PSH 0x08
#define F_ACK 0x10

enum { T_PENDING = 1, T_TAKEN };

struct tpk {                          /* TPKT framing of a byte stream (call connections) */
	uint32_t left;                    /* bytes still to come of the current message */
	unsigned char h[4], m[8];         /* header so far; the first bytes of the message (its Q.931 header) */
	int hn, mn, bad;
	unsigned info;                    /* complete Q.931 INFORMATION messages (the wallpad's "answered" is one) */
};

struct leg {
	int port;                         /* where the peer is */
	unsigned char dmac[6], smac[6];   /* frames we send: to the peer, as the device we stand in for */
	uint32_t sip, dip;                /* network order */
	uint16_t sport, dport;            /* host order */
	unsigned char ttl;
	int df;
	uint16_t ipid;
	int synsent, syn_acked, synack;   /* we sent SYN (synack: as SYN+ACK); the peer acknowledged it */
	uint32_t iss, snd_una, snd_nxt, bseq;
	uint32_t irs, rcv_nxt;
	int syn_rcvd, fin_rcvd;
	uint32_t peer_win;
	uint16_t mss;
	unsigned char buf[BUFSZ];         /* bytes to send TO this peer; buf[0] has sequence number bseq */
	size_t len;
	int fin_pending, fin_sent, fin_acked;
	uint16_t adv;                     /* the window we offered last */
	double rto_at, rto;
	int tries;
	/* call connections: TPKT framing of the bytes FROM this peer (the takeover happens between messages) */
	struct tpk tp;
};

enum { M_THROUGH = 1, M_ELEV, M_ELEV_CACHED, M_CCTV, M_CCTV_CACHED };

struct flow {
	int used, mode, done, r_open;
	int call;                         /* a lobby call (RELAY_CALL_PORT): lancap-events may take it over */
	int own_c;                        /* the broker is the end toward the caller (RELAY_ACCEPT): accepted at once,
	                                   * closed when the caller closes; the wallpad is only told (like any pad) */
	int r_dead;                       /* the wallpad's side is over (refused, silent, reset): the caller's side goes on */
	int take;                         /* 0, T_PENDING (waiting for both sides to be between messages), T_TAKEN */
	double take_until;
	unsigned char take_c[1400], take_w[1400];
	size_t take_cn, take_wn;
	int take_id;
	unsigned take_info;               /* the wallpad's INFORMATION count when the takeover was asked for */
	double cfin_at;                   /* the caller closed (a taken call): lancap-events closes too, or the relay does */
	struct { uint32_t end; int id; } acks[8];   /* lancap-events' bytes to the caller: told when acknowledged */
	int nacks;
	uint32_t cip, rip;
	uint16_t cport, rport;
	struct leg c, r;                  /* c: the side that sent the SYN, r: the other one */
	double last, born, done_at;
	int cx;                           /* a lobby call's context (cxs[cx - 1]): the broker as its endpoint, or recorded */
	unsigned char *src;               /* M_CCTV_CACHED: the picture still to go to the wallpad (cctv.c) */
	size_t src_n, src_off;
};

void flow_log(struct flow *fl, const char *what);
void call_key(struct flow *fl, char *k);      /* k: 32 bytes, "<caller ip>:<caller port>" */
void flow_finish(struct flow *fl);
void flow_abort(struct flow *fl, const char *why);
/* a segment from the peer of leg l */
void on_seg(struct flow *fl, struct leg *l, uint8_t flags, uint32_t seq, uint32_t ack, uint16_t win,
            const unsigned char *d, size_t n, int mss);
void leg_hdr(struct leg *l, int port, const unsigned char *dmac, const unsigned char *smac, uint32_t sip, uint32_t dip,
             uint16_t sport, uint16_t dport, unsigned char ttl, int df, uint16_t ipid);
struct flow *flow_find(uint32_t sip, uint16_t sp, uint32_t dip, uint16_t dpt, struct leg **lp);
struct flow *flow_new(void);
void flow_clear(struct flow *fl);     /* a new slot: all but the buffers set to 0 */
void flow_release(struct flow *fl);   /* the slot is free: its buffers' memory goes back to the kernel */
int ended_recently(uint32_t sip, uint16_t sp, uint32_t dip, uint16_t dpt);
void broker_tick(void);

#endif
