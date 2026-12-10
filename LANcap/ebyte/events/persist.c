/* save_file: whole file, atomically, 0600; through a short rw window when the partition is read-only
 * (LEARN_REMOUNT, default 1). Saves are put off while the relay has a call (sync on flash can take seconds). */
#include "persist.h"
#include "elev.h"
#include "ev.h"
#include "irelay.h"
#include "../common/savefile.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static struct due {
	char *path, *body, *what;
	size_t len;
} *due;
static int ndue;
static char ras_run[512], ras_flash[512];
static long ras_at;
static long long ras_mtime;

void persist_init(void)
{
	snprintf(ras_run, sizeof ras_run, "%s", cfg_or("RAS_RUN", "/run/lancap-ras.conf"));
	const char *s = cfg("RAS_SAVE");
	if (s) {
		snprintf(ras_flash, sizeof ras_flash, "%s", s);
	} else {   /* next to the learned set */
		const char *sl = strrchr(LEARN_FILE, '/');
		size_t dl = sl ? (size_t)(sl - LEARN_FILE + 1) : 0;
		snprintf(ras_flash, sizeof ras_flash, "%.*sras.conf", (int)dl, LEARN_FILE);
	}
}

void save_file(const char *path, const char *body, size_t len, const char *what)
{
	if (relay_busy()) {
		int i;
		for (i = 0; i < ndue; i++)
			if (!strcmp(due[i].path, path))
				break;
		if (i == ndue) {
			struct due *d = realloc(due, sizeof *d * (size_t)(ndue + 1));
			if (!d)
				abort();
			due = d;
			due[ndue++].path = strdup(path);
		} else {
			free(due[i].body);
			free(due[i].what);
		}
		due[i].body = malloc(len + 1);
		if (!due[i].body)
			abort();
		memcpy(due[i].body, body, len);
		due[i].len = len;
		due[i].what = strdup(what);
		return;
	}
	save_file_window(path, body, len, what, !strcmp(cfg_or("LEARN_REMOUNT", "1"), "1"));
}

static int by_path(const void *a, const void *b)
{
	return strcmp(((const struct due *)a)->path, ((const struct due *)b)->path);
}

void save_due_flush(void)
{
	if (!ndue || relay_busy())
		return;
	struct due *d = due;
	int n = ndue, i;
	due = NULL;
	ndue = 0;
	qsort(d, (size_t)n, sizeof *d, by_path);
	for (i = 0; i < n; i++) {
		save_file(d[i].path, d[i].body, d[i].len, d[i].what);
		free(d[i].path);
		free(d[i].body);
		free(d[i].what);
	}
	free(d);
}

/* a line of the text that is KEY=<hex>+ (Perl /^KEY=[0-9a-f]+$/m); returns the hex run or NULL */
static const char *hex_line(const char *t, const char *key, size_t *n)
{
	size_t kl = strlen(key);
	const char *p = t;
	while (p && *p) {
		const char *e = strchr(p, '\n');
		size_t ll = e ? (size_t)(e - p) : strlen(p);
		if (ll > kl && !strncmp(p, key, kl)) {
			size_t i;
			for (i = kl; i < ll && ((p[i] >= '0' && p[i] <= '9') || (p[i] >= 'a' && p[i] <= 'f')); i++)
				;
			if (i == ll) {
				*n = ll - kl;
				return p + kl;
			}
		}
		p = e ? e + 1 : NULL;
	}
	return NULL;
}

/* The relay's registration template (WALLPAD_PROXY.md §4.8): a changed one is copied to flash so the broker registers
 * without the wallpad after a reboot. The relay writes on every confirmation; saved only when its SIG changed. */
void ras_tick(void)
{
	struct stat st;
	size_t na, nb, n;
	if (mono_s() - ras_at < 30)
		return;
	ras_at = mono_s();
	if (stat(ras_run, &st) != 0 || !st.st_mtime)
		return;
	if ((long long)st.st_mtime == ras_mtime)
		return;
	ras_mtime = (long long)st.st_mtime;
	long bl;
	char *body = read_file(ras_run, &bl);
	if (!body)
		return;
	if (!hex_line(body, "RRQ=", &n) || !hex_line(body, "RCF=", &n)) {
		free(body);
		return;
	}
	char *old = read_file(ras_flash, NULL);
	const char *sa = hex_line(body, "SIG=", &na), *sb = old ? hex_line(old, "SIG=", &nb) : NULL;
	if (!(sa && sb && na == nb && !memcmp(sa, sb, na)))
		save_file(ras_flash, body, (size_t)bl, "registration template");
	free(old);
	free(body);
}
