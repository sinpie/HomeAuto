/* lancap-relay: the shared state (state.h) with its defaults */
#include "state.h"

struct relay_cfg cfg = { .elev_cache_sec = 12, .ras_ival = 360, .rb_port = 40000 };
struct relay_state rs = { .link_fwd = 1, .wp_port = -1, .wp_guess = -1, .ctl_fd = -1, .finish_why = "closed" };
struct relay_counters cnt;
struct flow flows[MAXFLOW];
struct cx cxs[MAXCX];
struct ras_state ras;
struct elev_cache cache;
