/* Log lines to stderr (the journal): "<program>: <text>\n", written with one write() each. */
#ifndef LC_LOG_H
#define LC_LOG_H

void log_init(const char *prog);
void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* The text as it is (no program prefix, no newline added): e.g. a die message that carries its own prefix. */
void log_raw(const char *s);

#endif
