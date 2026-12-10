/* Intercom relay (stage 2, INTERCOM_RELAY.md way A; header of lancap-events "Intercom relay"): a panel answers a
 * lobby call, opens the door, talks. OFF unless INTERCOM_RELAY=1. One call at a time. */
#ifndef EV_IRELAY_H
#define EV_IRELAY_H
#include "../common/buf.h"
#include <stdint.h>

struct conn;
struct seg;

enum { RL_WATCH, RL_TAKING, RL_RELAY, RL_CLOSING };
enum { CB_NONE, CB_ANSWER, CB_OPEN };

struct ack_cb {   /* what happens when the caller acknowledged a message (Perl closures) */
	int kind;
	uint64_t conn;   /* CB_OPEN: the panel that asked */
	char ck[32];
};

struct qseg {   /* data to the caller kept until acknowledged */
	uint32_t seq;
	unsigned char *d;
	int dl, fin, tries;
	double at;
	struct ack_cb cb;
};

struct rtp_state {
	int on;
	uint16_t sp, dp, seq;
	uint32_t ts, ssrc, ts0;
	double at, t0;
	char smac[18], dmac[18];
	int ttl, mark;
};

struct relay {
	char ck[32], cip[16], wip[16];
	int cport, state;
	uint64_t panel;             /* the panel's link (0 = none); it may be gone (conn_by_id NULL) */
	char panel_peer[48];
	unsigned char *msg;         /* this call's CONNECT */
	int msglen;
	double go, until, at;
	char links[256];            /* the broker's control socket ("" = no broker link) */
	int take_sent, ep, ok, filters, fin_sent, c_released;
	int over_sent;               /* the panel was told RES|ANSWER|FAIL|over: no OK may follow */
	struct qseg *q;
	int nq;
	uint32_t snd;
	int has_fwall;
	double fwall;               /* CLOCK_REALTIME: wallpad RTP captured before this reached the caller */
	struct { int on, tries; uint32_t seq; unsigned char d[2048]; int dl; double at; } wrel;
	int has_opened;
	double opened;
	int gone;                   /* the panel's link dropped (panel_gone) */
	char gone_why[160];
	int has_gone_at;
	double gone_at;
	struct { uint64_t id; struct ack_cb cb; } *lkcb;
	int nlkcb;
	struct rtp_state rtpw, rtp;  /* the wallpad's stream seen; the panel's stream sent */
	int has_rtpc;
	uint16_t rtpc_sp, rtpc_dp;   /* the caller's audio ports */
	int noaudio_logged;
};
extern struct relay *RL;

/* per signalling connection, both directions (relay_track) */
struct tdir {
	int has_nxt, has_ack, has_ts, has_tsl, has_win, fin, rst;
	uint32_t nxt, ack, tsv, tse, tsl;
	uint16_t win;
	double tsat;
	char smac[18], dmac[18];
	int ttl;
};
struct h323c {
	char ck[32];
	struct tdir c, w;
	double at;
	unsigned char *setup, *wconn;   /* the caller's SETUP, the wallpad's Q.931 CONNECT */
	int setup_len, wconn_len;
	int has_wb;
	uint32_t wb_base;
	struct buf wb;                  /* the wallpad's bytes the caller has not acknowledged */
};

/* itrack.c */
int sgt(uint32_t a, uint32_t b);
struct h323c *h323_conn(const char *ck);
void h323_conn_del(const char *ck);
void h323_keep(unsigned char **dst, int *dl, const unsigned char *m, int len);
void relay_track(struct seg *t, int to_wp, const char *ck);
void ip_id_set(const unsigned char ip[4], uint16_t id);
void ip_id_clear(void);
int wire_ok(void);
int wire_send(const char *ifn, unsigned char *f, int len);
int ip_frame(const char *smac, const char *dmac, const unsigned char sip[4], const unsigned char dip[4], int proto,
	     const unsigned char *l4, int l4len, int ttl, unsigned char *out);
int tcp_out(int to_caller, uint32_t seq, uint8_t fl, const unsigned char *d, int dl);

/* irelay.c */
void relay_init(void);
int relay_busy(void);
void relay_new(const char *ck, struct seg *t);
void relay_cancel(const char *res, const char *why);
void relay_end(const char *ck, const char *why);
void relay_cleanup(void);
void relay_filters_off(void);
void relay_tick(void);
void relay_answer(struct conn *c, const char *st);
void relay_open_cmd(struct conn *c);
void relay_hangup(const char *why);
int relay_has_panel(const struct conn *c);
int relay_conn_back(struct conn *c);
void relay_conn_gone(struct conn *c, const char *why);
void relay_res(struct conn *c, const char *line, const char *why);
void relay_from_caller(struct seg *t, int plen);
void relay_run_cb(const struct ack_cb *cb);
void to_caller(const unsigned char *d, int dl, int fin, const struct ack_cb *cb);
void relay_status(struct buf *out);
void lk_taken(void);
void lk_go(void);
const char *state_name(int s);

/* iaudio.c */
void wcap_start(void);
void wcap_stop(void);
int wcap_fd(void);
void wcap_read(void);
void relay_audio_in(const unsigned char *pl, int n, uint16_t sp, uint16_t dp);
void relay_audio_out(const char *peer, const unsigned char *pl, int n);

#endif
