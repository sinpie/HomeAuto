/* wifi.h: the daemon's state (one struct, passed to every module that changes it).
 *
 * Modes: sta (home network, checked every 10 s), setup (our access point, checked every 5 s), try (home network
 * again, judged after STA_TRY s, checked every 2 s). Times are clock_now() seconds (monotonic). */
#ifndef LW_WIFI_H
#define LW_WIFI_H

#include "config.h"
#include "text.h"

#include <stdint.h>

enum mode { M_STA, M_SETUP, M_TRY };

struct wifi {
	struct cfg c;
	enum mode mode;
	int64_t until;       /* setup: when it closes (moved while a pad is joined) */
	int64_t hard;        /* setup: never later than this */
	int64_t try_until;   /* try: when it is judged */
	int64_t bad_since;   /* since when the home network is not joined */
	int64_t st_at;       /* last check */
	int64_t pad_at;      /* last pad_ensure (0: due now) */
	int forced;          /* setup was asked for (lancap-ctl wifi setup) */
	int saw_wrong;       /* try: the pad's profile was seen TEMP-DISABLED */
	int wpa_ok;          /* -1 not known yet, 0 wpa_supplicant not reachable, 1 reachable */
	char *pad_id;        /* the pad's network id in wpa_supplicant, NULL: none known */
	char last[40];       /* ok | fail:<reason> */
	struct buf cur_ssid; /* the network now or last joined (bytes) */
	int cmd_fd;          /* the last command batch's file (unlinked, kept open for late appends), -1: none */
};

void wifi_init(struct wifi *w);   /* cfg_load and the start values */
void wifi_free(struct wifi *w);
void wifi_set_pad_id(struct wifi *w, const char *id);   /* NULL: none */
const char *mode_name(enum mode m);

#endif
