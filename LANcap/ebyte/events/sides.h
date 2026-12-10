/* Port roles: which port faces the wallpad, from the frames that ARRIVE on each port (user request 2026-12-07). */
#ifndef EV_SIDES_H
#define EV_SIDES_H

struct frame;
extern int SIDES_OK, SIDES_AUTO;
extern char SIDES_HOW[160], SIDES_OFF[200], SIDES_STORED[64], SIDES_FILE[512];
extern long SIDES_AT;

void sides_init_early(void);   /* before anything uses WAN_IF/LAN_IF: the sides file or the stored port */
void sides_init_late(void);    /* after the listen sockets: confirmed from the store / a swap moments ago */
int sides_ready(void);
void sides_store_current(void);   /* SIDES_STORED = LAN_IF (save_learned) */
const char *other_if(const char *ifn);
void side_frame(const char *ifn, const unsigned char *f, unsigned len);
void carrier_tick(void);
extern int SIDES_WARNED;   /* the poll's "waiting until the port roles are confirmed" was logged */
const char *bridge_path(void);

#endif
