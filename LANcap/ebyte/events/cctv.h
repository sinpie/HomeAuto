/* Complex CCTV (cctv.c): the channel check, pictures to the pads on the video link, to lancap-relay for the wallpad. */
#ifndef EV_CCTV_H
#define EV_CCTV_H
#include <stddef.h>

struct conn;
struct vconn;

void cctv_init(void);
void cctv_tick(void);
int cctv_wait_ms(void);   /* ms until the next picture may be asked for (-1: no pad watching) */
void cctv_hello(struct conn *c);   /* CCTV|S after CAPS (no line when off) */
void cctv_viewer(struct vconn *v, const unsigned char *pt, int n);   /* a C record */
void cctv_viewer_gone(struct vconn *v);
int cctv_host_index(const char *ip);   /* that address is a camera server: its channel - 1, else -1 */
void cctv_status(char *o, size_t n);
void cctv_quit(void);

#endif
