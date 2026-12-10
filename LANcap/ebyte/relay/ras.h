/* lancap-relay: registration keep-alive (H.225 RAS, UDP 1719; WALLPAD_PROXY.md §4.8) */
#ifndef LANCAP_RELAY_RAS_H
#define LANCAP_RELAY_RAS_H
#include "util.h"

#define RAS_FRAME 1514
#define RAS_TRY_SEC 3.0
#define RAS_TRIES 3
struct ras_state {
	unsigned char rrq[RAS_FRAME], rcf[RAS_FRAME];
	size_t rrq_len, rcf_len;      /* whole frames: the wallpad's RRQ (to the server), the server's RCF (to the wallpad) */
	int have_rrq, valid;          /* valid: rcf answers rrq (the template is in use) */
	uint16_t rrq_seq;             /* number of the stored RRQ while waiting for its RCF */
	uint16_t wp_seq, own_seq;     /* newest number from the wallpad; the broker's last own one */
	uint16_t srv_seq;             /* the last number the server saw in an RRQ (passed on or the broker's) */
	double wp_at, ok_at, next_at, own_at;/* last RRQ from the wallpad; last RCF; next own RRQ */
	int pend, tries;
	double pend_at;
	uint16_t ipid;
	int load_done;
	int stale;                    /* the server did not answer the last tries: retry every ival, the wallpad's go through */
	uint32_t saved_sig;           /* signature of the template in RELAY_RAS_SAVE */
};

int ras_tx(unsigned char *f, size_t len, int pi);   /* a frame of ours (UDP): a new IP id, checksums made again */
void ras_drop(const char *why);
int ras_frame(int pi, const unsigned char *f, size_t len, int from_wp);   /* 1719 frames; 1: the broker took it */
void ras_tick(void);

#endif
