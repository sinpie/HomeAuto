/* Video (header of lancap-events "Video"): the caller's H.263 pictures to the panels while it rings, on tcp VIDEO_PORT;
 * the answering panel's voice comes back on the same link. */
#ifndef EV_VIDEO_H
#define EV_VIDEO_H
#include "../common/buf.h"
#include "../common/sha256.h"
#include <stdint.h>

struct pend;
struct vconn {
	int fd, dead;
	char peer[48];
	uint64_t seq, rxseq;
	struct hmac_key kenc, kmac;
	struct buf out, rx;
	int sync;
	long since, frames, dropped;
};
extern struct vconn **VCONNS;
extern int NVCONNS, VIDEO_ON, VIDEO_PORT;

void video_init(void);              /* the listening socket (dies on failure) */
int video_listen_fd(void);
int video_cap_fd(void);             /* -1 = no capture */
int video_wv_fd(void);              /* the wallpad's voice for the recording, -1 = none */
void video_wv_read(void);
int video_capturing(void);
int video_has_viewer(const char *peer);
void video_start(void);
void video_stop(const char *why);
void video_panels_end(const char *why);   /* E to the viewers, no more pictures to them; the capture goes on while recording */
void video_read(void);
void video_tick(void);
void vconn_new(struct pend *p, const unsigned char np[8]);
void vconn_read(struct vconn *v);
int vflush(struct vconn *v);
void video_end_others(const char *peer, const char *rec);   /* that record to every viewer not at this address */
void video_audio(const unsigned char *pl, int n);           /* 'A' + payload to the viewers */
void video_reap(void);
/* for the recordings played over a viewer's link (rec.c) */
int video_send(struct vconn *v, const unsigned char *pt, size_t n, int pic, int intra);
void video_resync(struct vconn *v);   /* the next picture sent may be any INTRA one */
size_t video_queued(const struct vconn *v);
void video_status(struct buf *out);
/* RTP over UDP from the caller (Ethernet frame): pictures, or the caller's voice for the relay */
void video_pkt(const unsigned char *fr, int len);
/* RFC 2190 depacketizer (exposed for the unit test): complete pictures go to h263_out */
void h263_reset(void);
void h263_rtp(const unsigned char *pl, int n, uint16_t sq, uint32_t ts, int mark);
int h263_intra(const unsigned char *f, int n);

#endif
