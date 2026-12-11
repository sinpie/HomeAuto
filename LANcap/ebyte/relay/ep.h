/* lancap-relay: the lobby call endpoint */
#ifndef LANCAP_RELAY_EP_H
#define LANCAP_RELAY_EP_H
#include "flow.h"
#include "script.h"

/* -------------------------------------------------------------------------------------------------------- */
/* lobby call endpoint (H.225/H.245 on 1720, ARQ/DRQ on 1719; INTERCOM_RELAY.md §12, user 2026-12-09)          */
/* -------------------------------------------------------------------------------------------------------- */
/* The broker is the wallpad toward the lobby station and the station toward the wallpad: two separate calls. Three
 * real calls showed that every message of a call is the same bytes apart from the call reference, the conference and
 * call identifiers (from the station's SETUP), the RAS request number and the H.245 master/slave number; the call
 * script (RELAY_CALL_SCRIPT, made by tests/call_script.py from a capture, private) holds one call's messages and is
 * used only when a later call confirmed it byte for byte (CONF >= 1).
 *   station leg (broker as the wallpad): SETUP -> ARQ to the gatekeeper, ALERTING, after 1.05 s CONNECT and H.245
 *     (TCS, MSD, flow control, video update), the acknowledgements; a panel answers (ANSWER) -> "CONNECT"
 *     INFORMATION, OPEN -> "OPEN" INFORMATION, BYE -> endSession, RELEASE COMPLETE, DRQ.
 *   wallpad leg (broker as the station): the station's SETUP as it came, then the station's H.245; the wallpad's
 *     ARQ/DRQ are answered by the broker. The wallpad answering on its own screen is passed on (its INFORMATION), as
 *     is its hang-up; a panel answering releases it (endSession, RELEASE COMPLETE).
 * Voice and video still go between the station and the wallpad's address (held back while a panel has the call).
 * Anything the script does not know is logged; a SETUP that differs from the script's outside those fields (another
 * station, new firmware) is passed to the wallpad as before (splice). */
enum { A_NONE, A_WALLPAD, A_PAD };
#define TSUB_MAX 16
struct tsub { unsigned char o[40], n[40]; size_t len; int num; };   /* num: a form of the caller's number */
#define MAXCX 4
struct cx {
	int used;
	struct flow *fl;              /* NULL once the connection is over (its DRQ may still be on the way) */
	char key[32];
	unsigned char setup[SC_MAX];  /* this call's SETUP: its identifiers and call reference */
	size_t setup_n;
	unsigned char in[2][4096 + 1600];   /* message bytes from the station [0], the wallpad [1]: a message is at most 4096
	                                     * (EP_MSG_MAX), the rest is room for the next segment's start (review 2026-12-11) */
	size_t inn[2];
	int arq;                      /* 0 not sent, 1 waiting, 2 confirmed, 3 rejected or no answer */
	uint16_t arq_seq;
	double arq_at, t0, connect_at, misc_at, bye_at, drq_at;
	int arq_tries, alerted, connected;
	uint16_t b_msd;               /* the broker's master/slave number toward the station */
	int w_conn, w_tcs, w_msd, s_fc;   /* the wallpad's call: it connected; TCS / MSD answered; flow control sent */
	int answer;                   /* A_NONE, A_WALLPAD (on its own screen), A_PAD (ANSWER) */
	const struct script *sc;      /* this station's script */
	int w_end;                    /* the wallpad left (endSession, RELEASE COMPLETE, FIN, reset, silence) */
	int w_rel;                    /* the wallpad's side is closed by the broker */
	double w_fin_at;              /* it ended itself: FIN after its RELEASE COMPLETE, at the latest then */
	int wr_end;                   /* the broker (as the station) sent the wallpad endSession */
	double wrel_at;               /* then RELEASE COMPLETE at this time: 0.3 s after its endSession, at the latest 1 s */
	int bye;                      /* 1: endSession sent, waiting for the station's; 2: released */
	int s_end;                    /* the station sent endSession */
	int drq, drq_tries;           /* 0 not sent, 1 waiting, 2 done */
	uint16_t drq_seq;
	uint32_t rb_n;                /* ring sound frames sent (from CONNECT until the call is answered) */
	uint16_t rb_seq;
	uint32_t rb_ts, rb_ssrc;
	double rb_at;                 /* when the broker's CONNECT went to the station: frame k is due at rb_at + 30 ms * k */
	char number[24];              /* the caller's number from its SETUP (calling party number), "" none */
	int tpl;                      /* no script of its own: sc is another station's (the template), made this one's by: */
	struct tsub sub[TSUB_MAX];    /* byte strings of the template's station -> this station's (tpl.c) */
	int nsub;
	unsigned char nib_o[24], nib_n[24];   /* its number in 4-bit digits (H.225 dialedDigits), template's -> this one's */
	int nib_len;
};

void ep_bytes(struct flow *fl, struct leg *l, const unsigned char *d, size_t n);
void ep_fin(struct flow *fl, struct leg *l);
void ep_finish(struct flow *fl);
int ep_new(struct flow *fl);          /* a new call connection: the broker is its endpoint (1), or it is spliced (0) */
void ep_tick(void);
void ep_connect(struct cx *x);
void ep_bye(struct cx *x, const char *why);
void ep_wrel(struct cx *x);
void ep_status(status_fn out);        /* the recent lobby calls (ctl STATUS) */

#endif
