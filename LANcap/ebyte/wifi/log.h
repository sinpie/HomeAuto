/* log.h: "lancap-wifi: <text>" lines on stderr (the journal). Never pass a password or an SSID here. */
#ifndef LW_LOG_H
#define LW_LOG_H

/* One line, written in one piece. Returns 1 when it was written (as Perl's print returns true), else 0. */
int logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
