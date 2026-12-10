/* lancap-relay: the ring sound to the lobby station while nobody has answered */
#include "state.h"
#include "learned.h"
#include "ring.h"
#include "ringback.h"   /* relay/make-ringback.sh */

/* The ring sound to the station while nobody has answered (user 2026-12-09: "링소리만 전송", microphone sound only
 * after the call is answered). The wallpad's microphone is live from its CONNECT on, so its own sound is held back
 * until it answers (relay_frame); in its place the station gets ringback.h as the wallpad's RTP: from the wallpad's
 * address and media port to the station's (40000 on both sides in every real call: the script's CONNECT and SETUP),
 * payload type 4 (G.723.1), one 24-byte frame every 30 ms, marker on the first. No RTCP. */
void ep_ring(struct cx *x, double t)
{
	if (!x->fl || !x->connected || x->answer != A_NONE || x->bye || !splice_active())
		return;
	struct leg *l = &x->fl->c;
	uint32_t due = (uint32_t)((t - x->rb_at) / 0.030) + 1;
	if (due - x->rb_n > 4)
		x->rb_n = due - 4;   /* the loop was late: skip, no burst */
	for (; x->rb_n < due; x->rb_n++) {
		unsigned char f[14 + 20 + 8 + 12 + 24];
		memcpy(f, l->dmac, 6);
		memcpy(f + 6, l->smac, 6);
		f[12] = 0x08; f[13] = 0x00;
		unsigned char *ip = f + 14, *u = ip + 20, *r = u + 8;
		size_t ul = 8 + 12 + 24, tot = 20 + ul;
		ip[0] = 0x45; ip[1] = 0;
		ip[2] = tot >> 8; ip[3] = tot & 0xff;
		l->ipid++;
		ip[4] = l->ipid >> 8; ip[5] = l->ipid & 0xff;
		ip[6] = ip[7] = 0;
		ip[8] = l->ttl ? l->ttl : 64; ip[9] = 17;
		ip[10] = ip[11] = 0;
		memcpy(ip + 12, &l->sip, 4);
		memcpy(ip + 16, &l->dip, 4);
		uint16_t c = csum16(ip, 20, 0);
		ip[10] = c >> 8; ip[11] = c & 0xff;
		u[0] = (unsigned char)(cfg.rb_port >> 8); u[1] = (unsigned char)cfg.rb_port; u[2] = u[0]; u[3] = u[1];
		u[4] = ul >> 8; u[5] = ul & 0xff; u[6] = u[7] = 0;
		r[0] = 0x80; r[1] = x->rb_n ? 4 : 0x84;
		r[2] = x->rb_seq >> 8; r[3] = x->rb_seq & 0xff;
		r[4] = x->rb_ts >> 24; r[5] = x->rb_ts >> 16; r[6] = x->rb_ts >> 8; r[7] = x->rb_ts;
		r[8] = x->rb_ssrc >> 24; r[9] = x->rb_ssrc >> 16; r[10] = x->rb_ssrc >> 8; r[11] = x->rb_ssrc;
		memcpy(r + 12, ringback[x->rb_n % RINGBACK_FRAMES], 24);
		uint32_t sum = 0;
		for (int i = 12; i < 20; i += 2)
			sum += (uint32_t)(ip[i] << 8 | ip[i + 1]);
		sum += 17 + (uint32_t)ul;
		c = csum16(u, ul, sum);
		if (!c)
			c = 0xffff;
		u[6] = c >> 8; u[7] = c & 0xff;
		x->rb_seq++;
		x->rb_ts += 240;
		struct port *p = rs.ports[l->port];
		if (send(p->fd, f, sizeof f, MSG_DONTWAIT) < 0)
			p->drop++;
		else {
			p->tx++;
			cnt.n_ring++;
		}
	}
}
int ep_ringing(void)
{
	for (int i = 0; i < MAXCX; i++)
		if (cxs[i].used && cxs[i].fl && cxs[i].connected && cxs[i].answer == A_NONE && !cxs[i].bye)
			return 1;
	return 0;
}
