/* Pad app updates kept on LANcap and handed to the pads in pieces (padota.c). */
#ifndef EV_PADOTA_H
#define EV_PADOTA_H
#include <stddef.h>

struct conn;
struct vconn;
void padota_hello(struct conn *c);   /* OTA|S lines to a pad that just came */
void padota_viewer(struct vconn *v, const unsigned char *pt, int n);   /* an O record */
void padota_tick(void);              /* every few seconds: a file changed -> OTA|S to every pad */
void padota_status(char *o, size_t n);

#endif
