/* lancap-relay: the program's shared state, in one place: configuration (environment), runtime state, counters, and
 * the tables several modules use. Defined in state.c. */
#ifndef LANCAP_RELAY_STATE_H
#define LANCAP_RELAY_STATE_H
#include "util.h"
#include <signal.h>
#include "ports.h"
#include "flow.h"
#include "elev.h"
#include "ras.h"
#include "script.h"
#include "ep.h"

struct relay_cfg {                  /* from the environment (main.c), not changed afterwards */
	const char *learned_path;       /* RELAY_LEARNED; NULL: no broker links (plain relay) */
	const char *state_path;         /* RELAY_STATE */
	int splice_ports[8], n_splice;  /* RELAY_SPLICE */
	int accept_ports[8], n_accept;   /* RELAY_ACCEPT: of these, the broker accepts the caller at once (7001) */
	int elev_port;        /* 0: off */
	double elev_cache_sec;          /* RELAY_ELEV_CACHE (12) */
	int ras_port;          /* registration keep-alive, 0: off */
	double ras_ival;                /* RELAY_RAS_IVAL (360) */
	const char *ras_save, *ras_load_path;   /* written here (tmpfs); read from here too, else the flash copy */
	int call_port;               /* RELAY_CALL_PORT: lobby calls that lancap-events may take over (0: none) */
	int arp_answer;              /* RELAY_ARP=1: the broker answers ARP for the wallpad's address (§6) */
	double guard_wait;           /* RELAY_GUARD_WAIT: another address on the wallpad's port turns the broker links off only
	                              * when it lasts this long (user 2026-12-16: 600 s); 0: at once */
	const char *ctl_path;           /* RELAY_CTL */
	int poll_base;               /* RELAY_POLL_BASE: lancap-events' poll ports (multiple of 64), 0: none */
	int ep_on;                 /* RELAY_CALL_EP=1 */
	const char *scr_path;           /* RELAY_CALL_SCRIPT */
	const char *tpl_path;           /* RELAY_CALL_TEMPLATE: the script for stations without one (NULL: the first) */
	int rb_port;   /* RELAY_CALL_MEDIA_PORT: the lobby station's and the wallpad's media port (40000) */
	uint32_t cctv_hosts[4];      /* RELAY_CCTV_HOSTS: the camera servers in channel order (network order) */
	int n_cctv;
};
#define CCTV_MAX 4

struct relay_state {
	volatile sig_atomic_t stop, dump;   /* SIGTERM/SIGINT; SIGUSR1 (log the counters) */
	struct port *ports[2];
	int link_fwd;     /* not bridged */
	int wp_port;     /* index of the port that faces the wallpad (frames from its MAC arrive there) */
	int wp_guess;    /* RELAY_WP_IF: the wallpad port until a frame from its MAC shows where it is */
	int have_wp;          /* learned wallpad address loaded */
	uint32_t wp_ip;       /* network order */
	unsigned char wp_mac[6];
	int guard_trip;       /* the wallpad's port showed another address: no new broker links */
	char guard_why[240];
	int guard_kind;       /* GUARD_SELF: the wallpad MAC with another IP; GUARD_OTHER: another MAC with the wallpad's IP */
	int guard_pend;       /* a kind seen but not lasted RELAY_GUARD_WAIT yet (0: none) */
	double guard_first, guard_last;   /* the pending kind's first and last frame */
	char guard_pwhy[160];
	int ctl_fd;             /* RELAY_CTL: datagram socket for lancap-events */
	uint32_t media_ip;           /* a taken call's caller: its UDP to/from the wallpad is not passed on */
	const char *finish_why;         /* the next flow_finish's reason for lancap-events ("closed" again after it) */
};

struct relay_counters {
	unsigned long n_through, n_elev_fwd, n_elev_cached, n_abort, n_full;
	unsigned long n_taken, n_media_drop, n_accepted, n_arp, n_poll_drop, n_stray;
	unsigned long n_ras_local, n_ras_fwd, n_ras_own, n_ras_fail;
	unsigned long n_ep, n_ep_splice, n_ep_unknown, n_hush, n_ring;   /* n_hush: wallpad sound held back before an answer */
	unsigned long n_ep_tpl, n_ep_tpl_refused;   /* calls answered through the template; SETUPs it could not explain */
	unsigned long n_cctv_cached, n_cctv_fwd, n_cctv_pics;   /* the wallpad's CCTV requests answered / passed on; pictures */
};

extern struct relay_cfg cfg;
extern struct relay_state rs;
extern struct relay_counters cnt;
extern struct flow flows[MAXFLOW];
extern struct cx cxs[MAXCX];
extern struct ras_state ras;
extern struct elev_cache cache;

#endif
