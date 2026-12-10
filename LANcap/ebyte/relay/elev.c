/* lancap-relay: elevator (RELAY_ELEV_PORT): the wallpad's status request answered from the newest server reply */
#include "state.h"
#include "tcp.h"
#include "elev.h"

/* elevator: the wallpad's request is in fl->r.buf; answer it from the cache, or open the connection to the server */
void elev_decide(struct flow *fl)
{
	struct leg *c = &fl->c, *r = &fl->r;
	if (r->len < 13 && !c->fin_rcvd && now() - fl->born < 1.0)
		return;   /* the request is not complete yet */
	const unsigned char *q = r->buf;
	if (r->len == 13 && q[0] == 0x2f && q[12] == 0xff && cache.valid && now() - cache.at <= cfg.elev_cache_sec) {
		fl->mode = M_ELEV_CACHED;
		r->len = 0;
		memcpy(c->buf + c->len, cache.d, 15);
		c->len += 15;
		c->fin_pending = 1;   /* one request, one reply, then the server closes: FIN right after the reply */
		r->fin_pending = 0;
		cnt.n_elev_cached++;
		output(fl, c);
		return;
	}
	fl->r_open = 1;
	cnt.n_elev_fwd++;
	open_leg(fl, r, c->irs, 0);   /* as the wallpad, with its own initial sequence number */
}

/* the newest elevator status reply from the server, to the broker's poll or to a request passed on */
void elev_seen(int pi, uint16_t sp, uint32_t dip, const unsigned char *ip, const unsigned char *d, size_t n)
{
	if (cfg.elev_port && pi != rs.wp_port && rs.wp_port >= 0 && sp == cfg.elev_port && dip == rs.wp_ip && n == 15 && d[9] == 0x03) {
		memcpy(cache.d, d, 15);
		cache.at = now();
		cache.ttl = ip[8];
		cache.df = (ip[6] & 0x40) != 0;
		cache.valid = 1;
	}
}
