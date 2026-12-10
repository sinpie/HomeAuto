/* Config files: "KEY=value" lines as the shell and the Perl daemons read them, and a plain line reader. */
#ifndef LC_CONFFILE_H
#define LC_CONFFILE_H

struct conf_kv {
	char *k, *v;
};
struct conf {
	struct conf_kv *a;
	int n;
};

/* One lancap.conf-style file into c (later files override): per line ^\s*([A-Z_]+)=("?)([^"#\s]*)\2 (Perl daemons'
 * rule: a quoted value with a space in it reads as ""). Returns -1 when the file cannot be opened. */
int conf_load(struct conf *c, const char *path);
const char *conf_get(const struct conf *c, const char *k);   /* NULL = not set */
void conf_set(struct conf *c, const char *k, const char *v);

/* Every line of a file without its "\n" (lines of any length). cb returns nonzero to stop. -1: cannot be opened. */
int read_lines(const char *path, int (*cb)(char *line, void *ctx), void *ctx);
/* Whole file (NUL-terminated, *len without the NUL), NULL when it cannot be read. */
char *read_file(const char *path, long *len);

/* Perl's string -> number for an integer use ("12abc" -> 12, "" -> 0, " -3" -> -3, "1.9" -> 1). */
long perl_num(const char *s);
/* ^\d+$ */
int is_digits(const char *s);

#endif
