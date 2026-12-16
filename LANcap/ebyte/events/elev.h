/* Elevator decoding (header of lancap-events "Elevator protocol"), the learned set and the call wait. */
#ifndef EV_ELEV_H
#define EV_ELEV_H

/* learned from the wallpad's own status requests ("" = not learned) */
extern char WP_IP[16], WP_MAC[18], SRV_IP[16], HOP_MAC[18];
extern unsigned char STATUS_REQ[13];
extern int HAVE_REQ;
extern char CUR_SMAC[18], CUR_DMAC[18];   /* Ethernet addresses of the frame being decoded */
extern int LAN_REPLY;                     /* payload() runs for a frame of the wallpad port capture */
extern long CALL_UNTIL, LAST_WP_CONN, WP_VIEW, LAST_CHANGE;
extern char CALL_DIR;
extern int GOT_STATUS, CALL_WAIT;
extern int HOME_DEF;
extern long HOME;
extern char HOME_STR[24], HOME_SRC[48];
extern char LEARN_FILE[512];

void elev_init(void);
void payload(const char *src, int sport, const char *dst, int dport, const unsigned char *p, int len);
void call_set_wait(char d);
void call_tick(void);
void home_from_wallpad(const char *ip);
void load_learned(void);
void save_learned(void);
void learn_seen(const char *ip, const char *mac);   /* a frame of the wallpad (its port) shows this address */
int learn_addr_ok(const char *ip, const char *mac);  /* the wallpad's request may prove this address now */
int learn_status(char *out, int n);                 /* lancap-ctl: the address waiting to be learned */
int wp_viewing(void);
int elev_last_move(long long *epoch, int *floor, int *dir);   /* when the car last moved, where and which way (-1/0/1); 0 = not seen since the start */

#endif
