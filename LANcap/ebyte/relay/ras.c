/* lancap-relay: registration keep-alive (H.225 RAS) */
#include "state.h"
#include "learned.h"
#include "ras.h"
#include "ep_msg.h"

/* -------------------------------------------------------------------------------------------------------- */
/* registration keep-alive (H.225 RAS, UDP 1719; WALLPAD_PROXY.md §4.8, user approval 2026-12-08)            */
/* -------------------------------------------------------------------------------------------------------- */
/* The wallpad re-registers with the gatekeeper every 6 minutes (RRQ, reply RCF). Over 253 of them only the 16-bit
 * requestSeqNum (payload bytes 2-3) changed; the reply echoes it and is otherwise the same. So: an RRQ the server
 * confirmed becomes the template. The wallpad's next RRQ that equals it apart from the number is answered by the
 * broker (the stored RCF with the wallpad's number); the broker sends the template to the server itself every
 * RELAY_RAS_IVAL seconds (with the newest number the wallpad used). Everything else on 1719 (calls: ARQ/DRQ, a first
 * registration, anything different) goes through unchanged.
 * The broker is the wallpad toward the apartment network (WALLPAD_PROXY.md §6): it keeps registering whether the
 * wallpad registers or not, and a confirmed template is kept in RELAY_RAS_SAVE (tmpfs, written when it changes;
 * lancap-events copies it to flash, RELAY_RAS_LOAD, through its short rw window), read at start and when the broker
 * links come on, so registration goes on without the wallpad, also after a reboot.
 * When the server does not answer the broker (3 tries), the wallpad's RRQs go to the server again and the broker tries
 * again every RELAY_RAS_IVAL; when it rejects the broker, the template is dropped. */

/* a frame of ours (UDP): a new IP id, checksums made again; sent on port pi */
int ras_tx(unsigned char *f, size_t len, int pi)
{
	size_t ihl, n;
	unsigned char *pl = (unsigned char *)udp_of(f, len, &ihl, &n);
	if (!pl)
		return -1;
	unsigned char *ip = f + 14, *u = ip + ihl;
	ras.ipid++;
	ip[4] = ras.ipid >> 8; ip[5] = ras.ipid & 0xff;
	ip[10] = ip[11] = 0;
	uint16_t c = csum16(ip, ihl, 0);
	ip[10] = c >> 8; ip[11] = c & 0xff;
	if (u[6] || u[7]) {   /* the sender used a UDP checksum: so do we */
		size_t ul = n + 8;
		uint32_t s = 0;
		for (int i = 12; i < 20; i += 2)
			s += (uint32_t)(ip[i] << 8 | ip[i + 1]);
		s += 17 + (uint32_t)ul;
		u[6] = u[7] = 0;
		c = csum16(u, ul, s);
		if (!c)
			c = 0xffff;
		u[6] = c >> 8; u[7] = c & 0xff;
	}
	struct port *p = rs.ports[pi];
	if (send(p->fd, f, len, MSG_DONTWAIT) < 0) {
		p->drop++;
		return -1;
	}
	p->tx++;
	return 0;
}

/* a stored frame with another requestSeqNum: sent on port pi */
static int ras_send(const unsigned char *src, size_t len, int pi, uint16_t seq)
{
	unsigned char f[RAS_FRAME];
	size_t ihl, n;
	memcpy(f, src, len);
	unsigned char *pl = (unsigned char *)udp_of(f, len, &ihl, &n);
	if (!pl || n < 4)
		return -1;
	pl[2] = seq >> 8; pl[3] = seq & 0xff;
	return ras_tx(f, len, pi);
}

/* a template's signature: addresses, ports, payload without the number (not the IP id or checksums) */
static uint32_t ras_sig(const unsigned char *f, size_t len)
{
	size_t ihl, n;
	const unsigned char *pl = udp_of(f, len, &ihl, &n);
	uint32_t h = 2166136261u;
	if (!pl)
		return 0;
	const unsigned char *ip = f + 14;
	for (size_t i = 0; i < 14; i++)
		h = (h ^ f[i]) * 16777619u;
	for (size_t i = 12; i < 20; i++)
		h = (h ^ ip[i]) * 16777619u;
	for (size_t i = 0; i < 4; i++)
		h = (h ^ pl[(ptrdiff_t)i - 8]) * 16777619u;
	for (size_t i = 0; i < n; i++)
		h = (h ^ (i == 2 || i == 3 ? 0 : pl[i])) * 16777619u;
	return h;
}

static void ras_store(void)
{
	if (!cfg.ras_save)
		return;
	/* tmpfs: written on every confirmation (the number moves); lancap-events copies it to flash only when the
	 * template itself changed */
	uint32_t sig = ras_sig(ras.rrq, ras.rrq_len) * 31u + ras_sig(ras.rcf, ras.rcf_len);
	char tmp[256];
	if (tmp_path(tmp, sizeof tmp, cfg.ras_save, "registration") < 0)
		return;
	FILE *f = fopen(tmp, "w");
	if (!f) {
		logm("registration: cannot write %s: %s", tmp, strerror(errno));
		return;
	}
	fprintf(f, "# the wallpad's registration (RRQ to the server, its RCF) as the broker keeps it; private\nRRQ=");
	for (size_t i = 0; i < ras.rrq_len; i++)
		fprintf(f, "%02x", ras.rrq[i]);
	fprintf(f, "\nRCF=");
	for (size_t i = 0; i < ras.rcf_len; i++)
		fprintf(f, "%02x", ras.rcf[i]);
	fprintf(f, "\nSEQ=%u\nSIG=%08x\n", ras.srv_seq, sig);
	if (fclose(f) == 0 && rename(tmp, cfg.ras_save) == 0) {
		if (sig != ras.saved_sig)
			logm("registration: template saved in %s", cfg.ras_save);
		ras.saved_sig = sig;
	} else
		unlink(tmp);
}


/* the saved template, if it is the wallpad's (its MAC and address): in use at once, first own RRQ in a few seconds */
static void ras_load(void)
{
	if (!cfg.ras_port || ras.have_rrq)
		return;
	const char *from = cfg.ras_save;
	FILE *f = cfg.ras_save ? fopen(cfg.ras_save, "r") : NULL;
	if (!f && cfg.ras_load_path)
		f = fopen(from = cfg.ras_load_path, "r");
	if (!f)
		return;
	static char line[2 * RAS_FRAME + 16];
	unsigned char q[RAS_FRAME], c[RAS_FRAME];
	size_t qn = 0, cn = 0;
	unsigned seq = 0;
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!strncmp(line, "RRQ=", 4))
			qn = unhex(line + 4, q, sizeof q);
		else if (!strncmp(line, "RCF=", 4))
			cn = unhex(line + 4, c, sizeof c);
		else if (!strncmp(line, "SEQ=", 4))
			seq = (unsigned)strtoul(line + 4, NULL, 10);
	}
	fclose(f);
	size_t ihl, n;
	uint32_t a;
	if (qn == (size_t)-1 || cn == (size_t)-1 || !qn || !cn || !udp_of(q, qn, &ihl, &n) || !udp_of(c, cn, &ihl, &n) ||
	    memcmp(q + 6, rs.wp_mac, 6) || memcmp(c, rs.wp_mac, 6) || (memcpy(&a, q + 26, 4), a != rs.wp_ip) ||
	    (memcpy(&a, c + 30, 4), a != rs.wp_ip)) {
		logm("registration: %s is not the wallpad's (or damaged): not used", from);
		return;
	}
	memcpy(ras.rrq, q, qn);
	ras.rrq_len = qn;
	memcpy(ras.rcf, c, cn);
	ras.rcf_len = cn;
	ras.saved_sig = ras_sig(q, qn) * 31u + ras_sig(c, cn);
	/* the flash copy's number may be old (written only when the template changed): step well past it */
	ras.wp_seq = ras.srv_seq = ras.rrq_seq = (uint16_t)(seq + (from == cfg.ras_save ? 0 : 64));
	ras.have_rrq = 1;
	ras.valid = 1;
	ras.stale = 1;   /* not confirmed yet: the wallpad's RRQs go to the server until the server answers the broker */
	ras.pend = 0;
	ras.next_at = now() + 5;
	logm("registration: saved template from %s; the broker registers in 5 s", from);
}

void ras_drop(const char *why)
{
	if (ras.valid || ras.have_rrq)
		logm("registration: %s; the wallpad's next RRQ goes to the server", why);
	ras.valid = ras.have_rrq = ras.pend = ras.stale = 0;
}


/* 1719 frames; returns 1 when the broker took the frame */
int ras_frame(int pi, const unsigned char *f, size_t len, int from_wp)
{
	size_t ihl, n;
	const unsigned char *pl = udp_of(f, len, &ihl, &n);
	if (!pl || n < 3 || len > RAS_FRAME)   /* a DRQ/DCF can be 3 bytes */
		return 0;
	const unsigned char *ip = f + 14, *u = ip + ihl;
	uint16_t sp = (uint16_t)(u[0] << 8 | u[1]), dpt = (uint16_t)(u[2] << 8 | u[3]);
	uint32_t sip, dip;
	memcpy(&sip, ip + 12, 4);
	memcpy(&dip, ip + 16, 4);
	uint16_t seq = n >= 4 ? (uint16_t)(pl[2] << 8 | pl[3]) : 0;
	uint8_t kind = pl[0];
	double t = now();
	if (pi == rs.wp_port && from_wp && sip == rs.wp_ip && dpt == cfg.ras_port) {
		if (kind != 0x0e || n < 4) {   /* not an RRQ: a call's ARQ/DRQ the broker answers (its endpoint calls), else to the server */
			if (ep_ras_wallpad(pl, n))
				return 1;   /* answered by the broker: the server never sees that number */
			size_t so = (kind >> 2) == 15 ? 1 : 2;   /* to the server: the broker's own next number comes after it */
			if (n >= so + 2 && ras.have_rrq) {
				uint16_t s = (uint16_t)(pl[so] << 8 | pl[so + 1]);
				if ((int16_t)(s - ras.wp_seq) > 0)
					ras.wp_seq = s;
			}
			return 0;
		}
		ras.wp_at = t;
		ras.wp_seq = seq;
		size_t rihl, rn;
		const unsigned char *rp = ras.valid && !ras.stale ? udp_of(ras.rrq, ras.rrq_len, &rihl, &rn) : NULL;
		if (rp && splice_active() && ras.rrq_len == len && !memcmp(ras.rrq, f, 14) &&
		    !memcmp(ras.rrq + 14 + 12, ip + 12, 8) && !memcmp(rp - 8, u, 4) && rn == n &&
		    !memcmp(rp, pl, 2) && !memcmp(rp + 4, pl + 4, n - 4) && t - ras.ok_at < 2 * cfg.ras_ival + 60) {
			if (ras_send(ras.rcf, ras.rcf_len, rs.wp_port, seq) == 0) {
				cnt.n_ras_local++;
				return 1;
			}
			return 0;
		}
		/* new or different: to the server; it becomes the template when the server confirms it */
		memcpy(ras.rrq, f, len);
		ras.rrq_len = len;
		ras.rrq_seq = seq;
		ras.srv_seq = seq;
		ras.have_rrq = 1;
		ras.valid = 0;
		ras.stale = 0;
		ras.pend = 0;
		ras.own_at = 0;   /* the reply to this number is the wallpad's, even if the broker used the number too */
		cnt.n_ras_fwd++;
		return 0;
	}
	if (pi != rs.wp_port && sp == cfg.ras_port && dip == rs.wp_ip && ep_ras_reply(pl, n))
		return 1;   /* the server's answer to the broker's own ARQ/DRQ */
	if (n < 4)
		return 0;
	int reply = kind >= 0x10 && kind <= 0x17;   /* RCF (0x12) or RRJ (0x14..): other server messages are not replies */
	if (pi != rs.wp_port && sp == cfg.ras_port && dip == rs.wp_ip && reply && !ras.pend && ras.own_at && seq == ras.own_seq &&
	    t - ras.own_at < 15) {
		return 1;   /* a late reply to the broker's own RRQ: the wallpad did not ask for it */
	}
	if (pi != rs.wp_port && sp == cfg.ras_port && dip == rs.wp_ip && !memcmp(f, rs.wp_mac, 6) && ras.have_rrq) {
		int own = ras.pend && seq == ras.own_seq && reply;
		size_t qihl, qn;
		const unsigned char *qp = udp_of(ras.rrq, ras.rrq_len, &qihl, &qn);
		/* only a reply from where the stored RRQ went, to its port */
		if (!qp || memcmp(ras.rrq + 14 + 16, ip + 12, 4) || dpt != (uint16_t)(qp[-8] << 8 | qp[-7]))
			return 0;
		if (kind == 0x12 && (own || (!ras.valid && seq == ras.rrq_seq))) {
			memcpy(ras.rcf, f, len);
			ras.rcf_len = len;
			if (!ras.valid || ras.stale)
				logm("registration: the server confirmed %s RRQ; the broker answers the wallpad's and registers every %gs",
				     own ? "the broker's" : "the wallpad's", cfg.ras_ival);
			ras.valid = 1;
			ras.stale = 0;
			ras.ok_at = t;
			ras.next_at = t + cfg.ras_ival;
			ras.pend = 0;
			ras.tries = 0;
			ras_store();
			if (own) {
				cnt.n_ras_own++;
				return 1;
			}
			return 0;
		}
		if (own) {   /* reject or anything else to the broker's RRQ: the wallpad registers itself again */
			char why[64];
			snprintf(why, sizeof why, "the server answered the broker's RRQ with %02x", kind);
			cnt.n_ras_fail++;
			ras_drop(why);
			return 1;
		}
	}
	return 0;
}

void ras_tick(void)
{
	if (!cfg.ras_port)
		return;
	if (!splice_active()) {
		ras.load_done = 0;
		if (ras.valid)
			ras_drop("broker links off");
		return;
	}
	if (!ras.load_done) {   /* links on (start, or back): the saved template, if the wallpad has not given one */
		ras.load_done = 1;
		ras_load();
	}
	if (!ras.valid)
		return;
	double t = now();
	/* the wallpad silent or gone: the broker registers for it all the same (it is the wallpad toward the server) */
	if (ras.pend) {
		if (t - ras.pend_at < RAS_TRY_SEC)
			return;
		if (ras.tries >= RAS_TRIES) {
			cnt.n_ras_fail++;
			if (!ras.stale)
				logm("registration: no answer from the server to the broker's RRQ; the wallpad's go to the server, "
				     "the broker tries again every %gs", cfg.ras_ival);
			ras.stale = 1;
			ras.pend = 0;
			ras.next_at = t + cfg.ras_ival;
			return;
		}
	} else if (t < ras.next_at)
		return;
	else {
		/* the wallpad's newest number, unless the server saw it already: then the next one */
		ras.own_seq = (int16_t)(ras.wp_seq - ras.srv_seq) > 0 ? ras.wp_seq : (uint16_t)(ras.srv_seq + 1);
		ras.srv_seq = ras.own_seq;
		ras.tries = 0;
	}
	ras.pend = 1;
	ras.pend_at = ras.own_at = t;
	ras.tries++;
	ras_send(ras.rrq, ras.rrq_len, !rs.wp_port, ras.own_seq);
}
