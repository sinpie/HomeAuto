/* Lobby door calls (H.323 signalling seen on the wire) and car alerts; header of lancap-events "Intercom". */
#ifndef EV_DOOR_H
#define EV_DOOR_H

struct seg;
struct conn;
struct door {
	int on;
	char ck[32];        /* the caller's end of the signalling connection, "ip:port" */
	char peer[16], wp[16], station[16], state[8], by[16];
	long at, last;
	long long epoch;    /* wall clock when it rang (0 = not synchronised) */
	int opened;         /* the door was opened during it */
	long long id;       /* the call's id: its recording's, else the epoch it rang (0 = not known) */
};
extern struct door DOOR;
extern int DOOR_MAX;

void door_init(void);
int door_idx(const char *station);   /* RING index, -1 = none */
const char *door_kind(const char *station);   /* 1f, b1, office, other */
void door_idx_list(char *out, int n);
void h323_seg(struct seg *t, int from_apt);
void door_state(const char *ck, const char *state, const char *by, const struct conn *except);
void door_end(const char *ck, const char *why);
void door_tick(void);
void car_seg(struct seg *t);
int flow_partial(const char *key);

#endif
