/* Calls recorded on the board (user 2026-12-11): the caller's pictures and both directions of the voice, as they came,
 * in one file a call on the SD card's "rec" partition; the pads list them and play them over the video link. */
#ifndef EV_REC_H
#define EV_REC_H
#include <stddef.h>
#include <stdint.h>

struct conn;
struct vconn;

void rec_init(void);
const char *rec_dir(void);       /* REC_DIR (pad updates keep their files under it, padota.c) */
int rec_on(void);                 /* REC=1 and the storage is there */
long long rec_id(void);           /* the call being recorded (0 = none) */
void rec_start(const char *station, long long epoch);
void rec_stop(const char *by, int opened);
void rec_picture(int intra, const unsigned char *d, int n);     /* a whole H.263 picture of the caller */
void rec_audio(int home, const unsigned char *pl, int n);       /* a G.723.1 RTP payload: the caller's (0) or the home's (1) */
void rec_tick(void);
int rec_wait_ms(void);            /* -1 = nothing to wake up for */
int rec_cmd(struct conn *c, const char *s, size_t n);            /* REC|LIST, REC|DEL; 1 = ours */
void rec_hello(struct conn *c);   /* REC|S after CAPS */
void rec_viewer(struct vconn *v, const unsigned char *pt, int n);   /* P, T, X records of a viewer */
void rec_viewer_gone(struct vconn *v);
void rec_calls(void);             /* a call rings: every playback ends (Zcall) */
void rec_status(char *o, size_t n);
void rec_quit(void);

#endif
