/* Panel links over Wi-Fi (tcp PANEL_PORT): AUTH handshake, sealed lines, v1/v2 commands. The video port's
 * handshake is the same and shares the pending list (video.c takes the connection once AUTH checked out). */
#ifndef EV_PADLINK_H
#define EV_PADLINK_H
#include "../common/buf.h"
#include "../common/sha256.h"
#include <stdint.h>

#define CONN_SNAP 1024   /* PANEL_MAX is clamped to this */

struct conn {
	uint64_t id;
	int fd, dead;
	char peer[48];
	uint64_t seq, rxseq;
	struct hmac_key kenc, kmac;
	struct buf rx, out;
	int v2, subs_all;
	unsigned subs;         /* bit per topic (when !subs_all) */
	long since, sent;
	long set_due;          /* NEVER-like: set_due_on says whether it is still due */
	int set_due_on;
	struct { char k[17], v[49]; } have[8];   /* shared settings this panel has */
	int nhave;
	int wf_on;             /* a Wi-Fi profile being handed over */
	long wf_at;
	struct buf wf_s, wf_p;
	int has_call;
	struct buf bulk;       /* long replies waiting for the socket (padx.c) */
	int elog_sub;          /* it asked ELOG: new energy samples are pushed to it */
	int rs_sub;            /* it asked RS|SUB|1: the RS485 bus's packets are pushed to it */
};

struct pend {
	int fd, dead, video;
	char peer[48];
	unsigned char nl[8];
	struct buf buf;
	long deadline;
};

extern struct conn **CONNS;
extern int NCONNS, PANEL_MAX;
extern struct pend **PENDS;
extern int NPENDS;

void padlink_init(void);                     /* listen socket (dies on failure) */
int padlink_listen_fd(void);
int conns_snapshot(struct conn **out);       /* the connected panels now (a send may drop one) */
struct conn *conn_by_id(uint64_t id);        /* NULL = gone */
int conn_live(const struct conn *c);
void conn_drop(struct conn *c, const char *why);
int conn_flush(struct conn *c);
int send_to(struct conn *c, const char *line);
void conn_read(struct conn *c);
void panel_accept(int lfd, int video);
void pend_read(struct pend *p);
void pend_expire(void);
void pend_fail(struct pend *p, const char *why);
void pend_accepted(struct pend *p);
int listen_tcp(int port, int backlog);
void ping_tick(void);
void fail_forget(void);
int fail_blocked_list(struct buf *out);      /* "a, b" of addresses blocked now; count */
void padlink_reap(void);                     /* free what was dropped in this loop round */
void tune_sock(int fd);
int have_get(struct conn *c, const char *k, const char **v);
void have_set(struct conn *c, const char *k, const char *v);

#endif
