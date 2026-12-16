/* lancap-relay: what the broker does with a frame that arrived on a port (before it is passed on) */
#include "state.h"
#include "broker.h"
#include "learned.h"
#include "tcp.h"
#include "elev.h"
#include "ras.h"
#include "ep.h"
#include "media.h"
#include "cctv.h"

static int is_accept_port(int p)
{
	for (int i = 0; i < cfg.n_accept; i++)
		if (cfg.accept_ports[i] == p)
			return 1;
	return 0;
}

int is_splice_port(int p)
{
	for (int i = 0; i < cfg.n_splice; i++)
		if (cfg.splice_ports[i] == p)
			return 1;
	return 0;
}

/* Cable moves (security pass 2026-12-11): a real swap needs the cables re-plugged, so the wallpad's port may move only
 * before frames confirmed it in this run, or within 60 s of a link change on either port. Otherwise a host on the
 * complex network that sends three frames with the wallpad's MAC would move it and end every call. */
static double link_changed_at = -1e9;
static int wp_confirmed;
static char carrier_seen[2][24];

void broker_carrier_tick(void)   /* once a second */
{
	for (int i = 0; i < 2; i++) {
		char path[96], v[24] = "";
		if (!rs.ports[i] || !rs.ports[i]->name)
			continue;
		snprintf(path, sizeof path, "/sys/class/net/%s/carrier_changes", rs.ports[i]->name);
		FILE *fp = fopen(path, "re");
		if (!fp)
			continue;
		if (!fgets(v, sizeof v, fp))
			v[0] = 0;
		fclose(fp);
		if (carrier_seen[i][0] && strcmp(carrier_seen[i], v))
			link_changed_at = now();
		snprintf(carrier_seen[i], sizeof carrier_seen[i], "%s", v);
	}
}

/* every frame that arrived on port pi (no VLAN tag); returns 1 when the broker took it (not to be forwarded) */
int broker_frame(int pi, const unsigned char *f, size_t len)
{
	if (!rs.have_wp || len < 14)
		return 0;
	int from_wp = !memcmp(f + 6, rs.wp_mac, 6);
	uint16_t et = (uint16_t)(f[12] << 8 | f[13]);
	/* the wallpad's MAC on the other port: the cables were swapped. Three frames in a row before anything is dropped
	 * (one frame with that source address from the apartment side must not end the calls) */
	static int moved;
	static double refused_log;
	if (from_wp && rs.wp_port == pi) {
		moved = 0;
		wp_confirmed = 1;
	}
	if (from_wp && rs.wp_port >= 0 && rs.wp_port != pi && wp_confirmed && now() - link_changed_at > 60) {
		if (now() - refused_log > 60) {
			refused_log = now();
			logm("the wallpad MAC arrives on %s without a link change: ignored (a copied address?)", rs.ports[pi]->name);
		}
		moved = 0;
	} else if (from_wp && rs.wp_port != pi && (rs.wp_port < 0 || ++moved >= 3)) {
		int was = rs.wp_port;
		moved = 0;
		rs.wp_port = pi;   /* first: what ends a connection below must not go out toward the wallpad as if it were the server */
		if (was >= 0) {
			logm("the wallpad MAC now arrives on %s: connections dropped", rs.ports[pi]->name);
			for (int i = 0; i < MAXFLOW; i++)
				if (flows[i].used && !flows[i].done)
					flow_finish(&flows[i]);
		}
	}
	/* address guard: on the wallpad's port, the learned MAC with another IP, or the learned IP from another MAC (learned.c:
	 * with RELAY_GUARD_WAIT only when it lasts; the wallpad MAC with the learned IP ends the wait) */
	if (pi == rs.wp_port && rs.have_wp) {
		char a[16], b[16], why[120];
		/* only well-formed headers count: one malformed frame must not switch the broker off (found by fuzzing) */
		if (et == 0x0806 && len >= 42 && !memcmp(f + 14, "\x00\x01\x08\x00\x06\x04", 6)) {
			uint32_t spa;
			memcpy(&spa, f + 28, 4);
			if (!memcmp(f + 22, rs.wp_mac, 6) && spa && spa != rs.wp_ip) {
				ip_str(spa, a); ip_str(rs.wp_ip, b);
				snprintf(why, sizeof why, "the wallpad MAC announces %s (learned %s)", a, b);
				guard(why, GUARD_SELF);
			} else if (spa == rs.wp_ip && memcmp(f + 22, rs.wp_mac, 6)) {
				ip_str(spa, a);
				snprintf(why, sizeof why, "another MAC announces the wallpad address %s", a);
				guard(why, GUARD_OTHER);
			} else if (spa == rs.wp_ip)
				guard_seen_good();
		} else if (et == 0x0800 && len >= 34 && f[14] >> 4 == 4 && (f[14] & 15) >= 5 && len >= 14 + (size_t)(f[14] & 15) * 4
		           && csum16(f + 14, (size_t)(f[14] & 15) * 4, 0) == 0) {
			uint32_t sip;
			memcpy(&sip, f + 26, 4);
			if (from_wp && sip && sip != rs.wp_ip) {
				ip_str(sip, a); ip_str(rs.wp_ip, b);
				snprintf(why, sizeof why, "the wallpad MAC sends from %s (learned %s)", a, b);
				guard(why, GUARD_SELF);
			} else if (!from_wp && sip == rs.wp_ip) {
				ip_str(sip, a);
				snprintf(why, sizeof why, "another MAC sends from the wallpad address %s", a);
				guard(why, GUARD_OTHER);
			} else if (from_wp && sip == rs.wp_ip)
				guard_seen_good();
		}
	}
	if (cfg.ras_port && et == 0x0800 && rs.wp_port >= 0 && ras_frame(pi, f, len, from_wp))
		return 1;
	/* ARP: the broker is the wallpad toward the apartment network (§6). A request for the wallpad's address from the
	 * apartment side is answered with the wallpad's MAC; a request that claims the wallpad's address itself (a conflict)
	 * goes through unchanged. */
	if (cfg.arp_answer && et == 0x0806 && len >= 42 && rs.wp_port >= 0 && pi != rs.wp_port && splice_active()) {
		uint32_t tpa, spa;
		memcpy(&tpa, f + 38, 4);
		memcpy(&spa, f + 28, 4);
		if (f[14] == 0 && f[15] == 1 && f[16] == 8 && f[17] == 0 && f[18] == 6 && f[19] == 4 && f[20] == 0 && f[21] == 1 &&
		    tpa == rs.wp_ip && spa != rs.wp_ip) {
			unsigned char r[60];
			memset(r, 0, sizeof r);
			memcpy(r, f + 22, 6);              /* to the asker (its sender hardware address) */
			memcpy(r + 6, rs.wp_mac, 6);
			r[12] = 0x08; r[13] = 0x06;
			memcpy(r + 14, f + 14, 6);         /* Ethernet, IPv4, 6, 4 */
			r[20] = 0; r[21] = 2;              /* reply */
			memcpy(r + 22, rs.wp_mac, 6);
			memcpy(r + 28, &rs.wp_ip, 4);
			memcpy(r + 32, f + 22, 6);
			memcpy(r + 38, f + 28, 4);
			struct port *p = rs.ports[pi];
			if (send(p->fd, r, sizeof r, MSG_DONTWAIT) < 0)
				p->drop++;
			else {
				p->tx++;
				cnt.n_arp++;
			}
			return 1;
		}
	}
	if (media_hold(pi, f, len, et))
		return 1;
	/* replies to the broker's own polls (TCP to POLL_PORT_BASE..+63 at the wallpad's address): lancap-events reads them
	 * on the apartment port and lancap-bridge's tc filter would drop them on the wallpad port anyway; not sent at all
	 * (decided here, dropped below: the elevator cache reads the reply first, and a connection of the wallpad's own that
	 * happens to use one of those ports is found first) */
	int poll_reply = 0;
	if (cfg.poll_base && et == 0x0800 && len >= 14 + 24 && pi != rs.wp_port && f[23] == 6 && (f[14] & 0x0f) >= 5) {
		size_t h = (size_t)(f[14] & 15) * 4;
		uint32_t d;
		memcpy(&d, f + 30, 4);
		if (len >= 14 + h + 4 && d == rs.wp_ip && ((f[14 + h + 2] << 8 | f[14 + h + 3]) & 0xffc0) == cfg.poll_base) {
			cnt.n_poll_drop++;
			poll_reply = 1;
		}
	}
	if (et != 0x0800 || len < 14 + 40)
		return poll_reply;
	const unsigned char *ip = f + 14;
	if ((ip[0] >> 4) != 4 || ip[9] != 6)
		return poll_reply;
	size_t ihl = (size_t)(ip[0] & 15) * 4, tot = (size_t)(ip[2] << 8 | ip[3]);
	if (ihl < 20 || tot > len - 14 || tot < ihl + 20 || (ip[6] & 0x3f) || ip[7])   /* fragments: not ours */
		return poll_reply;
	const unsigned char *t = ip + ihl;
	size_t thl = (size_t)(t[12] >> 4) * 4;
	if (thl < 20 || tot < ihl + thl)
		return poll_reply;
	uint32_t sip, dip;
	memcpy(&sip, ip + 12, 4);
	memcpy(&dip, ip + 16, 4);
	uint16_t sp = (uint16_t)(t[0] << 8 | t[1]), dpt = (uint16_t)(t[2] << 8 | t[3]);
	uint32_t seq = (uint32_t)t[4] << 24 | (uint32_t)t[5] << 16 | (uint32_t)t[6] << 8 | t[7];
	uint32_t ack = (uint32_t)t[8] << 24 | (uint32_t)t[9] << 16 | (uint32_t)t[10] << 8 | t[11];
	uint8_t flags = t[13];
	uint16_t win = (uint16_t)(t[14] << 8 | t[15]);
	const unsigned char *d = t + thl;
	size_t n = tot - ihl - thl;
	int mss = 0;
	for (size_t o = 20; o + 1 < thl;) {
		uint8_t k = t[o];
		if (k == 0)
			break;
		if (k == 1) { o++; continue; }
		uint8_t kl = t[o + 1];
		if (kl < 2 || o + kl > thl)
			break;
		if (k == 2 && kl == 4)
			mss = t[o + 2] << 8 | t[o + 3];
		o += kl;
	}
	elev_seen(pi, sp, dip, ip, d, n);
	struct leg *l;
	struct flow *fl = flow_find(sip, sp, dip, dpt, &l);
	if (fl && fl->done && (flags & (F_SYN | F_ACK | F_RST)) == F_SYN && l == &fl->c && seq != fl->c.irs) {
		flow_release(fl);   /* the same addresses and ports again: a new connection */
		fl = NULL;
	}
	if (fl) {
		if (l->port != pi)   /* the same addresses on the wrong port: not this connection's peer */
			return 0;
		on_seg(fl, l, flags, seq, ack, win, d, n, mss);
		return 1;
	}
	if (poll_reply)
		return 1;
	if (!splice_active())
		return 0;
	/* a segment of a broker link (7001, 1720) the broker does not know (any more): the broker is the end of those
	 * connections on both sides, so it never goes through (a late FIN of the wallpad reached the server, 2026-12-09) */
	if ((flags & (F_SYN | F_ACK | F_RST)) != F_SYN) {
		if (ended_recently(sip, sp, dip, dpt)) {
			cnt.n_stray++;
			return 1;
		}
		return 0;
	}
	int mode = 0;
	if (pi == rs.wp_port && from_wp && sip == rs.wp_ip && cfg.elev_port && dpt == cfg.elev_port)
		mode = M_ELEV;
	else if (pi == rs.wp_port && from_wp && sip == rs.wp_ip && dpt == 80 && cctv_index(dip) >= 0)
		mode = M_CCTV;   /* the wallpad's CCTV screen (cctv.c) */
	else if (pi != rs.wp_port && dip == rs.wp_ip && !memcmp(f, rs.wp_mac, 6) && is_splice_port(dpt))
		mode = M_THROUGH;
	if (!mode)
		return 0;
	fl = flow_new();
	flow_clear(fl);
	fl->used = 1;
	fl->mode = mode;
	fl->cip = sip; fl->cport = sp; fl->rip = dip; fl->rport = dpt;
	fl->call = mode == M_THROUGH && cfg.call_port && dpt == cfg.call_port;
	fl->own_c = mode == M_THROUGH && !fl->call && pi != rs.wp_port && is_accept_port(dpt);   /* from the apartment side only */
	fl->born = fl->last = now();
	if (fl->call && pi != rs.wp_port && ep_new(fl))
		fl->own_c = 1;   /* the broker answers the station at once, as the wallpad (the endpoint, above) */
	int other_port = !pi;
	uint16_t id = (uint16_t)(ip[4] << 8 | ip[5]);
	/* toward the connecting side: as the other end (its addresses as the connecting side used them) */
	leg_hdr(&fl->c, pi, f + 6, f, dip, sip, dpt, sp, mode == M_ELEV ? (cache.valid ? cache.ttl : 64) : 64,
	        mode == M_ELEV ? (cache.valid ? cache.df : 1) : 1, (uint16_t)rand());
	fl->c.syn_rcvd = 1;
	fl->c.irs = seq;
	fl->c.rcv_nxt = seq + 1;
	fl->c.peer_win = win;
	fl->c.mss = mss ? (uint16_t)(mss < MSS_MAX ? (mss < 128 ? 128 : mss) : MSS_MAX) : 536;
	/* toward the other side: as the connecting side (its own frame's addresses) */
	leg_hdr(&fl->r, other_port, f, f + 6, sip, dip, sp, dpt, ip[8], (ip[6] & 0x40) != 0, id);
	if (mode == M_THROUGH) {
		fl->r_open = 1;
		cnt.n_through++;
		open_leg(fl, &fl->r, seq, 0);   /* the connecting side's own initial sequence number */
		if (fl->own_c) {   /* the broker is the wallpad toward the caller: it answers now, whatever the wallpad does */
			cnt.n_accepted++;
			open_leg(fl, &fl->c, rand_iss(), 1);
		}
	} else
		open_leg(fl, &fl->c, rand_iss(), 1);
	return 1;
}
