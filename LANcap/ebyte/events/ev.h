/* lancap-events (C port of rootfs/overlay/usr/local/sbin/lancap-events, which stays the reference): what every
 * module shares. Behaviour, line formats and log texts are the Perl program's; see its header for the protocols. */
#ifndef EV_H
#define EV_H
#include "../common/buf.h"
#include "../common/conffile.h"
#include "../common/lc_time.h"
#include "../common/log.h"
#include <stddef.h>
#include <stdint.h>

/* ---- config.c ---- */
extern struct conf CF;
const char *cfg(const char *k);                  /* NULL = not set */
const char *cfg_or(const char *k, const char *def);   /* Perl's $cfg{k} // def */
int cfg_int(const char *k, int def, int min);    /* ^\d+$ and >= min, else def */
void cfg_load(void);
extern char WAN_IF[64], LAN_IF[64], WLAN_IF[64], CFG_WAN[64], CFG_LAN[64];
extern int PANEL_PORT, BEACON_PORT, ELEV_PORT, H323_PORT, CAR_PORT, RELAY_ON;

/* ---- main.c ---- */
extern long STARTED;
void quit(int rc) __attribute__((noreturn));
void die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
extern char **MAIN_ARGV;
int kill_switch(void);   /* /run/lancap-poll-off exists */
void rnd_bytes(void *p, size_t n);
uint32_t rnd32(void);

/* ---- store.c: counters, the state store and v1 events ---- */
struct stats {
	long auth_ok, auth_fail, dropped, replaced, polls, poll_failed, calls_sent, calls_ok, calls_joined, calls_denied,
		gets, subs, sets, set_bad, door_calls, cars, v_frames, v_bad, v_dropped, relay_frames, relay_answers,
		relay_opens, rtp_out, rtp_in, wifi_ok, wifi_bad, caller_facility;
};
extern struct stats ST;
enum { T_ELEV, T_CALL, T_WALLPAD, T_LINK, T_WIFI, T_DOOR, T_CAR, NTOPIC };
extern const char *const TOPICS[NTOPIC];
int topic_idx(const char *t);                   /* -1 = not a topic */
const char *store_val(int t);                   /* NULL = no value */
int store_set(int t, const char *v, int every); /* true if it changed */
void st_line(const char *t, char *out, size_t n);
void push_topic(int t);
struct conn;
void event(const char *line, const struct conn *except);
void v1_refresh(void);

/* ---- main.c: both captures read now, in kernel time order (the relay decides on the latest bytes) ---- */
void capture_drain(void);
unsigned long capture_drops(char *detail, size_t n);

#endif
