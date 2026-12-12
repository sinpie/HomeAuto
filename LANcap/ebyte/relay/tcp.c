/* lancap-relay: one TCP leg of a broker link (segments out, retransmission timer, window) */
#include "state.h"
#include "tcp.h"
#include "cctv.h"

/* one TCP segment on a leg; returns 0 when sent */
static int tcp_tx(struct leg *l, uint8_t flags, uint32_t seq, uint32_t ack, const unsigned char *d, size_t n, int mss)
{
	unsigned char f[14 + 20 + 24 + MSS_MAX + 4];
	size_t th = mss ? 24 : 20;
	if (n > MSS_MAX)
		n = MSS_MAX;
	memcpy(f, l->dmac, 6);
	memcpy(f + 6, l->smac, 6);
	f[12] = 0x08; f[13] = 0x00;
	unsigned char *ip = f + 14, *t = ip + 20;
	size_t tot = 20 + th + n;
	ip[0] = 0x45; ip[1] = 0;
	ip[2] = tot >> 8; ip[3] = tot & 0xff;
	l->ipid++;
	ip[4] = l->ipid >> 8; ip[5] = l->ipid & 0xff;
	ip[6] = l->df ? 0x40 : 0; ip[7] = 0;
	ip[8] = l->ttl ? l->ttl : 64; ip[9] = 6;
	ip[10] = ip[11] = 0;
	memcpy(ip + 12, &l->sip, 4);
	memcpy(ip + 16, &l->dip, 4);
	uint16_t c = csum16(ip, 20, 0);
	ip[10] = c >> 8; ip[11] = c & 0xff;
	t[0] = l->sport >> 8; t[1] = l->sport & 0xff;
	t[2] = l->dport >> 8; t[3] = l->dport & 0xff;
	t[4] = seq >> 24; t[5] = seq >> 16; t[6] = seq >> 8; t[7] = seq;
	t[8] = ack >> 24; t[9] = ack >> 16; t[10] = ack >> 8; t[11] = ack;
	t[12] = (uint8_t)((th / 4) << 4);
	t[13] = flags;
	t[14] = l->adv >> 8; t[15] = l->adv & 0xff;
	t[16] = t[17] = t[18] = t[19] = 0;
	if (mss) {
		t[20] = 2; t[21] = 4; t[22] = mss >> 8; t[23] = mss & 0xff;
	}
	if (n)
		memcpy(t + th, d, n);
	/* pseudo header sum, then the segment */
	uint32_t s = 0;
	const unsigned char *a = ip + 12;
	for (int i = 0; i < 8; i += 2)
		s += (uint32_t)(a[i] << 8 | a[i + 1]);
	s += 6 + (uint32_t)(th + n);
	c = csum16(t, th + n, s);
	t[16] = c >> 8; t[17] = c & 0xff;
	size_t len = 14 + tot;
	if (len < 60) {
		memset(f + len, 0, 60 - len);
		len = 60;
	}
	struct port *p = rs.ports[l->port];
	if (send(p->fd, f, len, MSG_DONTWAIT) < 0) {
		p->drop++;
		return -1;
	}
	p->tx++;
	return 0;
}

struct leg *other(struct flow *fl, struct leg *l) { return l == &fl->c ? &fl->r : &fl->c; }

uint16_t window_for(struct flow *fl, struct leg *l)   /* what this peer may still send: room in the other leg's buffer */
{
	struct leg *o = other(fl, l);
	size_t room = BUFSZ - o->len;
	return room > 65535 ? 65535 : (uint16_t)room;
}

void send_ack(struct flow *fl, struct leg *l)
{
	l->adv = window_for(fl, l);
	tcp_tx(l, F_ACK, l->snd_nxt, l->rcv_nxt, NULL, 0, 0);
}

void arm(struct leg *l)
{
	if (l->snd_una != l->snd_nxt) {
		if (l->rto_at == 0) {
			l->rto = RTO0;
			l->rto_at = now() + l->rto;
		}
	} else {
		l->rto_at = 0;
		l->tries = 0;
	}
}

void send_syn(struct flow *fl, struct leg *l)
{
	l->adv = window_for(fl, l);
	if (l->synack)
		tcp_tx(l, F_SYN | F_ACK, l->iss, l->rcv_nxt, NULL, 0, MSS_MAX);
	else
		tcp_tx(l, F_SYN, l->iss, 0, NULL, 0, MSS_MAX);
}

void open_leg(struct flow *fl, struct leg *l, uint32_t iss, int synack)
{
	l->iss = iss;
	l->snd_una = iss;
	l->snd_nxt = iss + 1;
	l->bseq = iss + 1;
	l->synsent = 1;
	l->synack = synack;
	send_syn(fl, l);
	arm(l);
}

/* data, then FIN, as far as the peer's window allows */
void output(struct flow *fl, struct leg *l)
{
	if (!l->syn_acked)
		return;
	if (fl->src && l == &fl->c)
		cctv_refill(fl);
	int send_failed = 0;
	for (;;) {
		uint32_t off = l->snd_nxt - l->bseq;
		if (off >= l->len)
			break;
		uint32_t win_end = l->snd_una + (l->peer_win ? l->peer_win : 1);
		if (!seq_lt(l->snd_nxt, win_end))
			break;
		size_t n = l->len - off;
		size_t mss = l->mss ? l->mss : 536;
		if (n > mss)
			n = mss;
		uint32_t room = win_end - l->snd_nxt;
		if (n > room)
			n = room;
		l->adv = window_for(fl, l);
		if (tcp_tx(l, F_ACK | F_PSH, l->snd_nxt, l->rcv_nxt, l->buf + off, n, 0) < 0) {
			if (l->rto_at == 0) {   /* not sent and nothing in flight: try again on the timer, not only when the peer speaks */
				l->rto = RTO0;
				l->rto_at = now() + l->rto;
			}
			send_failed = 1;
			break;
		}
		l->snd_nxt += (uint32_t)n;
	}
	if (l->fin_pending && !l->fin_sent && l->snd_nxt - l->bseq == l->len) {
		l->adv = window_for(fl, l);
		tcp_tx(l, F_FIN | F_ACK, l->snd_nxt, l->rcv_nxt, NULL, 0, 0);
		l->snd_nxt++;
		l->fin_sent = 1;
	}
	if (!send_failed || l->snd_una != l->snd_nxt)   /* arm() would clear the retry timer set above */
		arm(l);
}

void rst_leg(struct leg *l)
{
	if (l->synsent && l->syn_rcvd)
		tcp_tx(l, F_RST | F_ACK, l->snd_nxt, l->rcv_nxt, NULL, 0, 0);
	else if (l->syn_rcvd)   /* the peer's SYN was not answered yet: refuse it */
		tcp_tx(l, F_RST | F_ACK, 0, l->rcv_nxt, NULL, 0, 0);
}

