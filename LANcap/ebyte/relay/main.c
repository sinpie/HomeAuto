/*
 * lancap-relay: user-space L2 relay between the two wired ports (WALLPAD_PROXY.md, way U, user approval 2026-12-08).
 *
 *   lancap-relay IF_A IF_B
 *
 * Every frame that ARRIVES on one port is sent unchanged out of the other, as the kernel bridge br0 did; the board's
 * own frames (lancap-events: elevator poll, intercom relay) are never forwarded (they are outgoing on their port).
 * Like the bridge it does not forward STP, pause and LACP frames (01:80:c2:00:00:00..02). The ports are taken out of
 * br0 only after both sockets are ready; while a port is in a bridge again (lancap-bridge attach), nothing is forwarded
 * (no duplicate frames). On exit (crash, kill, watchdog) systemd runs "lancap-bridge attach": the kernel bridge carries
 * the wallpad's traffic again.
 *
 * Broker links (WALLPAD_PROXY.md §4.7, user 2026-12-08: "the broker answers; the wallpad's answers are handled by the
 * broker"). For the known TCP services the relay does not pass the frames on: it ends the TCP connection on each side
 * itself and copies the bytes between the two connections (the payload is never changed):
 *   - server -> wallpad, ports in RELAY_SPLICE (car alerts 7001, lobby calls 1720): the server's SYN is answered by the
 *     broker AFTER the wallpad accepted the broker's own connection (a wallpad that refuses or is off is seen by the
 *     server as before). From then on the broker acknowledges the server's data, closes, retransmits; the wallpad's
 *     segments (ACK, FIN, RST, data) end at the broker.
 *   - wallpad -> server, RELAY_ELEV_PORT (elevator 7020): the broker accepts the wallpad's connection itself. A status
 *     request (13 bytes, last byte ff) is answered from the newest status reply the server sent (to the broker's poll or
 *     to an earlier request) when it is at most RELAY_ELEV_CACHE seconds old; then nothing goes to the server. Anything
 *     else (calls, unknown requests, no fresh reply) is sent on to the server on the broker's own connection and the
 *     reply comes back the same way. A reply from the cache is followed by the broker's FIN (as a server that answers one
 *     request and closes).
 * Registration (RELAY_RAS_PORT, UDP 1719, §4.8): the wallpad's periodic RRQ is answered by the broker with the
 * server's last RCF, and the broker sends that RRQ to the server itself every RELAY_RAS_IVAL seconds (see ras_frame).
 * Toward the server the broker uses the wallpad's addresses (IP, MAC: as the wallpad's own frames carry them), toward
 * the wallpad the server's. Which port faces the wallpad is where frames from the wallpad's MAC arrive. The wallpad's
 * IP and MAC come from the learned set (RELAY_LEARNED, written by lancap-events from the wallpad's own request); without
 * it, or when the wallpad's port shows another IP for that MAC or that IP from another MAC (address guard), new
 * connections are passed on unchanged as before. RELAY_STATE (a file) exists while the broker links are active.
 * The same initial sequence numbers are used on both sides of a connection (except an elevator connection the broker
 * accepted itself), so a connection survives the relay stopping in the middle (the kernel bridge carries it on).
 *
 * tc filters keep working: egress filters (the elevator poll filter, the intercom relay's filters) apply to the frames
 * this program sends. Ingress filters do NOT stop it (a packet socket sees a frame before ingress tc).
 *
 * systemd: Type=notify, READY=1 when forwarding, WATCHDOG=1 every second. SIGUSR1 logs the counters.
 */
#include "state.h"
#include "ports.h"
#include "broker.h"
#include "flow.h"
#include "learned.h"
#include "ras.h"
#include "script.h"
#include "ring.h"
#include "ctl.h"
#include "stats.h"
#include <linux/netlink.h>
#include <fcntl.h>
#include <linux/rtnetlink.h>
#include <poll.h>

static void on_term(int s) { (void)s; rs.stop = 1; }
static void on_usr1(int s) { (void)s; rs.dump = 1; }

int main(int argc, char **argv)
{
	if (argc != 3 || !strcmp(argv[1], argv[2])) {
		fprintf(stderr, "usage: lancap-relay IF_A IF_B\n"
		        "  env RELAY_LEARNED (learned set: WP_IP, WP_MAC), RELAY_STATE (file while broker links are on),\n"
		        "      RELAY_SPLICE (\"7001 1720\": server -> wallpad ports), RELAY_ELEV_PORT (7020, 0 = off),\n"
		        "      RELAY_ELEV_CACHE (seconds a status reply answers the wallpad, 0 = never),\n"
		        "      RELAY_RAS_PORT (1719: the broker keeps the wallpad's registration, 0 = off), RELAY_RAS_IVAL (360),\n"
		        "      RELAY_CALL_PORT (1720: lancap-events may take a lobby call over), RELAY_CTL (its control socket),\n"
		        "      RELAY_CALL_EP=1 + RELAY_CALL_SCRIPT (the broker is the lobby call's endpoint with a confirmed script),\n"
		        "      RELAY_CALL_MEDIA_PORT (40000: the ring sound's UDP port, as the station's and the wallpad's media),\n"
		        "      RELAY_CALL_TEMPLATE (the script for a station without one: a path or file name; default the first)\n");
		return 2;
	}
	setvbuf(stderr, NULL, _IOLBF, 0);
	/* a slow journal must never stall the loop past the 3 s watchdog: a log line that does not fit is dropped (review 2026-12-11) */
	fcntl(2, F_SETFL, fcntl(2, F_GETFL) | O_NONBLOCK);
	srand((unsigned)time(NULL) ^ (unsigned)getpid());
	struct port a = { .name = argv[1], .fd = -1 }, b = { .name = argv[2], .fd = -1 };
	rs.ports[0] = &a;
	rs.ports[1] = &b;
	cfg.learned_path = getenv("RELAY_LEARNED");
	cfg.state_path = getenv("RELAY_STATE");
	parse_list(getenv("RELAY_SPLICE"), cfg.splice_ports, &cfg.n_splice);
	parse_list(getenv("RELAY_ACCEPT"), cfg.accept_ports, &cfg.n_accept);
	cfg.elev_port = getenv("RELAY_ELEV_PORT") ? atoi(getenv("RELAY_ELEV_PORT")) : 0;
	if (cfg.elev_port < 0 || cfg.elev_port > 65535)
		cfg.elev_port = 0;
	if (getenv("RELAY_ELEV_CACHE"))
		cfg.elev_cache_sec = atof(getenv("RELAY_ELEV_CACHE"));
	cfg.ras_port = getenv("RELAY_RAS_PORT") ? atoi(getenv("RELAY_RAS_PORT")) : 0;
	if (cfg.ras_port < 0 || cfg.ras_port > 65535)
		cfg.ras_port = 0;
	if (getenv("RELAY_RAS_IVAL") && atof(getenv("RELAY_RAS_IVAL")) >= 1)
		cfg.ras_ival = atof(getenv("RELAY_RAS_IVAL"));
	cfg.ras_save = getenv("RELAY_RAS_SAVE") && *getenv("RELAY_RAS_SAVE") ? getenv("RELAY_RAS_SAVE") : NULL;
	cfg.ras_load_path = getenv("RELAY_RAS_LOAD") && *getenv("RELAY_RAS_LOAD") ? getenv("RELAY_RAS_LOAD") : NULL;
	ras.ipid = (uint16_t)rand();
	cfg.call_port = getenv("RELAY_CALL_PORT") ? atoi(getenv("RELAY_CALL_PORT")) : 0;
	cfg.ep_on = getenv("RELAY_CALL_EP") && !strcmp(getenv("RELAY_CALL_EP"), "1");
	cfg.scr_path = getenv("RELAY_CALL_SCRIPT") && *getenv("RELAY_CALL_SCRIPT") ? getenv("RELAY_CALL_SCRIPT") : NULL;
	cfg.tpl_path = getenv("RELAY_CALL_TEMPLATE") && *getenv("RELAY_CALL_TEMPLATE") ? getenv("RELAY_CALL_TEMPLATE") : NULL;
	if (getenv("RELAY_CALL_MEDIA_PORT") && *getenv("RELAY_CALL_MEDIA_PORT")) {
		int mp = atoi(getenv("RELAY_CALL_MEDIA_PORT"));
		if (mp > 0 && mp < 65536)
			cfg.rb_port = mp;
	}
	cfg.arp_answer = getenv("RELAY_ARP") && !strcmp(getenv("RELAY_ARP"), "1");
	if (getenv("RELAY_GUARD_WAIT") && atof(getenv("RELAY_GUARD_WAIT")) > 0)
		cfg.guard_wait = atof(getenv("RELAY_GUARD_WAIT"));
	cfg.poll_base = getenv("RELAY_POLL_BASE") ? atoi(getenv("RELAY_POLL_BASE")) : 0;
	if (getenv("RELAY_CCTV_HOSTS")) {   /* the camera servers of the wallpad's CCTV screen, channel order */
		char cb[200], *save = NULL;
		snprintf(cb, sizeof cb, "%s", getenv("RELAY_CCTV_HOSTS"));
		for (char *p = strtok_r(cb, " ,", &save); p && cfg.n_cctv < CCTV_MAX; p = strtok_r(NULL, " ,", &save)) {
			struct in_addr a;
			if (inet_aton(p, &a))
				cfg.cctv_hosts[cfg.n_cctv++] = a.s_addr;
		}
	}
	if (cfg.poll_base <= 0 || cfg.poll_base > 65472 || cfg.poll_base % 64)
		cfg.poll_base = 0;
	if (cfg.call_port < 0 || cfg.call_port > 65535)
		cfg.call_port = 0;
	ctl_open();
	if (cfg.state_path)
		unlink(cfg.state_path);
	struct sigaction sa = { .sa_handler = on_term };
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sa.sa_handler = on_usr1;
	sigaction(SIGUSR1, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	if (open_port(&a) || open_port(&b))
		return 1;
	/* both sockets read from now on: take the ports out of the bridge (the kernel stops forwarding) */
	for (int i = 0; i < 2; i++)
		if (bridged(rs.ports[i]->name) && run_ip_nomaster(rs.ports[i]->name)) {
			logm("could not take %s out of the bridge", rs.ports[i]->name);
			return 1;
		}
	drain(&a);
	drain(&b);
	logm("forwarding %s <-> %s (the kernel bridge no longer does)", a.name, b.name);
	if (cfg.learned_path && (cfg.n_splice || cfg.elev_port || cfg.ras_port)) {
		char ps[64] = "";
		for (int i = 0; i < cfg.n_splice; i++)
			snprintf(ps + strlen(ps), sizeof ps - strlen(ps), "%s%d", i ? " " : "", cfg.splice_ports[i]);
		logm("broker links: server -> wallpad ports [%s], elevator port %d (cache %gs), registration port %d (every %gs), learned set %s",
		     ps, cfg.elev_port, cfg.elev_cache_sec, cfg.ras_port, cfg.ras_ival, cfg.learned_path);
		const char *wi = getenv("RELAY_WP_IF");
		for (int i = 0; wi && i < 2; i++)
			if (!strcmp(wi, rs.ports[i]->name))
				rs.wp_guess = i;
		load_learned(1);
		scr_load();
	} else
		cfg.learned_path = NULL;   /* no broker links: plain relay */
	notify("READY=1\nSTATUS=forwarding");
	double tick = now(), check = tick, ltick = tick;
	/* link changes (a port put into br0) come at once over netlink; the 0.1 s sysfs check stays only without it */
	int nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_ROUTE);
	if (nl >= 0) {
		struct sockaddr_nl sa = { .nl_family = AF_NETLINK, .nl_groups = RTMGRP_LINK };
		if (bind(nl, (struct sockaddr *)&sa, sizeof sa) < 0) {
			close(nl);
			nl = -1;
		}
	}
	double check_every = nl >= 0 ? 1.0 : 0.1;
	struct pollfd pf[4] = { { .fd = a.fd, .events = POLLIN }, { .fd = b.fd, .events = POLLIN }, { .fd = rs.ctl_fd, .events = POLLIN },
	                        { .fd = nl, .events = POLLIN } };
	while (!rs.stop) {
		/* 50 ms while a connection needs its timers, else 0.5 s (nothing else is finer than a second); 10 ms while ringing */
		int busy = 0;
		for (int i = 0; i < MAXFLOW && !busy; i++)
			busy = flows[i].used;
		for (int i = 0; i < MAXCX && !busy; i++)
			busy = cxs[i].used;
		busy |= ras.pend || nl < 0;
		int r = poll(pf, 4, ep_ringing() ? 10 : busy ? 50 : 500);   /* 10 ms: the ring sound's 30 ms frames */
		if (r < 0 && errno != EINTR) {
			logm("poll: %s", strerror(errno));
			return 1;
		}
		if (r > 0) {
			for (int i = 0; i < 2; i++)
				for (int k = 0; k < 64 && (pf[i].revents & POLLIN); k++) {   /* until empty (EAGAIN): one syscall a frame */
					int got;
					if (pass(i, rs.link_fwd, &got) < 0) {
						logm("receive on %s: %s", rs.ports[i]->name, strerror(errno));
						return 1;
					}
					if (!got)
						break;
				}
			if (rs.ctl_fd >= 0 && (pf[2].revents & POLLIN))
				for (int k = 0; k < 16; k++) {
					ctl_read();
					struct pollfd t = { .fd = rs.ctl_fd, .events = POLLIN };
					if (poll(&t, 1, 0) <= 0)
						break;
				}
			if (nl >= 0 && (pf[3].revents & (POLLIN | POLLERR))) {   /* any link message (or an overflow): look at the ports now */
				char nb[8192];
				while (recv(nl, nb, sizeof nb, MSG_DONTWAIT) > 0)
					;
				check = 0;
			}
			if ((pf[0].revents | pf[1].revents) & (POLLERR | POLLNVAL)) {
				logm("socket error (interface gone?)");
				return 1;
			}
		}
		if (rs.dump) {
			rs.dump = 0;
			stats(&a, &b);
		}
		double t = now();
		if (cfg.learned_path) {
			broker_tick();
			ras_tick();
		}
		if (t - check >= check_every) {   /* a port put back into the bridge: stop at once (no frame twice) */
			check = t;
			int br = bridged(a.name) || bridged(b.name);
			if (br && rs.link_fwd) {
				logm("a port is in a bridge again: not forwarding (the kernel does)");
				rs.link_fwd = 0;   /* before the calls end: nothing more is sent from here (no DRQ) */
				for (int i = 0; i < MAXFLOW; i++) {   /* the kernel carries them now (same sequence numbers) */
					if (flows[i].used && !flows[i].done) {
						rs.finish_why = "bridge back";   /* a taken call cannot go on: lancap-events is told */
						flow_finish(&flows[i]);
					}
					flow_release(&flows[i]);
				}
				rs.media_ip = 0;
			} else if (!br && !rs.link_fwd)
				logm("no port in a bridge: forwarding again");
			rs.link_fwd = !br;
		}
		if (cfg.learned_path) {
			guard_tick(t);
			state_update();   /* every loop: an address guard trip or a new wallpad port shows at once (cheap when nothing changed) */
		}
		if (cfg.learned_path && t - ltick >= 5) {
			ltick = t;
			load_learned(0);
			scr_load();
		}
		if (t - tick >= 1) {
			tick = t;
			broker_carrier_tick();
			notify("WATCHDOG=1");
		}
	}
	stats(&a, &b);
	if (cfg.state_path)
		unlink(cfg.state_path);
	logm("stopped");
	return 0;
}
