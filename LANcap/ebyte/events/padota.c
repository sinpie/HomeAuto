/* Pad app updates (asked for by the user 2026-12-12: the tab app "fetches its update from LANcap", and "P4 panel OTA
 * through LANcap"; one mechanism for both). LANcap keeps the files and hands out the pieces a pad asks for; it does not
 * look into them (the pad checks size, SHA-256 and its signature). Nothing goes to the wallpad, the complex network or
 * the RS485 bus.
 *
 * Files, written by a PC tool over ssh (LANcap only reads them), in REC_DIR/app/ (the recordings' card partition; the
 * recordings' list and clean-up only look at *.lcr):
 *   <target>-<build>.bin   the update itself, at most 64 MB
 *   <target>.txt           one line: <build>|<size>|<sha256, 64 hex>|<name>   (written last: tmp file + mv)
 *   target: tab (the Android tab app), p4 (the P4 panel). build: digits only (it is in the file name).
 * Pad lines (pad link, each at most 63 bytes like every line): after CAPS to each pad, and to every pad when the txt changes
 *                       OTA|H|<target>|1|<sha256, first 32 hex>
 *                       OTA|H|<target>|2|<sha256, last 32 hex>
 *                       OTA|S|<target>|<build>|<size>|<name, cut so the line fits>   (always after its two H lines)
 *                       OTA|S|<target>|0|0|-   when there is nothing valid (no txt, bad line, file missing or of
 *                       another size); no H lines then
 * Video link records:   pad -> O<target>|<build>|<offset>|<len>   len 1..32768, at most a few at a time
 *                       -> K<build>|<offset>|<bytes>   (shorter at the end of the file)
 *                       -> Y<build>|<why>   gone (not that build / no file), range (offset or len), busy (that pad
 *                          has too much queued: ask again a little later), call (a lobby call: later), off (no storage)
 * A piece is read from the card only when asked, one request at a time per record: nothing is held in memory. */
#include "padota.h"
#include "ev.h"
#include "irelay.h"
#include "padlink.h"
#include "rec.h"
#include "video.h"
#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PIECE 32768
#define FILE_MAX (64LL << 20)
#define QUEUE_MAX (160 * 1024)   /* that pad's queue above this: "busy" (the pad asks again) */

static const char *const TARGETS[] = { "tab", "p4" };
#define NT 2

struct info {
	int ok;
	char build[24], sha[65], name[40];
	long long size;
};
static struct info cur[NT];
static struct timespec seen_mtime[NT];
static off_t seen_size[NT];
static double next_look;
static long n_pieces, n_refused;
static long long n_bytes;

static int all_digits(const char *s, size_t max)
{
	size_t n = strlen(s);
	if (!n || n > max)
		return 0;
	for (size_t i = 0; i < n; i++)
		if (!isdigit((unsigned char)s[i]))
			return 0;
	return 1;
}

static int target_index(const char *t)
{
	for (int i = 0; i < NT; i++)
		if (!strcmp(t, TARGETS[i]))
			return i;
	return -1;
}

static void bin_path(char *o, size_t n, int t, const char *build)
{
	snprintf(o, n, "%s/app/%s-%s.bin", rec_dir(), TARGETS[t], build);
}

static void read_info(int t, struct info *in)
{
	char p[300], l[256];
	memset(in, 0, sizeof *in);
	if (!rec_on())
		return;
	snprintf(p, sizeof p, "%s/app/%s.txt", rec_dir(), TARGETS[t]);
	int f = open(p, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (f < 0)
		return;
	ssize_t r = read(f, l, sizeof l - 1);
	close(f);
	if (r <= 0)
		return;
	l[r] = 0;
	l[strcspn(l, "\r\n")] = 0;
	char *fld[4], *s = l;
	for (int i = 0; i < 4; i++) {
		fld[i] = s;
		char *bar = strchr(s, '|');
		if (i < 3) {
			if (!bar)
				return;
			*bar = 0;
			s = bar + 1;
		} else if (bar) {
			return;
		}
	}
	if (!all_digits(fld[0], 20) || !all_digits(fld[1], 12) || strlen(fld[2]) != 64)
		return;
	for (int i = 0; i < 64; i++)
		if (!isxdigit((unsigned char)fld[2][i]))
			return;
	size_t nl = strlen(fld[3]);
	if (!nl || nl >= sizeof in->name)
		return;
	for (size_t i = 0; i < nl; i++)   /* printable ASCII only: it goes into a pad line as it is */
		if ((unsigned char)fld[3][i] < 0x20 || (unsigned char)fld[3][i] > 0x7e)
			return;
	long long size = atoll(fld[1]);
	if (size <= 0 || size > FILE_MAX)
		return;
	struct stat st;
	bin_path(p, sizeof p, t, fld[0]);
	if (lstat(p, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != size)
		return;
	snprintf(in->build, sizeof in->build, "%s", fld[0]);
	snprintf(in->sha, sizeof in->sha, "%s", fld[2]);
	snprintf(in->name, sizeof in->name, "%s", fld[3]);
	in->size = size;
	in->ok = 1;
}

/* the lines of one target (2 H + S, or S alone); 64 bytes each: a pad line is at most 63 */
static int lines_of(int t, char l[3][64])
{
	const struct info *in = &cur[t];
	if (!in->ok) {
		snprintf(l[0], 64, "OTA|S|%s|0|0|-", TARGETS[t]);
		return 1;
	}
	snprintf(l[0], 64, "OTA|H|%s|1|%.32s", TARGETS[t], in->sha);
	snprintf(l[1], 64, "OTA|H|%s|2|%.32s", TARGETS[t], in->sha + 32);
	int h = snprintf(l[2], 64, "OTA|S|%s|%s|%lld|", TARGETS[t], in->build, in->size);
	snprintf(l[2] + h, (size_t)(64 - h), "%s", in->name);   /* the name cut to what fits */
	return 3;
}

static void send_lines(struct conn *c, int t)
{
	char l[3][64];
	int n = lines_of(t, l);
	for (int i = 0; i < n; i++)
		send_to(c, l[i]);
}

/* the txt (and the file it names) looked at again when its time or size changed, or the storage came or went */
static int refresh(int t)
{
	char p[300];
	struct stat st;
	struct timespec m = { 0, 0 };
	off_t sz = -1;
	if (rec_on()) {
		snprintf(p, sizeof p, "%s/app/%s.txt", rec_dir(), TARGETS[t]);
		if (stat(p, &st) == 0) {
			m = st.st_mtim;
			sz = st.st_size;
		}
	}
	struct info in;
	int same_file = m.tv_sec == seen_mtime[t].tv_sec && m.tv_nsec == seen_mtime[t].tv_nsec && sz == seen_size[t];
	if (same_file && cur[t].ok) {   /* the txt is the same: is its file still there? */
		bin_path(p, sizeof p, t, cur[t].build);
		if (lstat(p, &st) == 0 && st.st_size == cur[t].size)
			return 0;
	}
	seen_mtime[t] = m;
	seen_size[t] = sz;
	read_info(t, &in);
	if (in.ok == cur[t].ok && (!in.ok || (!strcmp(in.build, cur[t].build) && in.size == cur[t].size &&
	                                     !strcmp(in.sha, cur[t].sha) && !strcmp(in.name, cur[t].name))))
		return 0;
	cur[t] = in;
	if (in.ok)
		logmsg("pad update: %s build %s (%s, %lld bytes) ready", TARGETS[t], in.build, in.name, in.size);
	else
		logmsg("pad update: %s: nothing to hand out", TARGETS[t]);
	return 1;
}

void padota_hello(struct conn *c)
{
	if (!rec_on())
		return;
	next_look = 0;
	padota_tick();   /* a change since the last look goes to every pad first */
	for (int t = 0; t < NT; t++)
		send_lines(c, t);
}

static void to_all(int t)   /* a target changed: its lines to every connected pad */
{
	struct conn *list[CONN_SNAP];
	int n = conns_snapshot(list);
	for (int k = 0; k < n; k++)
		send_lines(list[k], t);
}

void padota_tick(void)
{
	double now = mono_f();
	if (now < next_look)
		return;
	next_look = now + 5;
	for (int t = 0; t < NT; t++)
		if (refresh(t))
			to_all(t);
}

static void refuse(struct vconn *v, const char *build, const char *why)
{
	char r[64];
	n_refused++;
	int m = snprintf(r, sizeof r, "Y%s|%s", build, why);
	video_send(v, (const unsigned char *)r, (size_t)m, 0, 0);
}

void padota_viewer(struct vconn *v, const unsigned char *pt, int n)
{
	char s[80];
	if (n < 2 || n >= (int)sizeof s)
		return;
	memcpy(s, pt + 1, (size_t)n - 1);   /* after the O */
	s[n - 1] = 0;
	char *f[4], *p = s;
	for (int i = 0; i < 4; i++) {
		f[i] = p;
		char *bar = strchr(p, '|');
		if (i < 3) {
			if (!bar)
				return;
			*bar = 0;
			p = bar + 1;
		}
	}
	int t = target_index(f[0]);
	if (t < 0 || !all_digits(f[1], 20))
		return;   /* not ours to answer: nothing that could go into a file name */
	const char *build = f[1];
	if (!all_digits(f[2], 12) || !all_digits(f[3], 6)) {
		refuse(v, build, "range");
		return;
	}
	long long off = atoll(f[2]), len = atoll(f[3]);
	if (!rec_on()) {
		refuse(v, build, "off");
		return;
	}
	if (relay_busy()) {
		refuse(v, build, "call");
		return;
	}
	if (refresh(t))   /* a change noticed here goes out here: the next tick will not see it again (2026-12-12, the tab
	                   * session: a fetch between the upload and the tick swallowed the new offer) */
		to_all(t);
	if (!cur[t].ok || strcmp(cur[t].build, build)) {
		refuse(v, build, "gone");
		return;
	}
	if (len < 1 || len > PIECE || off >= cur[t].size) {
		refuse(v, build, "range");
		return;
	}
	if (video_queued(v) > QUEUE_MAX) {
		refuse(v, build, "busy");
		return;
	}
	if (off + len > cur[t].size)
		len = cur[t].size - off;
	char path[300];
	bin_path(path, sizeof path, t, build);
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) {
		refuse(v, build, "gone");
		return;
	}
	static unsigned char b[64 + PIECE];
	int h = snprintf((char *)b, 64, "K%s|%lld|", build, off);
	ssize_t r = pread(fd, b + h, (size_t)len, (off_t)off);
	close(fd);
	if (r != len) {
		refuse(v, build, "gone");   /* the file changed under it */
		return;
	}
	n_pieces++;
	n_bytes += r;
	video_send(v, b, (size_t)h + (size_t)r, 0, 0);
}

void padota_status(char *o, size_t n)
{
	int w = 0;
	if (!rec_on()) {
		snprintf(o, n, "no storage");
		return;
	}
	for (int t = 0; t < NT && w >= 0 && (size_t)w < n; t++)
		w += snprintf(o + w, n - (size_t)w, "%s %s; ", TARGETS[t], cur[t].ok ? cur[t].build : "none");
	if (w >= 0 && (size_t)w < n)
		snprintf(o + w, n - (size_t)w, "%ld pieces (%lld MB) sent, %ld refused", n_pieces, n_bytes >> 20, n_refused);
}
