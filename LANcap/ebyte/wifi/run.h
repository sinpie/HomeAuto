/* run.h: external commands (wpa_cli, iw, ip, networkctl, systemctl) with fork/execvp and a timeout, never a shell.
 * A command that does not finish in time (a hung driver, a stuck wpa_supplicant socket) is killed (its process group)
 * and counts as failed with no output; one that cannot even be reaped is reaped on a later call. */
#ifndef LW_RUN_H
#define LW_RUN_H

#include "text.h"

enum run_io {
	RUN_CAPTURE,   /* stdout -> out, stderr -> /dev/null (Perl: backticks with 2>/dev/null, open '-|') */
	RUN_QUIET,     /* stdout and stderr -> /dev/null (Perl: system("... >/dev/null 2>&1")) */
	RUN_INHERIT,   /* both to our stderr/stdout (Perl: system(LIST)) */
};

/* Timeouts (ms). */
#define T_WPA_CLI   15000   /* wpa_cli itself gives up on a request after 10 s */
#define T_IW_IP      5000
#define T_NETWORKCTL 15000
#define T_SYSTEMCTL  60000

/* Tests only: percent applied to every timeout (default 100). */
extern int run_timeout_pct;

/* Runs argv[0] (PATH search) with argv. Returns its exit status (0-255), 128+signal when killed by a signal,
 * -1 when it could not be started or timed out. With RUN_CAPTURE, out gets stdout (cleared first; empty on timeout). */
int run_cmd(char *const argv[], int timeout_ms, enum run_io io, struct buf *out);

#endif
