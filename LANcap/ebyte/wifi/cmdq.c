/* cmdq.c: see cmdq.h. */
#define _DEFAULT_SOURCE   /* flock */
#include "cmdq.h"
#include "log.h"
#include "profile.h"
#include "sm.h"
#include "state.h"
#include "text.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

int cmd_setup_secs(const char *line, size_t n, int fast, long long *sec, char *text, size_t tsz)
{
	if (n < 7 || memcmp(line, "setup ", 6) != 0)
		return 0;
	const char *d = line + 6;
	size_t dn = n - 6;
	for (size_t i = 0; i < dn; i++)
		if (d[i] < '0' || d[i] > '9')
			return 0;
	long long min = fast ? 2 : 30, v = 0;
	size_t i = 0;
	while (i + 1 < dn && d[i] == '0')
		i++;
	if (dn - i > 4)
		v = 100000;   /* more than 900 */
	else
		for (; i < dn; i++)
			v = v * 10 + (d[i] - '0');
	if (v > 900 || v < min || dn >= tsz) {
		*sec = v > 900 ? 900 : v < min ? min : v;
		snprintf(text, tsz, "%lld", *sec);
	} else {
		*sec = v;
		memcpy(text, d, dn);
		text[dn] = 0;
	}
	return 1;
}

static void cmd_apply(struct wifi *w)
{
	struct buf s = { 0 }, p = { 0 };
	int ok = profile_read(w->c.new_file, &s, &p);
	unlink(w->c.new_file);
	if (ok && pad_profile_add(w, buf_str(&s), &p)) {
		hex_decode(s.p, s.len, &w->cur_ssid);
		strcpy(w->last, "ok");
		sta_on(w, "a pad gave a profile", w->pad_id);
	} else if (ok) {   /* refused by wpa_supplicant: stay as we are (setup network open), the pads see why */
		strcpy(w->last, "fail:refused");
		logmsg("pad profile refused: staying in %s mode", mode_name(w->mode));
		state_write(w);
	}
	buf_free(&s);
	if (p.p)
		memset(p.p, 0, p.len);
	buf_free(&p);
}

void cmd_handle(struct wifi *w, const char *line, size_t n, int64_t t)
{
	long long sec;
	char text[32];
	if (cmd_setup_secs(line, n, w->c.fast, &sec, text, sizeof text)) {
		if (w->mode == M_SETUP) {   /* already open: only the time changes (a joined pad stays on) */
			w->until = t + sec;
			w->hard = t + (sec > w->c.ap_max ? sec : w->c.ap_max);
			w->forced = 1;
			logmsg("setup network: open for %ss more", text);
		} else
			ap_on(w, sec, text, "asked");
	} else if (bytes_eq(line, n, "sta", 3)) {
		if (w->mode == M_SETUP)
			sta_on(w, "asked", NULL);
	} else if (bytes_eq(line, n, "apply", 5))
		cmd_apply(w);
}

/* Everything appended to fd since the last read (its offset stays), line by line (a last line without "\n" too). */
static void drain(struct wifi *w, int fd, int64_t t)
{
	struct buf text = { 0 };
	char tmp[1024];
	ssize_t r;
	while ((r = read(fd, tmp, sizeof tmp)) > 0)
		buf_add(&text, tmp, (size_t)r);
	size_t pos = 0, ln;
	const char *l, *all = buf_str(&text);
	while (next_line(all, text.len, &pos, &l, &ln))
		cmd_handle(w, l, ln, t);
	buf_free(&text);
}

/*
 * No command is lost (the Perl version renamed the file and read it once: a line appended by a writer that had opened
 * it just before was lost). Every writer appends (O_APPEND: lancap-events, the shell, "lancap-wifi setup|sta|apply",
 * which also holds flock while writing). Here: the file is opened, unlinked under flock (later writers make a new
 * file) and kept open: a writer that opened it before the unlink still writes into it, and that is read on every tick
 * until the next batch replaces it (read once more under flock before it is closed).
 */
void cmdq_process(struct wifi *w, int64_t t)
{
	struct stat st;
	if (w->cmd_fd >= 0)
		drain(w, w->cmd_fd, t);   /* late lines of the last batch */
	if (stat(w->c.cmd_file, &st) != 0 || st.st_size <= 0)
		return;
	int fd = open(w->c.cmd_file, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	flock(fd, LOCK_EX);   /* a locking writer finishes its line first */
	unlink(w->c.cmd_file);
	flock(fd, LOCK_UN);
	if (w->cmd_fd >= 0) {
		flock(w->cmd_fd, LOCK_EX);
		drain(w, w->cmd_fd, t);
		close(w->cmd_fd);
	}
	w->cmd_fd = fd;
	drain(w, fd, t);
}

/* /^(...)$/ with Perl's "$": the words, optionally followed by one final "\n" */
static int is_one_of(const char *s, size_t n, const char *const *words)
{
	if (n && s[n - 1] == '\n')
		n--;
	for (; *words; words++)
		if (bytes_eq(s, n, *words, strlen(*words)))
			return 1;
	return 0;
}

int cmdq_is_command(const char *arg)
{
	return is_one_of(arg, strlen(arg), (const char *const[]){ "setup", "sta", "apply", NULL });
}

static int valid_line(const char *c, size_t n)   /* /^(setup \d{1,4}|sta|apply)$/ */
{
	if (is_one_of(c, n, (const char *const[]){ "sta", "apply", NULL }))
		return 1;
	if (n && c[n - 1] == '\n')
		n--;
	if (n < 7 || n > 10 || memcmp(c, "setup ", 6) != 0)
		return 0;
	for (size_t i = 6; i < n; i++)
		if (c[i] < '0' || c[i] > '9')
			return 0;
	return 1;
}

int cmdq_client(const struct cfg *c, int argc, char **argv)
{
	struct buf line = { 0 };
	for (int i = 0; i < argc; i++) {
		if (i)
			buf_addc(&line, ' ');
		buf_adds(&line, argv[i]);
	}
	if (!valid_line(buf_str(&line), line.len)) {
		fputs("usage: lancap-wifi setup <seconds> | sta | apply\n", stderr);
		buf_free(&line);
		return 255;
	}
	buf_addc(&line, '\n');
	int fd = open(c->cmd_file, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0666), rc = 0;
	if (fd < 0) {
		int e = errno;
		fprintf(stderr, "lancap-wifi: %s: %s\n", c->cmd_file, strerror(e));
		rc = e & 255 ? e & 255 : 255;   /* Perl's die: exit code $! */
	} else {
		flock(fd, LOCK_EX);   /* the daemon takes the file only between whole lines */
		if (write(fd, line.p, line.len) < 0) {
			/* not checked (nor is Perl's print) */
		}
		close(fd);
	}
	buf_free(&line);
	return rc;
}
