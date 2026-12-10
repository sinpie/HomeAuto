#include "savefile.h"
#include "log.h"
#include "proc.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* the directory part as Perl's s{/[^/]*$}{} leaves it (no slash: the path itself) */
static char *dir_of(const char *path)
{
	char *d = strdup(path);
	char *s = d ? strrchr(d, '/') : NULL;
	if (s)
		*s = 0;
	return d;
}

int save_try(const char *path, const void *body, size_t len)
{
	char *dir = dir_of(path), tmp[4200];
	struct stat st;
	int fd, ok = 1;
	mode_t old;
	if (!dir)
		return 0;
	if (!(stat(dir, &st) == 0 && S_ISDIR(st.st_mode)) && mkdir(dir, 0700) != 0) {
		free(dir);
		return 0;
	}
	free(dir);
	if (snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp)
		return 0;
	old = umask(077);   /* 0600 from the start (the Wi-Fi profile, addresses): never readable for a moment */
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
	umask(old);
	if (fd < 0)
		return 0;
	const char *p = body;
	while (len) {
		ssize_t w = write(fd, p, len);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0) {
			ok = 0;
			break;
		}
		p += w;
		len -= (size_t)w;
	}
	if (fsync(fd) != 0)   /* on the disk before the rename: a power cut leaves the old file or the new one */
		ok = 0;
	if (close(fd) != 0 || !ok) {
		unlink(tmp);
		return 0;
	}
	chmod(tmp, 0600);
	return rename(tmp, path) == 0;
}

void save_file_window(const char *path, const void *body, size_t len, const char *what, int remount)
{
	if (save_try(path, body, len)) {
		logmsg("%s saved to %s", what, path);
		return;
	}
	if (!remount) {
		logmsg("could not save the %s to %s", what, path);
		return;
	}
	/* The config partition (mounted read-only at /var/lib/lancap) gets the rw window; older layouts have none: use the root. */
	char *dir = dir_of(path);
	if (!dir)
		return;
	const char *mp[] = { "mountpoint", "-q", dir, NULL };
	const char *mnt = run_argv(mp) == 0 ? dir : "/";
	const char *rw[] = { "mount", "-o", "remount,rw", mnt, NULL };
	if (run_argv(rw) != 0) {
		logmsg("could not save the %s (remount rw of %s failed)", what, mnt);
		free(dir);
		return;
	}
	int ok = save_try(path, body, len);
	const char *sy[] = { "sync", NULL };
	run_argv(sy);
	const char *ro[] = { "mount", "-o", "remount,ro", mnt, NULL };
	if (run_argv(ro) != 0)
		logmsg("WARNING: remount ro of %s failed, it may stay writable", mnt);
	if (ok)
		logmsg("%s saved to %s", what, path);
	else
		logmsg("could not save the %s to %s", what, path);
	free(dir);
}
