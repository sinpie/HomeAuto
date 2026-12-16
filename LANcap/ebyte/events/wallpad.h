/* The wallpad's address (proven / seen) and where each device's frames arrive (port roles evidence). */
#ifndef EV_WALLPAD_H
#define EV_WALLPAD_H

extern char WALLPAD[16];       /* "" = not known */
extern char WALLPAD_SRC[8];    /* proven | seen | "" */
extern char WALLPAD_MAC[18];   /* Ethernet source of the shown address ("" = unknown) */
int wallpad_known(void);
/* how: "proven" (the wallpad's own elevator request or the saved set) | "seen" (a frame from its port) */
void set_wallpad(const char *ip, const char *mac, const char *how);
void not_wallpad_add(const char *ip);
int wallpad_not_it(const char *ip, const char *mac);
int ip_ok(const char *ip);

/* source MAC => the port it last ARRIVED on */
void arrived_set(const char *mac, const char *ifname);
const char *arrived_if(const char *mac);   /* NULL = not seen */
void arrived_clear(void);

/* requests whose sender's arrival port is not known yet (decided by req_retry, within 3 s) */
void req_wait_push(const char *src, int sport, const char *dst, int dport, const unsigned char *p, int len,
		   const char *smac, const char *dmac);
int req_wait_count(void);
void req_retry(void);
void req_skip_log(const char *mac, const char *fmt_tail);   /* logged once per MAC (32 at most) */

#endif
