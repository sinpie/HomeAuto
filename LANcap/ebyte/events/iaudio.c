/* Intercom relay audio (G.723.1, payload type 4). Caller -> panel: the RTP payload as it came ('A' records on the video
 * link of the panel that has the call). Panel -> caller: sent as the wallpad's RTP stream (its ports and SSRC; sequence
 * number and timestamp continue from its last packet). The wallpad's stream is seen where it arrives (wallpad port). */
#include "irelay.h"
#include "capture.h"
#include "door.h"
#include "ev.h"
#include "pkt.h"
#include "rec.h"
#include "video.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct cap wcap = { .fd = -1 };

int wcap_fd(void) { return wcap.fd; }

static uint32_t ipn(const char *s)
{
	unsigned char a[4];
	ip_parse(s, a);
	return (uint32_t)a[0] << 24 | (uint32_t)a[1] << 16 | (uint32_t)a[2] << 8 | a[3];
}

void wcap_start(void)   /* the wallpad's RTP to the caller, from the ring on */
{
	wcap_stop();
	struct bx *e = bx_and(bx_and(bx_udp(), bx_host(1, ipn(RL->wip))), bx_host(2, ipn(RL->cip)));
	struct bpf_prog prog = { 0 };
	int ok = bpf_compile(e, 256, &prog) == 0 && cap_open(&wcap, LAN_IF, &prog, 1, 128, 256) == 0;
	int err = errno;
	bx_free(e);
	bpf_prog_free(&prog);
	if (!ok) {
		logmsg("relay: capture (wallpad audio): %s", strerror(err));
		wcap.fd = -1;
	}
}

void wcap_stop(void)
{
	if (wcap.fd < 0)
		return;
	cap_close(&wcap);
	wcap.fd = -1;
}

void wcap_read(void)
{
	struct frame f;
	int r;
	while (wcap.fd >= 0 && (r = cap_recv(&wcap, &f)) != 0) {
		if (r < 0) {
			wcap_stop();
			return;
		}
		const unsigned char *fr = f.d;
		int len = (int)f.len;
		/* Only packets that reached the caller count: captured before the filters went on (the capture reads before
		 * tc). They may be read late, so they count until the panel's own stream has started. */
		if (!(RL && (RL->state == RL_WATCH || (!RL->rtp.on && RL->has_fwall && f.ts < RL->fwall))))
			continue;
		if (!(len >= 14 + 20 + 8 + 12 && fr[12] == 0x08 && fr[13] == 0x00))
			continue;
		int ihl = (fr[14] & 15) * 4;
		if (!(fr[23] == 17 && len >= 14 + ihl + 8 + 12))
			continue;
		const unsigned char *u = fr + 14 + ihl, *h = u + 8;
		if (!((h[0] >> 6) == 2 && (h[1] & 0x7f) == 4))
			continue;
		struct rtp_state *w = &RL->rtpw;
		memset(w, 0, sizeof *w);
		w->on = 1;
		w->sp = (uint16_t)(u[0] << 8 | u[1]);
		w->dp = (uint16_t)(u[2] << 8 | u[3]);
		w->seq = (uint16_t)(h[2] << 8 | h[3]);
		w->ts = get32(h + 4);
		w->ssrc = get32(h + 8);
		w->at = mono_f();
		mac_str(fr + 6, w->smac);
		mac_str(fr, w->dmac);
		w->ttl = fr[22];
		ip_id_set(fr + 26, (uint16_t)(fr[18] << 8 | fr[19]));
	}
}

void relay_audio_in(const unsigned char *pl, int n, uint16_t sp, uint16_t dp)   /* caller -> the panel that has the call */
{
	RL->has_rtpc = 1;
	RL->rtpc_sp = sp;
	RL->rtpc_dp = dp;
	if (DOOR.on && !strcmp(DOOR.ck, RL->ck))   /* INTERCOM_MAX counts silence, not the length of a talk */
		DOOR.last = mono_s();
	ST.rtp_in++;
	video_audio(pl, n);
}

static int g7231_frames(const unsigned char *p, int n)   /* 30 ms frames (frame size from the 2 low bits of each first byte) */
{
	static const int sz[4] = { 24, 20, 4, 1 };
	int k = 0, i = 0;
	while (i < n) {
		i += sz[p[i] & 3];
		k++;
	}
	return i == n ? k : 1;
}

void relay_audio_out(const char *peer, const unsigned char *pl, int n)   /* panel -> caller, as the wallpad's RTP */
{
	if (!(RL && RL->state == RL_RELAY && RL->ok && RL->panel && !strcmp(peer, RL->panel_peer)))
		return;
	struct rtp_state *r = &RL->rtp;
	if (!r->on) {
		if (wcap.fd >= 0)   /* the wallpad's last packets before the filters */
			wcap_read();
		struct h323c *hc = h323_conn(RL->ck);
		if (RL->rtpw.on) {
			struct rtp_state *w = &RL->rtpw;
			*r = *w;
			r->ts = w->ts + (uint32_t)(long long)((mono_f() - w->at) * 8000);
			r->mark = 1;
			logmsg("relay: panel audio to the caller continues the wallpad's stream (udp %u > %u)", w->sp, w->dp);
		} else if (RL->has_rtpc) {   /* the wallpad sent no audio before the takeover: answer where the caller's comes from */
			memset(r, 0, sizeof *r);
			r->sp = RL->rtpc_dp;
			r->dp = RL->rtpc_sp;
			r->ssrc = rnd32();
			r->seq = (uint16_t)(rnd32() & 0xffff);
			r->ts = rnd32();
			r->mark = 1;
			if (hc) {
				snprintf(r->smac, sizeof r->smac, "%s", hc->w.smac);
				snprintf(r->dmac, sizeof r->dmac, "%s", hc->w.dmac);
				r->ttl = hc->w.ttl;
			}
			logmsg("relay: no audio from the wallpad was seen: panel audio goes to the caller's audio source port %u (a guess)",
			       RL->rtpc_sp);
		} else {   /* nothing to continue: dropped (every time, logged once) */
			if (!RL->noaudio_logged++)
				logmsg("relay: no audio stream of this call known yet, panel audio dropped");
			return;
		}
		r->on = 1;
		r->t0 = mono_f();
		r->ts0 = r->ts;
	}
	/* The timestamp follows the 8 kHz sampling clock: after a pause in the panel's stream it jumps by the time that
	 * passed and the marker bit starts a new talkspurt. */
	uint32_t clock = r->ts0 + (uint32_t)(long long)((mono_f() - r->t0) * 8000);
	uint32_t ahead = clock - r->ts;
	if (ahead > 2400 && ahead < 0x80000000u) {   /* more than 300 ms behind (a short Wi-Fi delay is not a pause) */
		r->ts = clock;
		r->mark = 1;
	}
	r->seq++;
	unsigned char udp[8 + 12 + 512], sip[4], dip[4], fr[14 + 20 + sizeof udp + 60];
	if (n > 512)
		n = 512;
	unsigned char *rtp = udp + 8;
	rtp[0] = 0x80;
	rtp[1] = (unsigned char)((r->mark ? 0x80 : 0) | 4);
	put16(rtp + 2, r->seq);
	put32(rtp + 4, r->ts);
	put32(rtp + 8, r->ssrc);
	memcpy(rtp + 12, pl, (size_t)n);
	r->mark = 0;
	r->ts += 240u * (uint32_t)g7231_frames(pl, n);
	ip_parse(RL->wip, sip);
	ip_parse(RL->cip, dip);
	int ul = 8 + 12 + n;
	put16(udp, r->sp);
	put16(udp + 2, r->dp);
	put16(udp + 4, (uint16_t)ul);
	put16(udp + 6, 0);
	uint16_t cs = l4_csum(sip, dip, 17, udp, (size_t)ul);
	put16(udp + 6, cs ? cs : 0xffff);
	int fl = ip_frame(r->smac, r->dmac, sip, dip, 17, udp, ul, r->ttl, fr);
	if (wire_send(WAN_IF, fr, fl))
		ST.rtp_out++;
	rec_audio(1, pl, n);
}
