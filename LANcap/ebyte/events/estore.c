/* The meter values kept on flash (user 2026-12-11).
 *
 * One file (ENERGY_FILE, default energy.bin next to the learned set), binary, little-endian, written whole and
 * atomically through save_file (tmp + fsync + rename, a short rw window of the read-only partition, put off while the
 * relay has a call):
 *   header  32 bytes: "LCEN" | u32 version 1 | u32 months | u32 days | u32 crc32 of all that follows | 12 x 0
 *   months  96 bytes each, ascending: u32 yyyymm | u32 yyyymmdd it was read | 5 x i64 use | 5 x i64 meter | 8 x 0
 *   days    48 bytes each, ascending: u32 yyyymmdd | u32 0 | 5 x i64 meter
 * A value is its decimal digits as an integer times 16 plus the number of digits after the point (0-14; 15 = no
 * value), so what goes back to a pad is the text the server showed. A year of days is 17.5 kB, a month 96 bytes.
 * The months are held in RAM (a few kB); the days are only on flash, read when the file is written again (once a day).
 *
 * The space: ENERGY_RESERVE_MB (default 10) megabytes of the partition are set aside for this file with a second
 * file of that size less twice the data (twice: the atomic write needs the old and the new file at once),
 * <ENERGY_FILE>.reserve, allocated without writing its blocks. The data file itself never grows past the reserve:
 * then the oldest days go. */
#include "estore.h"
#include "ev.h"
#include "irelay.h"
#include "persist.h"
#include "../common/log.h"
#include "../common/proc.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define HDR 32
#define MREC 96
#define DREC 48
#define NONE 15

struct mrec {
	uint32_t ym, read;
	long long use[5], meter[5];
};
static struct mrec *M;
static int nm, capm;
static struct { uint32_t day; long long v[5]; } pend[8];   /* days not written yet */
static int npend;
static long ndays;
static uint32_t last_day;
static int dirty, loaded;
static char path[512], rpath[530];
static long reserve_bytes;

long long estore_enc(const char *s)
{
	long long m = 0;
	int neg = 0, dec = 0, digits = 0, point = 0;
	if (!s || !*s || !strcmp(s, "-"))
		return NONE;
	if (*s == '-') {
		neg = 1;
		s++;
	}
	for (; *s; s++) {
		if (*s == '.' && !point) {
			point = 1;
		} else if (*s >= '0' && *s <= '9' && digits < 17 && dec < 14) {
			m = m * 10 + (*s - '0');
			digits++;
			dec += point;
		} else {
			return NONE;
		}
	}
	if (!digits)
		return NONE;
	return (neg ? -m : m) * 16 + (neg ? -dec : dec);
}

void estore_dec(long long v, char *o, size_t n)
{
	int neg = v < 0;
	unsigned long long a = neg ? (unsigned long long)-v : (unsigned long long)v;
	int dec = (int)(a % 16);
	unsigned long long m = a / 16, p = 1;
	if (!n)
		return;
	if (dec == NONE) {
		o[0] = 0;
		return;
	}
	for (int i = 0; i < dec; i++)
		p *= 10;
	if (dec)
		snprintf(o, n, "%s%llu.%0*llu", neg ? "-" : "", m / p, dec, m % p);
	else
		snprintf(o, n, "%s%llu", neg ? "-" : "", m);
}

static uint32_t crc32_of(const unsigned char *d, size_t n)
{
	uint32_t c = 0xffffffffu;
	for (size_t i = 0; i < n; i++) {
		c ^= d[i];
		for (int k = 0; k < 8; k++)
			c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
	}
	return ~c;
}

static void es_put32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)v;
	p[1] = (unsigned char)(v >> 8);
	p[2] = (unsigned char)(v >> 16);
	p[3] = (unsigned char)(v >> 24);
}

static uint32_t es_get32(const unsigned char *p)
{
	return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void es_put64(unsigned char *p, long long v)
{
	es_put32(p, (uint32_t)(unsigned long long)v);
	es_put32(p + 4, (uint32_t)((unsigned long long)v >> 32));
}

static long long es_get64(const unsigned char *p)
{
	return (long long)(es_get32(p) | (unsigned long long)es_get32(p + 4) << 32);
}

/* the whole file, checked; NULL when there is none or it is not ours (then it is started anew and the old one is
 * left under <path>.bad the first time) */
static unsigned char *file_read(size_t *len, uint32_t *months, uint32_t *days)
{
	struct stat st;
	int f = open(path, O_RDONLY | O_CLOEXEC);
	if (f < 0)
		return NULL;
	unsigned char *b = NULL;
	if (fstat(f, &st) == 0 && st.st_size >= HDR && st.st_size <= 64L * 1024 * 1024 && (b = malloc((size_t)st.st_size))) {
		size_t got = 0;
		while (got < (size_t)st.st_size) {
			ssize_t k = read(f, b + got, (size_t)st.st_size - got);
			if (k < 0 && errno == EINTR)
				continue;
			if (k <= 0)
				break;
			got += (size_t)k;
		}
		uint32_t nmo = es_get32(b + 8), nda = es_get32(b + 12);
		if (got != (size_t)st.st_size || memcmp(b, "LCEN", 4) || es_get32(b + 4) != 1 || nmo > 100000 ||
		    (size_t)HDR + (size_t)nmo * MREC + (size_t)nda * DREC != got || crc32_of(b + HDR, got - HDR) != es_get32(b + 16)) {
			free(b);
			b = NULL;
		} else {
			*len = got;
			*months = nmo;
			*days = nda;
		}
	}
	close(f);
	return b;
}

static struct mrec *m_find(uint32_t ym)
{
	for (int i = 0; i < nm; i++)
		if (M[i].ym == ym)
			return &M[i];
	return NULL;
}

static struct mrec *m_add(uint32_t ym)
{
	if (nm == capm) {
		int c = capm ? capm * 2 : 16;
		struct mrec *n = realloc(M, sizeof *M * (size_t)c);
		if (!n)
			abort();
		M = n;
		capm = c;
	}
	int i = nm++;
	while (i > 0 && M[i - 1].ym > ym) {   /* ascending */
		M[i] = M[i - 1];
		i--;
	}
	memset(&M[i], 0, sizeof M[i]);
	M[i].ym = ym;
	return &M[i];
}

/* The space set aside: a file of the reserve's size less twice the data, its blocks allocated and not written. */
static int reserve_try(long want)
{
	int f = open(rpath, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
	if (f < 0)
		return 0;
	int ok = ftruncate(f, 0) == 0 && (want == 0 || posix_fallocate(f, 0, want) == 0);
	if (close(f) != 0)
		ok = 0;
	return ok;
}

static void reserve_set(void)
{
	struct stat st;
	if (reserve_bytes <= 0 || relay_busy())
		return;
	long data = stat(path, &st) == 0 ? (long)st.st_size : HDR;
	long want = reserve_bytes - 2 * data;
	if (want < 0)
		want = 0;
	want -= want % 65536;   /* not redone for every record: only when 64 kB of data came */
	if (stat(rpath, &st) == 0 && (long)st.st_size == want && (long)st.st_blocks * 512 >= want)
		return;
	if (reserve_try(want)) {
		logmsg("energy store: %ld kB set aside (%s)", want / 1024, rpath);
		return;
	}
	if (strcmp(cfg_or("LEARN_REMOUNT", "1"), "1"))
		return;
	char dir[512];
	snprintf(dir, sizeof dir, "%s", path);
	char *sl = strrchr(dir, '/');
	if (sl)
		*sl = 0;
	const char *mp[] = { "mountpoint", "-q", dir, NULL };
	const char *mnt = run_argv(mp) == 0 ? dir : "/";
	const char *rw[] = { "mount", "-o", "remount,rw", mnt, NULL };
	if (run_argv(rw) != 0) {
		logmsg("energy store: no space set aside (remount rw of %s failed)", mnt);
		return;
	}
	int ok = reserve_try(want);
	const char *sy[] = { "sync", NULL };
	run_argv(sy);
	const char *ro[] = { "mount", "-o", "remount,ro", mnt, NULL };
	if (run_argv(ro) != 0)
		logmsg("WARNING: remount ro of %s failed, it may stay writable", mnt);
	if (ok)
		logmsg("energy store: %ld kB set aside (%s)", want / 1024, rpath);
	else
		logmsg("energy store: could not set %ld kB aside (%s)", want / 1024, strerror(errno));
}

void estore_init(const char *p, int reserve_mb)
{
	size_t len;
	uint32_t nmo, nda;
	snprintf(path, sizeof path, "%s", p);
	snprintf(rpath, sizeof rpath, "%s.reserve", p);
	reserve_bytes = reserve_mb > 0 ? (long)reserve_mb * 1024 * 1024 : 0;
	loaded = 1;
	unsigned char *b = file_read(&len, &nmo, &nda);
	if (b) {
		for (uint32_t i = 0; i < nmo; i++) {
			const unsigned char *r = b + HDR + (size_t)i * MREC;
			struct mrec *m = m_add(es_get32(r));
			m->read = es_get32(r + 4);
			for (int k = 0; k < 5; k++) {
				m->use[k] = es_get64(r + 8 + 8 * k);
				m->meter[k] = es_get64(r + 48 + 8 * k);
			}
		}
		ndays = nda;
		if (nda)
			last_day = es_get32(b + HDR + (size_t)nmo * MREC + (size_t)(nda - 1) * DREC);
		free(b);
	} else if (access(path, F_OK) == 0) {
		logmsg("energy store: %s is not a file of this program or is damaged: started anew", path);
	}
	reserve_set();
}

int estore_month_get(int ym, struct energy *e, int *final)
{
	struct mrec *m = m_find((uint32_t)ym);
	if (!m)
		return 0;
	memset(e, 0, sizeof *e);
	e->year = ym / 100;
	e->month = ym % 100;
	for (int k = 0; k < 5; k++) {
		estore_dec(m->use[k], e->use[k], sizeof e->use[k]);
		estore_dec(m->meter[k], e->meter[k], sizeof e->meter[k]);
		e->n += e->use[k][0] || e->meter[k][0];
	}
	if (final)
		*final = m->read / 100 > (uint32_t)ym;   /* read in a later month */
	return 1;
}

void estore_month_put(int ym, const struct energy *e, int today)
{
	struct mrec n, *m = m_find((uint32_t)ym);
	if (!loaded || ym < 190001 || ym > 999912)
		return;
	memset(&n, 0, sizeof n);
	for (int k = 0; k < 5; k++) {
		n.use[k] = estore_enc(e->use[k]);
		n.meter[k] = estore_enc(e->meter[k]);
	}
	int fin = today / 100 > ym;
	if (m && !memcmp(m->use, n.use, sizeof n.use) && !memcmp(m->meter, n.meter, sizeof n.meter) &&
	    (m->read / 100 > (uint32_t)ym) == (uint32_t)fin)
		return;   /* nothing new: the day it was read is not worth a write */
	if (!m)
		m = m_add((uint32_t)ym);
	memcpy(m->use, n.use, sizeof n.use);
	memcpy(m->meter, n.meter, sizeof n.meter);
	m->read = (uint32_t)today;
	dirty = 1;
}

void estore_day_put(int day, char v[5][16])
{
	if (!loaded || (uint32_t)day <= last_day || day < 19000101 || npend == (int)(sizeof pend / sizeof *pend))
		return;
	pend[npend].day = (uint32_t)day;
	for (int k = 0; k < 5; k++)
		pend[npend].v[k] = estore_enc(v[k]);
	npend++;
	last_day = (uint32_t)day;
	dirty = 1;
}

int estore_months(void) { return nm; }
long estore_days(void) { return ndays + npend; }
int estore_dirty(void) { return dirty; }

void estore_flush(void)
{
	if (!dirty || !loaded)
		return;
	size_t len = 0;
	uint32_t nmo = 0, nda = 0;
	unsigned char *old = file_read(&len, &nmo, &nda);
	const unsigned char *odays = old ? old + HDR + (size_t)nmo * MREC : NULL;
	/* the oldest days go when the file would pass half the reserve (the atomic write needs it twice) */
	size_t cap = reserve_bytes ? (size_t)reserve_bytes / 2 : (size_t)32 * 1024 * 1024;
	size_t fixed = (size_t)HDR + (size_t)nm * MREC + (size_t)npend * DREC;
	size_t keep = nda, skip = 0;
	if (fixed + keep * DREC > cap) {
		keep = cap > fixed ? (cap - fixed) / DREC : 0;
		skip = nda - keep;
		logmsg("energy store: full, the %zu oldest day(s) go", skip);
	}
	size_t total = fixed + keep * DREC;
	unsigned char *b = calloc(1, total);
	if (!b)
		abort();
	unsigned char *p = b + HDR;
	for (int i = 0; i < nm; i++, p += MREC) {
		es_put32(p, M[i].ym);
		es_put32(p + 4, M[i].read);
		for (int k = 0; k < 5; k++) {
			es_put64(p + 8 + 8 * k, M[i].use[k]);
			es_put64(p + 48 + 8 * k, M[i].meter[k]);
		}
	}
	if (keep)
		memcpy(p, odays + skip * DREC, keep * DREC);
	p += keep * DREC;
	for (int i = 0; i < npend; i++, p += DREC) {
		es_put32(p, pend[i].day);
		for (int k = 0; k < 5; k++)
			es_put64(p + 8 + 8 * k, pend[i].v[k]);
	}
	memcpy(b, "LCEN", 4);
	es_put32(b + 4, 1);
	es_put32(b + 8, (uint32_t)nm);
	es_put32(b + 12, (uint32_t)(keep + (size_t)npend));
	es_put32(b + 16, crc32_of(b + HDR, total - HDR));
	save_file(path, (const char *)b, total, "energy store");
	ndays = (long)(keep + (size_t)npend);
	npend = 0;
	dirty = 0;
	free(b);
	free(old);
	reserve_set();
}

void estore_status(char *o, size_t n)
{
	struct stat st;
	long sz = stat(path, &st) == 0 ? (long)st.st_size : 0, rs = stat(rpath, &st) == 0 ? (long)st.st_size : 0;
	snprintf(o, n, "%d months, %ld days on flash (%ld B, %ld kB set aside)%s", nm, estore_days(), sz, rs / 1024, dirty ? ", not written yet" : "");
}
