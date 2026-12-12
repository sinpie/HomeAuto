/* Video (receive only): the caller's H.263 pictures to the panels while it rings (header of lancap-events "Video").
 * The capture is a packet socket on the apartment port, in only, "udp and src host <caller> and dst host <wallpad>",
 * 2048 bytes a frame, opened at the ring and closed at the end or the wallpad's answer. */
#include "video.h"
#include "rec.h"
#include "cctv.h"
#include "padota.h"
#include "capture.h"
#include "crypto.h"
#include "door.h"
#include "ev.h"
#include "irelay.h"
#include "padlink.h"
#include "pkt.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct vconn **VCONNS;
int NVCONNS, VIDEO_ON, VIDEO_PORT;
static int vls = -1;
static long v_ka = NEVER;
static struct cap vcap = { .fd = -1 };
static void wv_start(uint32_t wallpad, uint32_t caller);
static void wv_stop(void);
static int v_ended;   /* the pads' pictures of this call have ended (E sent); the capture is for the recording */
static struct vconn **grave;
static int ngrave;

struct pic {
	int intra;
	uint32_t ts;
	unsigned char *d;
	int n;
};
static struct pic *gop;
static int ngop;
static long gop_bytes;

static void gop_clear(void)
{
	for (int i = 0; i < ngop; i++)
		free(gop[i].d);
	free(gop);
	gop = NULL;
	ngop = 0;
	gop_bytes = 0;
}

void video_init(void)
{
	VIDEO_ON = strcmp(cfg_or("VIDEO", "1"), "0") != 0;
	VIDEO_PORT = cfg_int("VIDEO_PORT", 8893, 1);
	if (!VIDEO_ON)
		return;
	vls = listen_tcp(VIDEO_PORT, 8);
	if (vls < 0)
		die("lancap-events: listen on %d (video): %s\n", VIDEO_PORT, strerror(errno));
}

int video_listen_fd(void) { return vls; }
int video_cap_fd(void) { return vcap.fd; }
int video_capturing(void) { return vcap.fd >= 0; }

static int vlive(const struct vconn *v) { return v && !v->dead; }

static void vdrop(struct vconn *v, const char *why)
{
	int i;
	if (!vlive(v))
		return;
	for (i = 0; i < NVCONNS; i++)
		if (VCONNS[i] == v) {
			memmove(VCONNS + i, VCONNS + i + 1, sizeof *VCONNS * (size_t)(NVCONNS - i - 1));
			NVCONNS--;
			break;
		}
	v->dead = 1;
	rec_viewer_gone(v);
	cctv_viewer_gone(v);
	close(v->fd);
	v->fd = -1;
	struct vconn **g = realloc(grave, sizeof *grave * (size_t)(ngrave + 1));
	if (!g)
		abort();
	grave = g;
	grave[ngrave++] = v;
	logmsg("video %s dropped: %s", v->peer, why);
}

void video_reap(void)
{
	for (int i = 0; i < ngrave; i++) {
		buf_free(&grave[i]->out);
		buf_free(&grave[i]->rx);
		free(grave[i]);
	}
	ngrave = 0;
}

int vflush(struct vconn *v)
{
	while (v->out.len) {
		ssize_t n = send(v->fd, BUF_D(&v->out), v->out.len, MSG_NOSIGNAL | MSG_DONTWAIT);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
				return 1;
			char w[96];
			snprintf(w, sizeof w, "write failed: %s", strerror(errno));
			vdrop(v, w);
			return 0;
		}
		buf_drop(&v->out, (size_t)n);
	}
	buf_free(&v->out);   /* empty: give its buffer back (a call's pictures could leave 256 KB+ per viewer) */
	return 1;
}

static int snap(struct vconn **out)   /* the viewers now (a send may drop one) */
{
	if (NVCONNS)
		memcpy(out, VCONNS, sizeof *out * (size_t)NVCONNS);
	return NVCONNS;
}

static int talker(const struct vconn *v)   /* the panel that talks (its voice goes on this link too) */
{
	return RL && RL->state == RL_RELAY && RL->panel && !strcmp(v->peer, RL->panel_peer);
}

/* pic: a picture (skipped while the viewer is behind; after a skip it waits for an intra picture) */
static int vsend(struct vconn *v, const unsigned char *pt, size_t n, int pic, int intra)
{
	if (!vlive(v))
		return 0;
	if (pic) {
		size_t lim = talker(v) ? 65536 : 262144;
		if (v->out.len > lim) {
			v->sync = 1;
			v->dropped++;
			ST.v_dropped++;
			return 1;
		}
		if (v->sync) {
			if (!intra) {
				v->dropped++;
				return 1;
			}
			v->sync = 0;
		}
		v->frames++;
	} else if (v->out.len > 524288) {   /* memory budget: 8 viewers x 512 KiB (players stop at 300 kB) */
		vdrop(v, "not reading (more than 512 KiB queued)");
		return 0;
	}
	seal_video(&v->kenc, &v->kmac, ++v->seq, pt, n, &v->out);
	return vflush(v);
}

int video_send(struct vconn *v, const unsigned char *pt, size_t n, int pic, int intra) { return vsend(v, pt, n, pic, intra); }
void video_resync(struct vconn *v) { v->sync = 1; }
size_t video_queued(const struct vconn *v) { return v->out.len; }

static int vsend_s(struct vconn *v, const char *s)
{
	return vsend(v, (const unsigned char *)s, strlen(s), 0, 0);
}

/* Who gets the call's pictures: every viewer while it rings; once a panel has the call (relay), only that panel's
 * viewers (the same address as its panel link). */
static int is_viewer(const struct vconn *v)
{
	if (!(RL && RL->panel && (RL->state == RL_RELAY || RL->state == RL_CLOSING)))
		return 1;
	return !strcmp(v->peer, RL->panel_peer);
}

int video_has_viewer(const char *peer)
{
	for (int i = 0; i < NVCONNS; i++)
		if (!strcmp(VCONNS[i]->peer, peer))
			return 1;
	return 0;
}

void video_end_others(const char *peer, const char *rec)
{
	struct vconn *l[CONN_SNAP];
	int n = snap(l);
	for (int i = 0; i < n; i++)
		if (strcmp(l[i]->peer, peer))
			vsend_s(l[i], rec);
}

void video_audio(const unsigned char *pl, int n)
{
	struct vconn *l[CONN_SNAP];
	unsigned char *r = malloc((size_t)n + 1);
	if (!r)
		abort();
	r[0] = 'A';
	memcpy(r + 1, pl, (size_t)n);
	int k = snap(l);
	for (int i = 0; i < k; i++)
		if (is_viewer(l[i]))
			vsend(l[i], r, (size_t)n + 1, 0, 0);
	free(r);
}

void video_start(void)
{
	char s[24];
	if (!(VIDEO_ON && DOOR.on))
		return;
	video_stop("");
	unsigned char p[4], w[4];
	ip_parse(DOOR.peer, p);
	ip_parse(DOOR.wp, w);
	/* what ARRIVES from the apartment side (it still arrives there if the wallpad side is ever cut off from the call) */
	uint32_t pi = (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3], wi = (uint32_t)w[0] << 24 | w[1] << 16 | w[2] << 8 | w[3];
	struct bx *e = bx_and(bx_and(bx_udp(), bx_host(1, pi)), bx_host(2, wi));
	struct bpf_prog prog = { 0 };
	int ok = bpf_compile(e, 2048, &prog) == 0 && cap_open(&vcap, WAN_IF, &prog, 1, 512, 2048) == 0;
	int err = errno;
	bx_free(e);
	bpf_prog_free(&prog);
	if (!ok) {
		logmsg("video: capture: %s", strerror(err));
		vcap.fd = -1;
		return;
	}
	gop_clear();
	h263_reset();
	v_ended = 0;
	if (rec_id())
		wv_start(wi, pi);
	snprintf(s, sizeof s, "S%s", DOOR.station);
	struct vconn *l[CONN_SNAP];
	int n = snap(l);
	for (int i = 0; i < n; i++)
		vsend_s(l[i], s);
}

void video_stop(const char *why)
{
	char e[200];
	wv_stop();
	if (vcap.fd < 0)
		return;
	cap_close(&vcap);
	vcap.fd = -1;
	gop_clear();
	if (!why[0] || v_ended)
		return;
	snprintf(e, sizeof e, "E%s", why);
	struct vconn *l[CONN_SNAP];
	int n = snap(l);
	for (int i = 0; i < n; i++)
		vsend_s(l[i], e);
}

void video_panels_end(const char *why)
{
	char e[200];
	if (vcap.fd < 0 || v_ended)
		return;
	if (!rec_id()) {
		video_stop(why);
		return;
	}
	v_ended = 1;
	gop_clear();
	snprintf(e, sizeof e, "E%s", why);
	struct vconn *l[CONN_SNAP];
	int n = snap(l);
	for (int i = 0; i < n; i++)
		vsend_s(l[i], e);
}

/* The wallpad's voice to the caller, for the recording: it leaves on the wallpad side (a second capture, there) */
static struct cap wvcap = { .fd = -1 };

int video_wv_fd(void) { return wvcap.fd; }

static void wv_start(uint32_t wallpad, uint32_t caller)
{
	wv_stop();
	struct bx *e = bx_and(bx_and(bx_udp(), bx_host(1, wallpad)), bx_host(2, caller));
	struct bpf_prog prog = { 0 };
	int ok = bpf_compile(e, 600, &prog) == 0 && cap_open(&wvcap, LAN_IF, &prog, 1, 128, 600) == 0;
	int err = errno;
	bx_free(e);
	bpf_prog_free(&prog);
	if (!ok) {
		logmsg("rec: capture (the wallpad's voice): %s", strerror(err));
		wvcap.fd = -1;
	}
}

static void wv_stop(void)
{
	if (wvcap.fd < 0)
		return;
	cap_close(&wvcap);
	wvcap.fd = -1;
}

void video_wv_read(void)
{
	struct frame f;
	int r;
	while (wvcap.fd >= 0 && (r = cap_recv(&wvcap, &f)) != 0) {
		if (r < 0) {
			wv_stop();
			return;
		}
		const unsigned char *fr = f.d;
		int len = (int)f.len;
		if (!(len >= 14 + 20 + 8 + 12 && fr[12] == 0x08 && fr[13] == 0x00 && fr[23] == 17))
			continue;
		int ihl = (fr[14] & 15) * 4, tot = fr[16] << 8 | fr[17];
		if (tot > len - 14)
			tot = len - 14;
		const unsigned char *h = fr + 14 + ihl + 8;
		int rl = tot - ihl - 8, off = 12 + 4 * (h[0] & 15);
		/* a pad has the call (relay): its voice is recorded where the relay sends it (iaudio), not twice */
		if (rl > off && (h[0] >> 6) == 2 && !(h[0] & 0x30) && (h[1] & 0x7f) == 4 && !(RL && RL->state == RL_RELAY))
			rec_audio(1, h + off, rl - off);
	}
}

void video_read(void)
{
	struct frame f;
	int r;
	while (vcap.fd >= 0 && (r = cap_recv(&vcap, &f)) != 0) {
		if (r < 0) {
			logmsg("video: capture ended");
			video_stop("capture ended");
			return;
		}
		video_pkt(f.d, (int)f.len);
	}
}

/* Ethernet / IPv4 / UDP / RTP; only payload type 34 (H.263, RFC 2190) is used */
void video_pkt(const unsigned char *fr, int len)
{
	if (len < 14 + 20 + 8 + 12 || fr[12] != 0x08 || fr[13] != 0x00)
		return;
	const unsigned char *ip = fr + 14;
	int il = len - 14;
	if (ip[9] != 17)
		return;
	int ihl = (ip[0] & 15) * 4, tot = ip[2] << 8 | ip[3];
	if (tot > il)
		tot = il;
	if (tot < ihl + 8 + 12)
		return;
	const unsigned char *r = ip + ihl + 8;
	int rl = tot - ihl - 8, b0 = r[0], b1 = r[1];
	uint16_t sq = (uint16_t)(r[2] << 8 | r[3]);
	uint32_t ts = get32(r + 4);
	if ((b0 >> 6) != 2)
		return;
	if ((b1 & 0x7f) == 4) {   /* G.723.1 audio from the caller: only to the panel that has the call (relay) */
		int off = 12 + 4 * (b0 & 15);
		if (rl > off && !(b0 & 0x30))
			rec_audio(0, r + off, rl - off);
		if (RL && RL->state == RL_RELAY && rl > off && !(b0 & 0x30) && 14 + ihl + 4 <= len)
			relay_audio_in(r + off, rl - off, (uint16_t)(fr[14 + ihl] << 8 | fr[14 + ihl + 1]),
				       (uint16_t)(fr[14 + ihl + 2] << 8 | fr[14 + ihl + 3]));
		return;
	}
	if ((b1 & 0x7f) != 34) {   /* RTP version 2, H.263 (RTCP is not used) */
		static unsigned char told[128 / 8];   /* another payload type (another codec?) once in the log: monitoring */
		int pt = b1 & 0x7f;
		if ((pt < 72 || pt > 76) && !(told[pt >> 3] & (1u << (pt & 7)))) {
			told[pt >> 3] |= (unsigned char)(1u << (pt & 7));
			logmsg("video: RTP payload type %d to the wallpad's side not used (first seen, %d bytes)", pt, rl);
		}
		return;
	}
	int off = 12 + 4 * (b0 & 15);
	if (b0 & 0x10) {
		if (rl < off + 4)
			return;
		off += 4 + 4 * (r[off + 2] << 8 | r[off + 3]);
	}
	int end = rl;
	if (b0 & 0x20)   /* padding */
		end -= r[rl - 1];
	if (end <= off)
		return;
	h263_rtp(r + off, end - off, sq, ts, b1 >> 7);
}

/* ---- RFC 2190 depacketizer ---- */
static struct buf f_buf;
static int f_has_ts, f_has_seq, f_ebit, f_bad;
static uint32_t f_ts;
static uint16_t f_seq;

void h263_reset(void)
{
	buf_free(&f_buf);
	f_has_ts = f_has_seq = f_ebit = f_bad = 0;
}

static int bit(const unsigned char *f, int i) { return f[i >> 3] >> (7 - (i & 7)) & 1; }

int h263_intra(const unsigned char *f, int n)   /* picture coding type from PTYPE (or PLUSPTYPE): an INTRA picture */
{
	unsigned char b[10] = { 0 };
	memcpy(b, f, (size_t)(n < 10 ? n : 10));
	int fmt = bit(b, 35) << 2 | bit(b, 36) << 1 | bit(b, 37);
	if (fmt != 7)
		return bit(b, 38) == 0;
	int ufep = bit(b, 38) << 2 | bit(b, 39) << 1 | bit(b, 40);
	int mp = ufep == 1 ? 38 + 3 + 18 : 38 + 3;   /* MPPTYPE: picture type code first (000 = I) */
	return !bit(b, mp) && !bit(b, mp + 1) && !bit(b, mp + 2);
}

static void h263_out(int complete)
{
	struct buf f = f_buf;
	int bad = f_bad || !complete;
	uint32_t ts = f_ts;
	memset(&f_buf, 0, sizeof f_buf);
	f_has_ts = f_ebit = f_bad = 0;
	const unsigned char *d = f.len ? BUF_D(&f) : NULL;
	int n = (int)f.len;
	if (bad || n < 10 || d[0] || d[1] || (d[2] & 0xfc) != 0x80) {
		ST.v_bad++;
		buf_free(&f);
		return;
	}
	ST.v_frames++;
	int intra = h263_intra(d, n);
	rec_picture(intra, d, n);
	if (v_ended) {
		buf_free(&f);
		return;
	}
	if (intra)
		gop_clear();
	if (intra || ngop) {
		struct pic *g = realloc(gop, sizeof *gop * (size_t)(ngop + 1));
		if (!g)
			abort();
		gop = g;
		gop[ngop].intra = intra;
		gop[ngop].ts = ts;
		gop[ngop].d = malloc((size_t)n);
		if (!gop[ngop].d)
			abort();
		memcpy(gop[ngop].d, d, (size_t)n);
		gop[ngop++].n = n;
		gop_bytes += n;
		if (gop_bytes > 600000)
			gop_clear();
	}
	unsigned char *rec = malloc((size_t)n + 6);
	if (!rec)
		abort();
	rec[0] = 'F';
	rec[1] = (unsigned char)intra;
	put32(rec + 2, ts);
	memcpy(rec + 6, d, (size_t)n);
	struct vconn *l[CONN_SNAP];
	int k = snap(l);
	for (int i = 0; i < k; i++)
		if (is_viewer(l[i]))
			vsend(l[i], rec, (size_t)n + 6, 1, intra);
	free(rec);
	buf_free(&f);
}

/* RFC 2190 payload: header mode A (4 bytes), B (8) or C (12), then picture bits; marker = last packet */
void h263_rtp(const unsigned char *pl, int n, uint16_t sq, uint32_t ts, int mark)
{
	int h0 = pl[0];
	int hl = (h0 & 0x80) ? ((h0 & 0x40) ? 12 : 8) : 4;
	if (n <= hl)
		return;
	int sbit = (h0 >> 3) & 7, ebit = h0 & 7;
	const unsigned char *d = pl + hl;
	int dl = n - hl;
	int gap = f_has_seq && (uint16_t)(sq - f_seq) != 1;
	f_seq = sq;
	f_has_seq = 1;
	if (f_has_ts && ts != f_ts)   /* a new picture: the last one never got its marker */
		h263_out(0);
	if (!f_has_ts) {
		f_has_ts = 1;
		f_ts = ts;
		buf_clear(&f_buf);
		f_ebit = f_bad = 0;
	} else if (gap) {
		f_bad = 1;
	}
	if (sbit) {   /* this packet starts inside the last byte of the one before: merge the two parts of that byte */
		if (f_buf.len && f_ebit + sbit == 8) {
			unsigned char *last = BUF_D(&f_buf) + f_buf.len - 1;
			*last = (unsigned char)((*last & ((0xff << f_ebit) & 0xff)) | (d[0] & (0xff >> sbit)));
			d++;
			dl--;
		} else {
			f_bad = 1;
		}
	} else if (f_ebit) {
		f_bad = 1;
	}
	if (f_buf.len > 60000) {   /* no picture is that long: dropped, and nothing more is kept until the marker */
		f_bad = 1;
		buf_clear(&f_buf);
	}
	if (dl > 0 && !f_bad)
		buf_add(&f_buf, d, (size_t)dl);
	f_ebit = ebit;
	if (mark)
		h263_out(1);
}

/* ---- video connections ---- */
void vconn_new(struct pend *p, const unsigned char np[8])
{
	struct vconn *l[CONN_SNAP];
	int i, n;
	pend_accepted(p);
	n = snap(l);
	for (i = 0; i < n; i++)
		if (!strcmp(l[i]->peer, p->peer))
			vdrop(l[i], "replaced by a new connection from the same address");
	if (NVCONNS >= PANEL_MAX) {
		close(p->fd);
		p->fd = -1;
		logmsg("video %s refused: %d connected", p->peer, PANEL_MAX);
		return;
	}
	struct vconn *v = calloc(1, sizeof *v);
	if (!v)
		abort();
	v->fd = p->fd;
	p->fd = -1;
	snprintf(v->peer, sizeof v->peer, "%s", p->peer);
	v->sync = 1;
	v->since = mono_s();
	session_key(&v->kenc, "venc|", p->nl, np);
	session_key(&v->kmac, "vmac|", p->nl, np);
	struct vconn **g = realloc(VCONNS, sizeof *VCONNS * (size_t)(NVCONNS + 1));
	if (!g)
		abort();
	VCONNS = g;
	VCONNS[NVCONNS++] = v;
	logmsg("video connected from %s (%d connected)", v->peer, NVCONNS);
	unsigned char in[3 + 16], m[16];
	char hx[33];
	memcpy(in, "VL|", 3);
	memcpy(in + 3, np, 8);
	memcpy(in + 11, p->nl, 8);
	mac16(&PANEL_HK, in, sizeof in, NULL, 0, m);
	hex_enc(m, 16, hx);
	buf_addf(&v->out, "OK|%s\n", hx);
	if (!vflush(v))
		return;
	if (vcap.fd >= 0 && DOOR.on && !v_ended && is_viewer(v)) {   /* ringing now: the call, then the pictures since the last intra */
		char s[24];
		snprintf(s, sizeof s, "S%s", DOOR.station);
		if (!vsend_s(v, s))
			return;
		for (i = 0; i < ngop; i++) {
			unsigned char *rec = malloc((size_t)gop[i].n + 6);
			if (!rec)
				abort();
			rec[0] = 'F';
			rec[1] = (unsigned char)gop[i].intra;
			put32(rec + 2, gop[i].ts);
			memcpy(rec + 6, gop[i].d, (size_t)gop[i].n);
			int ok = vsend(v, rec, (size_t)gop[i].n + 6, 1, gop[i].intra);
			free(rec);
			if (!ok)
				return;
		}
	}
}

void vconn_read(struct vconn *v)   /* viewer -> LANcap records (stage 2: the panel's voice) */
{
	unsigned char tmp[4096];
	ssize_t n = recv(v->fd, tmp, sizeof tmp, MSG_DONTWAIT);
	if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
		return;
	if (n <= 0) {
		char w[96];
		if (n == 0)
			snprintf(w, sizeof w, "closed by the viewer");
		else
			snprintf(w, sizeof w, "read failed: %s", strerror(errno));
		vdrop(v, w);
		return;
	}
	buf_add(&v->rx, tmp, (size_t)n);
	while (vlive(v) && v->rx.len >= 8) {
		const unsigned char *b = BUF_D(&v->rx);
		uint32_t ln = get32(b), s = get32(b + 4);
		if (ln < 21 || ln > 516) {
			char w[48];
			snprintf(w, sizeof w, "bad record length %u", ln);
			vdrop(v, w);
			return;
		}
		if (v->rx.len < 4 + ln)
			break;
		unsigned char body[516], tag[16], pre[5], pt[516];
		int cl = (int)ln - 4 - 16;
		memcpy(body, b + 8, ln - 4);
		buf_drop(&v->rx, 4 + ln);
		unsigned char sb[4];
		put32(sb, s);
		{
			unsigned char in[4 + 4 + 512];
			memcpy(in, "VUP|", 4);
			memcpy(in + 4, sb, 4);
			memcpy(in + 8, body, (size_t)cl);
			mac16(&v->kmac, in, (size_t)(8 + cl), NULL, 0, tag);
		}
		if (!(s == v->rxseq + 1 && ct_eq(tag, body + cl, 16))) {
			vdrop(v, "record with a wrong sequence number or tag");
			return;
		}
		v->rxseq = s;
		pre[0] = 'U';
		memcpy(pre + 1, sb, 4);
		kxor(&v->kenc, pre, 5, body, (size_t)cl, pt);
		if (pt[0] == 'A' && cl > 1)
			relay_audio_out(v->peer, pt + 1, cl - 1);
		else if (pt[0] == 'P' || pt[0] == 'T' || pt[0] == 'X')   /* recordings (rec.c); anything else: ignored */
			rec_viewer(v, pt, cl);
		else if (pt[0] == 'C')   /* CCTV (cctv.c) */
			cctv_viewer(v, pt, cl);
		else if (pt[0] == 'O')   /* a piece of a pad update (padota.c) */
			padota_viewer(v, pt, cl);
	}
}

void video_tick(void)   /* keepalive every 10 s (the viewer knows the link is alive) */
{
	if (mono_s() - v_ka < 10)
		return;
	v_ka = mono_s();
	struct vconn *l[CONN_SNAP];
	int n = snap(l);
	for (int i = 0; i < n; i++)
		vsend_s(l[i], "K");
}

void video_status(struct buf *out)
{
	if (VIDEO_ON)
		buf_addf(out, "video: tcp %d", VIDEO_PORT);
	else
		buf_adds(out, "video: off (VIDEO=0)");
	buf_addf(out, "; capture %s; %d viewer(s)", vcap.fd >= 0 ? "running" : "off", NVCONNS);
	for (int i = 0; i < NVCONNS; i++)
		buf_addf(out, ", %s (%ld sent, %ld skipped, %zu B queued)", VCONNS[i]->peer, VCONNS[i]->frames, VCONNS[i]->dropped,
			 VCONNS[i]->out.len);
	buf_addf(out, "; %ld pictures, %ld bad, %ld skipped for slow viewers", ST.v_frames, ST.v_bad, ST.v_dropped);
}
