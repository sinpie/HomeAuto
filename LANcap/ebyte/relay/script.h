/* lancap-relay: lobby call scripts (RELAY_CALL_SCRIPT; INTERCOM_RELAY.md §12) */
#ifndef LANCAP_RELAY_SCRIPT_H
#define LANCAP_RELAY_SCRIPT_H
#include "util.h"

#define SC_MAX 640
enum { K_SETUP, K_W_ALERT, K_W_CONNECT, K_W_TCS, K_W_MSD, K_W_FC, K_W_MISC, K_W_TCSACK, K_W_MSDACK, K_W_END, K_W_INFOC,
       K_W_INFOO, K_W_REL, K_S_TCS, K_S_MSD, K_S_FC, K_S_MISC, K_S_TCSACK, K_S_MSDACK, K_S_END, K_ARQ, K_ACF, K_DRQ, K_DCF, K_N };
extern const char *const k_name[K_N];
#define MAXSCR 6
struct script {
	char path[256];
	unsigned char m[K_N][SC_MAX];
	size_t n[K_N];
	int ids[2];                   /* offsets of the conference and call identifiers in the SETUP */
	uint32_t caller;              /* the station the script is from */
	int conf, ok, seen;
	time_t mtime;
	long nsec;
};

void scr_load(void);   /* the script files, read again when one changes; never during a call */
int scr_count(void);
const struct script *scr_find(uint32_t sip);
/* the template for a station without a script: RELAY_CALL_TEMPLATE (a path or file name) if set, else the first
 * confirmed script by path; NULL (*why says why) when there is none */
const struct script *scr_template(const char **why);
void scr_status(status_fn out);   /* the scripts and the template (ctl STATUS) */

#endif
