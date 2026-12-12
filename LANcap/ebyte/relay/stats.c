/* lancap-relay: the counters (SIGUSR1, and at the end) */
#include "state.h"
#include "learned.h"
#include "script.h"
#include "stats.h"

void stats(struct port *a, struct port *b)
{
	logm("%s -> %s: %lu frames (%lu not sent, %lu too big, %lu link-local kept, %lu vlan); %s -> %s: %lu frames (%lu not sent, %lu too big, %lu link-local kept, %lu vlan)",
	     a->name, b->name, a->rx, a->drop, a->big, a->ctl, a->vlan, b->name, a->name, b->rx, b->drop, b->big, b->ctl, b->vlan);
	int open = 0;
	for (int i = 0; i < MAXFLOW; i++)
		open += flows[i].used && !flows[i].done;
	logm("broker links %s: %lu car/call connections, elevator %lu answered from the cache + %lu passed to the server, %lu aborted, %lu buffer full, %d open; cache %s",
	     splice_active() ? "on" : "off", cnt.n_through, cnt.n_elev_cached, cnt.n_elev_fwd, cnt.n_abort, cnt.n_full, open,
	     cache.valid ? "set" : "empty");
	if (cfg.ras_port)
		logm("registration (%d): %lu wallpad RRQs answered by the broker, %lu passed to the server, %lu broker RRQs confirmed, %lu failed; template %s",
		     cfg.ras_port, cnt.n_ras_local, cnt.n_ras_fwd, cnt.n_ras_own, cnt.n_ras_fail,
		     ras.valid ? "in use" : ras.have_rrq ? "waiting for the server" : "none");
	if (cfg.call_port)
		logm("calls (%d): %lu taken over by lancap-events, %lu caller/wallpad media packets held back", cfg.call_port, cnt.n_taken, cnt.n_media_drop);
	if (cfg.ep_on)
		logm("calls as the endpoint: %lu, %lu passed to the wallpad (SETUP not the script's), %lu messages not in the script, %lu wallpad sound packets held back before an answer, %lu ring sound packets sent; %d script(s) in use",
		     cnt.n_ep, cnt.n_ep_splice, cnt.n_ep_unknown, cnt.n_hush, cnt.n_ring, scr_count());
	if (cfg.ep_on) {
		const char *why = "";
		const struct script *t = scr_template(&why);
		logm("call template %s%s%s: %lu calls answered through it, %lu SETUPs it could not explain (to the wallpad)",
		     t ? t->path : "none", t ? "" : " - ", t ? "" : why, cnt.n_ep_tpl, cnt.n_ep_tpl_refused);
	}
	logm("as the wallpad: %lu connections accepted at once (RELAY_ACCEPT), %lu ARP requests answered%s; %lu stray link segments not passed",
	     cnt.n_accepted, cnt.n_arp, cfg.arp_answer ? "" : " (RELAY_ARP off)", cnt.n_stray);
	if (cfg.n_cctv)
		logm("cctv (%d camera(s)): %lu wallpad requests answered with lancap-events' pictures, %lu passed to the camera; %lu pictures came",
		     cfg.n_cctv, cnt.n_cctv_cached, cnt.n_cctv_fwd, cnt.n_cctv_pics);
	if (cfg.poll_base)
		logm("poll replies (ports %d..%d) kept from the wallpad: %lu", cfg.poll_base, cfg.poll_base + 63, cnt.n_poll_drop);
}
