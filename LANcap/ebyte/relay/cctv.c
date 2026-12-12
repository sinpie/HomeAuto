/* lancap-relay: the wallpad's CCTV screen (RELAY_CCTV_HOSTS; user 2026-12-12, events/cctv.c for the whole picture).
 * The wallpad asks a camera server for one JPEG per connection (port 80). The broker accepts that connection itself
 * (as the camera) and reads the request; then
 *   - lancap-events is reading that camera for a pad (a picture came on the control socket in the last
 *     CCTV_ACTIVE s): the wallpad gets the newest picture it has not had yet, at once or as soon as one comes
 *     (at most CCTV_WAIT s), then the broker's FIN. Nothing of it goes to the camera.
 *   - otherwise (no pad watching, another request, no picture in time): the request goes on to the camera on the
 *     broker's own connection as the wallpad, and the answer comes back the same way (as before).
 * Pictures only in memory, the newest per camera (the bytes the camera sent: status line, headers, JPEG). */
#include "state.h"
#include "tcp.h"
#include "cctv.h"

#define CCTV_ACTIVE 1.5
#define CCTV_WAIT 1.2
#define CCTV_PIC_MAX (130 * 1024)

static const char REQ[] = "GET /cgi-bin/fwcamimg.cgi?FwModId=0&PortId=0&FwCgiVer=0x0001 HTTP /1.1\r\n\r\n";
static struct {
	unsigned char *d;
	size_t n;
	double at;
	unsigned seq, served;   /* the newest picture; the last one the wallpad got */
} pc[CCTV_MAX];

int cctv_index(uint32_t ip)
{
	for (int i = 0; i < cfg.n_cctv; i++)
		if (cfg.cctv_hosts[i] == ip)
			return i;
	return -1;
}

static void serve(struct flow *fl, int i)
{
	struct leg *c = &fl->c, *r = &fl->r;
	fl->mode = M_CCTV_CACHED;
	r->len = 0;
	r->fin_pending = 0;
	fl->src = malloc(pc[i].n);
	if (!fl->src)
		abort();
	memcpy(fl->src, pc[i].d, pc[i].n);
	fl->src_n = pc[i].n;
	fl->src_off = 0;
	pc[i].served = pc[i].seq;
	cnt.n_cctv_cached++;
	output(fl, c);
}

/* the wallpad's request is in fl->r.buf */
void cctv_decide(struct flow *fl)
{
	struct leg *c = &fl->c, *r = &fl->r;
	int done = r->len >= 4 && memmem(r->buf, r->len, "\r\n\r\n", 4) != NULL;
	if (!done && !c->fin_rcvd && now() - fl->born < 1.0)
		return;   /* the request is not complete yet */
	int i = cctv_index(fl->rip);
	int known = done && i >= 0 && r->len == sizeof REQ - 1 && !memcmp(r->buf, REQ, sizeof REQ - 1);
	if (known && pc[i].d && now() - pc[i].at <= CCTV_ACTIVE) {   /* lancap-events is reading this camera */
		if (pc[i].seq != pc[i].served) {
			serve(fl, i);
			return;
		}
		if (now() - fl->born < CCTV_WAIT)
			return;   /* the next picture comes within the pad's period */
	}
	fl->r_open = 1;
	cnt.n_cctv_fwd++;
	open_leg(fl, r, c->irs, 0);   /* as the wallpad, with its own initial sequence number */
}

/* more of the picture into the wallpad's buffer as it acknowledges; the FIN after the last byte */
void cctv_refill(struct flow *fl)
{
	struct leg *c = &fl->c;
	if (!fl->src)
		return;
	size_t room = BUFSZ - c->len, left = fl->src_n - fl->src_off;
	size_t k = left < room ? left : room;
	if (k) {
		memcpy(c->buf + c->len, fl->src + fl->src_off, k);
		c->len += k;
		fl->src_off += k;
	}
	if (fl->src_off == fl->src_n) {
		free(fl->src);
		fl->src = NULL;
		c->fin_pending = 1;   /* one request, one answer, then the camera closes */
	}
}

/* CCTVPIC <camera ip>\n<the camera's answer> from lancap-events */
void cctv_picture(const unsigned char *m, size_t n)
{
	const unsigned char *nl = memchr(m, '\n', n < 40 ? n : 40);
	if (!nl)
		return;
	char ip[20];
	size_t hl = (size_t)(nl - m);
	if (hl < 9 || hl - 8 >= sizeof ip)
		return;
	memcpy(ip, m + 8, hl - 8);
	ip[hl - 8] = 0;
	struct in_addr a;
	if (!inet_aton(ip, &a))
		return;
	int i = cctv_index(a.s_addr);
	const unsigned char *d = nl + 1;
	size_t dn = n - hl - 1;
	if (i < 0 || dn < 20 || dn > CCTV_PIC_MAX || memcmp(d, "HTTP/1.", 7))
		return;
	unsigned char *p = realloc(pc[i].d, dn);
	if (!p)
		abort();
	memcpy(p, d, dn);
	pc[i].d = p;
	pc[i].n = dn;
	pc[i].at = now();
	pc[i].seq++;
	cnt.n_cctv_pics++;
	for (int k = 0; k < MAXFLOW; k++)   /* a request that waits for it */
		if (flows[k].used && !flows[k].done && flows[k].mode == M_CCTV && !flows[k].r_open && cctv_index(flows[k].rip) == i)
			cctv_decide(&flows[k]);
}

void cctv_flow_free(struct flow *fl)
{
	free(fl->src);
	fl->src = NULL;
}
