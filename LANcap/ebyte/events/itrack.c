/* Intercom relay: following each signalling connection (both sides' sequence numbers, timestamps, addresses and the
 * wallpad's unacknowledged bytes), and sending frames as one of the call's devices (wire_send is the only way out). */
#include "irelay.h"
#include "ev.h"
#include "pkt.h"
#include "sides.h"
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_packet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef PACKET_QDISC_BYPASS
#define PACKET_QDISC_BYPASS 20
#endif

int sgt(uint32_t a, uint32_t b)   /* TCP sequence a after b */
{
	uint32_t d = a - b;
	return d && d < 0x80000000u;
}

static struct h323c *conns_h[9];
static int nh;

struct h323c *h323_conn(const char *ck)
{
	int i;
	for (i = 0; i < nh; i++)
		if (!strcmp(conns_h[i]->ck, ck))
			return conns_h[i];
	return NULL;
}

static void h_free(struct h323c *h)
{
	free(h->setup);
	free(h->wconn);
	buf_free(&h->wb);
	free(h);
}

void h323_conn_del(const char *ck)
{
	int i;
	for (i = 0; i < nh; i++)
		if (!strcmp(conns_h[i]->ck, ck)) {
			h_free(conns_h[i]);
			conns_h[i] = conns_h[--nh];
			return;
		}
}

void h323_keep(unsigned char **dst, int *dl, const unsigned char *m, int len)
{
	*dst = malloc((size_t)len + 1);
	if (!*dst)
		abort();
	memcpy(*dst, m, (size_t)len);
	*dl = len;
}

/* ---- IP identification: what the relay sends as a device goes on from that device's last frame ---- */
static struct { unsigned char ip[4]; uint16_t id; } ipids[16];
static int nipids;

void ip_id_set(const unsigned char ip[4], uint16_t id)
{
	int i;
	for (i = 0; i < nipids; i++)
		if (!memcmp(ipids[i].ip, ip, 4))
			break;
	if (i == nipids) {
		if (nipids == 16)
			return;
		nipids++;
		memcpy(ipids[i].ip, ip, 4);
	}
	ipids[i].id = id;
}

void ip_id_clear(void) { nipids = 0; }

static int ts_opt(const unsigned char *o, int n, uint32_t *tv, uint32_t *te)   /* TCP timestamps option */
{
	int i = 0;
	while (i < n) {
		int k = o[i];
		if (k == 0)
			break;
		if (k == 1) {
			i++;
			continue;
		}
		if (i + 1 >= n)
			break;
		int l = o[i + 1];
		if (l < 2)
			break;
		if (k == 8 && l == 10 && i + 10 <= n) {
			*tv = get32(o + i + 2);
			*te = get32(o + i + 6);
			return 1;
		}
		i += l;
	}
	return 0;
}

void relay_track(struct seg *t, int to_wp, const char *ck)
{
	if (RL)
		ip_id_set(t->sab, t->id);
	struct h323c *hc = h323_conn(ck);
	if (!hc) {
		if (nh >= 8) {   /* bounded: forget the oldest connection that is not the call now */
			int o = -1, i;
			for (i = 0; i < nh; i++)
				if ((!RL || strcmp(conns_h[i]->ck, RL->ck)) && (o < 0 || conns_h[i]->at < conns_h[o]->at))
					o = i;
			if (o >= 0) {
				h_free(conns_h[o]);
				conns_h[o] = conns_h[--nh];
			}
		}
		if (nh >= 9)
			return;
		hc = calloc(1, sizeof *hc);
		if (!hc)
			abort();
		snprintf(hc->ck, sizeof hc->ck, "%s", ck);
		conns_h[nh++] = hc;
	}
	hc->at = mono_f();
	struct tdir *d = to_wp ? &hc->c : &hc->w;
	int plen = t->plen;
	uint32_t end = t->seq + (uint32_t)plen + ((t->fl & 0x02) ? 1 : 0) + ((t->fl & 0x01) ? 1 : 0);
	if (!d->has_nxt || sgt(end, d->nxt)) {
		d->nxt = end;
		d->has_nxt = 1;
	}
	if ((t->fl & 0x10) && (!d->has_ack || sgt(t->ack, d->ack))) {
		d->ack = t->ack;
		d->has_ack = 1;
	}
	d->win = t->win;
	d->has_win = 1;
	snprintf(d->smac, sizeof d->smac, "%s", t->smac);
	snprintf(d->dmac, sizeof d->dmac, "%s", t->dmac);
	d->ttl = t->ttl;
	if (t->fl & 0x01)
		d->fin = 1;
	if (t->fl & 0x04)
		d->rst = 1;
	uint32_t tv, te;
	if (ts_opt(t->o, t->olen, &tv, &te)) {
		d->tsv = tv;
		d->tse = te;
		d->tsat = mono_f();
		d->has_ts = 1;
	}
	if (!to_wp && plen) {   /* the wallpad's bytes until the caller acknowledged them (sent again at a takeover) */
		if (!hc->has_wb) {
			hc->has_wb = 1;
			hc->wb_base = t->seq;
			buf_clear(&hc->wb);
		}
		uint32_t rel = t->seq - hc->wb_base;
		const unsigned char *p = t->p;
		int pl = plen;
		if (rel >= 0x80000000u) {
			uint32_t skip = (uint32_t)(0x100000000ULL - rel);
			if (skip < (uint32_t)plen) {
				p += skip;
				pl -= (int)skip;
			} else {
				pl = 0;
			}
			rel = 0;
		}
		if (rel <= hc->wb.len) {
			long nw = (long)rel + pl - (long)hc->wb.len;
			if (nw > 0)
				buf_add(&hc->wb, p + pl - nw, (size_t)nw);
		} else {   /* bytes never seen: start again here */
			hc->wb_base = t->seq;
			buf_clear(&hc->wb);
			buf_add(&hc->wb, t->p, (size_t)plen);
		}
	}
	if (hc->has_wb && hc->c.has_ack) {
		uint32_t k = hc->c.ack - hc->wb_base;
		if (k && k < 0x80000000u) {
			if (k >= hc->wb.len)
				buf_clear(&hc->wb);
			else
				buf_drop(&hc->wb, k);
			hc->wb_base = hc->c.ack;
		}
		if (hc->wb.len > 16384) {
			hc->wb_base = hc->wb_base + (uint32_t)hc->wb.len - 16384;
			buf_drop(&hc->wb, hc->wb.len - 16384);
		}
	}
	if (to_wp && RL && !strcmp(RL->ck, ck) && (RL->state == RL_RELAY || RL->state == RL_CLOSING))
		relay_from_caller(t, plen);
}

/* ---- sending: never while INTERCOM_RELAY is off, the port roles are not confirmed, or the kill switch exists ---- */
static struct { char ifn[64]; int fd, idx; } wsock[2];
static int nwsock;

int wire_ok(void)
{
	return RELAY_ON && sides_ready() && !kill_switch();
}

int wire_send(const char *ifn, unsigned char *f, int len)
{
	int i;
	if (!wire_ok())
		return 0;
	for (i = 0; i < nwsock; i++)
		if (!strcmp(wsock[i].ifn, ifn))
			break;
	if (i == nwsock) {
		char path[160], v[32] = "";
		snprintf(path, sizeof path, "/sys/class/net/%s/ifindex", ifn);
		FILE *h = fopen(path, "re");
		if (!h)
			return 0;
		if (!fgets(v, sizeof v, h))
			v[0] = 0;
		fclose(h);
		int fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, 0), one = 1;
		if (fd < 0) {
			logmsg("relay: raw socket: %s", strerror(errno));
			return 0;
		}
		if (setsockopt(fd, SOL_PACKET, PACKET_QDISC_BYPASS, &one, sizeof one) < 0) {   /* past the call's own egress filters */
			logmsg("relay: PACKET_QDISC_BYPASS: %s", strerror(errno));
			close(fd);
			return 0;
		}
		if (nwsock == 2) {
			close(wsock[1].fd);
			nwsock = 1;
		}
		i = nwsock++;
		snprintf(wsock[i].ifn, sizeof wsock[i].ifn, "%s", ifn);
		wsock[i].fd = fd;
		wsock[i].idx = (int)perl_num(v);
	}
	if (len < 60) {
		memset(f + len, 0, (size_t)(60 - len));
		len = 60;
	}
	struct sockaddr_ll sa;
	memset(&sa, 0, sizeof sa);
	sa.sll_family = AF_PACKET;
	sa.sll_protocol = htons(0x0800);
	sa.sll_ifindex = wsock[i].idx;
	sa.sll_hatype = 1;
	sa.sll_halen = 6;
	memcpy(sa.sll_addr, f, 6);
	ST.relay_frames++;
	if (sendto(wsock[i].fd, f, (size_t)len, 0, (struct sockaddr *)&sa, sizeof sa) >= 0)
		return 1;
	logmsg("relay: send on %s: %s", ifn, strerror(errno));
	return 0;
}

/* Ethernet + IPv4 around an L4 segment, as the real device's frames carry them: DF on TCP, not on RTP; the
 * identification goes on from the sender's last frame. out needs 14 + 20 + l4len + 60 bytes. */
int ip_frame(const char *smac, const char *dmac, const unsigned char sip[4], const unsigned char dip[4], int proto,
	     const unsigned char *l4, int l4len, int ttl, unsigned char *out)
{
	int i;
	uint16_t id;
	for (i = 0; i < nipids; i++)
		if (!memcmp(ipids[i].ip, sip, 4))
			break;
	if (i < nipids)
		id = (uint16_t)(ipids[i].id + 1);
	else
		id = (uint16_t)(rnd32() & 0xffff);
	ip_id_set(sip, id);
	memset(out, 0, 12);
	mac_parse(dmac, out);
	mac_parse(smac, out + 6);
	out[12] = 0x08;
	out[13] = 0x00;
	unsigned char *ip = out + 14;
	ip[0] = 0x45;
	ip[1] = 0;
	put16(ip + 2, (uint16_t)(20 + l4len));
	put16(ip + 4, id);
	put16(ip + 6, proto == 6 ? 0x4000 : 0);
	ip[8] = (unsigned char)(ttl ? ttl : 64);
	ip[9] = (unsigned char)proto;
	ip[10] = ip[11] = 0;
	memcpy(ip + 12, sip, 4);
	memcpy(ip + 16, dip, 4);
	put16(ip + 10, inet_csum(ip, 20));
	memcpy(ip + 20, l4, (size_t)l4len);
	return 14 + 20 + l4len;
}

/* to the caller as the wallpad (apartment port), or to the wallpad as the caller (wallpad port) */
int tcp_out(int to_c, uint32_t seq, uint8_t fl, const unsigned char *d, int dl)
{
	struct h323c *hc = h323_conn(RL->ck);
	if (!hc)
		return 0;
	struct tdir *me = to_c ? &hc->w : &hc->c, *peer = to_c ? &hc->c : &hc->w;
	unsigned char sip[4], dip[4], tcp[20 + 12 + 2048], fr[14 + 20 + sizeof tcp + 60];
	int sp = to_c ? H323_PORT : RL->cport, dp = to_c ? RL->cport : H323_PORT, ol = 0;
	ip_parse(to_c ? RL->wip : RL->cip, sip);
	ip_parse(to_c ? RL->cip : RL->wip, dip);
	if (dl > 2048)
		dl = 2048;
	if (me->has_ts) {   /* the connection uses timestamps: keep them going as that device would (1 kHz assumed) */
		uint32_t tv = me->tsv + (uint32_t)(long long)((mono_f() - me->tsat) * 1000) + 1;
		if (me->has_tsl && !sgt(tv, me->tsl))
			tv = me->tsl + 1;
		me->tsl = tv;
		me->has_tsl = 1;
		tcp[20] = 1;
		tcp[21] = 1;
		tcp[22] = 8;
		tcp[23] = 10;
		put32(tcp + 24, tv);
		put32(tcp + 28, peer->has_ts ? peer->tsv : 0);
		ol = 12;
	}
	put16(tcp, (uint16_t)sp);
	put16(tcp + 2, (uint16_t)dp);
	put32(tcp + 4, seq);
	put32(tcp + 8, peer->has_nxt ? peer->nxt : 0);
	tcp[12] = (unsigned char)(((20 + ol) / 4) << 4);
	tcp[13] = fl;
	put16(tcp + 14, me->has_win ? me->win : 5840);
	put16(tcp + 16, 0);
	put16(tcp + 18, 0);
	if (dl)
		memcpy(tcp + 20 + ol, d, (size_t)dl);
	int tl = 20 + ol + dl;
	put16(tcp + 16, l4_csum(sip, dip, 6, tcp, (size_t)tl));
	int n = ip_frame(me->smac, me->dmac, sip, dip, 6, tcp, tl, me->ttl, fr);
	return wire_send(to_c ? WAN_IF : LAN_IF, fr, n);
}
