/* cmdq.h: commands for the running daemon, lines in /run/lancap-wifi.cmd ("setup <s>", "sta", "apply"), written by
 * lancap-events and "lancap-wifi setup <s> | sta | apply" (lancap-ctl wifi ...). */
#ifndef LW_CMDQ_H
#define LW_CMDQ_H

#include "wifi.h"

#include <stddef.h>

/* "setup <digits>" -> 1 and the period as the Perl version computes it: >900 -> 900, below the minimum (30, FAST 2)
 * -> the minimum, else the digits as written (text, e.g. "0045"). */
int cmd_setup_secs(const char *line, size_t n, int fast, long long *sec, char *text, size_t tsz);
/* One command line (no "\n"). */
void cmd_handle(struct wifi *w, const char *line, size_t n, int64_t t);
/* The command file, if not empty: renamed to .work, read, removed, each line handled. */
void cmdq_process(struct wifi *w, int64_t t);

/* argv[0] is setup | sta | apply (Perl: /^(setup|sta|apply)$/). */
int cmdq_is_command(const char *arg);
/* The client: checks the words and appends the line. Returns the exit code. */
int cmdq_client(const struct cfg *c, int argc, char **argv);

#endif
