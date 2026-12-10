/* Running other programs (tc, ip, iw, mount ...) and waiting for them, like Perl's system() and backticks. */
#ifndef LC_PROC_H
#define LC_PROC_H

/* argv[0] is looked up in PATH. Returns the wait status (0 = exited with 0), -1 when it could not be started. */
int run_argv(const char *const argv[]);
/* /bin/sh -c cmd */
int run_sh(const char *cmd);
/* /bin/sh -c cmd, its stdout as a malloc'd NUL-terminated string ("" when it printed nothing), NULL on failure. */
char *run_capture(const char *cmd);

#endif
