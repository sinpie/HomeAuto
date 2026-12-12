/* Calls recorded on the board (user 2026-12-11; WALLPAD_PROXY.md 7.5).
 *
 * What is kept: the caller's H.263 pictures (whole, as the depacketizer gives them), the caller's voice and the home's
 * voice (the wallpad's or the answering pad's; G.723.1 RTP payloads as they came). Nothing is decoded or coded again.
 * From the ring until the call is over, with no limit of time.
 *
 * Where: REC_DIR (default /run/lancap-rec), on which REC_DEV (default: the partition named "rec") is mounted by this
 * program, ext4, noatime. REC_DEV=none: the directory as it is (tests). REC_KEEP_MB megabytes stay free (default 200):
 * the oldest recordings go first.
 *
 * File <id>.lcr (id = the second the call rang), little-endian:
 *   header 64 bytes: "LCR1" | u32 1 | u64 id | station[16] | u32 ms | u32 flags | u32 pictures | u32 caller audio |
 *                    u32 home audio | 12 x 0
 *   records: u8 kind ('F' 'A' 'B') | u24 length | u32 ms since the start | payload
 *            F: u8 intra | u32 RTP timestamp | picture        A, B: the RTP payload
 * The header is written again every 10 s and at the end; a file whose header still says "running" (power cut) is
 * measured when the list is read. Writes go through the page cache; the fsync at the end is done by a child process,
 * so a slow card never holds the event loop.
 *
 * Pad lines: REC|S, REC|LIST, REC|L, REC|LEND, REC|N, REC|DEL, REC|D. Viewer records: P, T, X; R, F, A, B, Z. */
#include "rec.h"
#include "door.h"
#include "ev.h"
#include "padlink.h"
#include "video.h"
#include "wclock.h"
#include "../common/buf.h"
#include "../common/lc_time.h"
#include "../common/log.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define HDR 64
#define F_VIDEO 1u
#define F_CALLER 2u
#define F_HOME 4u
#define F_PAD 8u
#define F_WALLPAD 16u
#define F_OPEN 32u
#define F_RUN 64u
#define NPLAY 8
#define REC_MAX_PAYLOAD 262144

struct item {
	long long id;
	uint32_t ms, flags, kb;
	char station[16];
};
static struct item *L;   /* ascending by id */
static int nl, capl;

static int on, ready, keep_mb;
static char dir[256], dev[128];
static const char *state = "off";
static char state_sent[8];
static long long total_mb, used_mb;
static double space_at = -1e9;

/* the recording that runs */
static int wfd = -1;
static struct item cur;
static uint32_t n_pic, n_a, n_b;
static double t0, hdr_at, flush_at;
static struct buf wb;
static long n_made, n_pruned, n_played;
static pid_t syncers[8];
static int nsync;

/* a playback: one viewer, one file */
struct player {
	struct vconn *v;
	int fd;
	long long id;
	double t0;        /* the moment the recording's ms 0 falls on */
	off_t pos;
	int have;         /* the next record's head is read */
	unsigned char head[8];
};
static struct player P[NPLAY];

static void le32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)v;
	p[1] = (unsigned char)(v >> 8);
	p[2] = (unsigned char)(v >> 16);
	p[3] = (unsigned char)(v >> 24);
}

static uint32_t rd32(const unsigned char *p)
{
	return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void be32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)(v >> 24);
	p[1] = (unsigned char)(v >> 16);
	p[2] = (unsigned char)(v >> 8);
	p[3] = (unsigned char)v;
}

int rec_on(void) { return on && ready; }
const char *rec_dir(void) { return dir; }
long long rec_id(void) { return wfd >= 0 ? cur.id : 0; }

static void path_of(long long id, char *o, size_t n)
{
	snprintf(o, n, "%s/%lld.lcr", dir, id);
}

static void flags_str(uint32_t f, char *o)
{
	int k = 0;
	if (f & F_VIDEO) o[k++] = 'v';
	if (f & F_CALLER) o[k++] = 'a';
	if (f & F_HOME) o[k++] = 'b';
	if (f & F_PAD) o[k++] = 'p';
	if (f & F_WALLPAD) o[k++] = 'w';
	if (f & F_OPEN) o[k++] = 'o';
	if (f & F_RUN) o[k++] = 'r';
	if (!k) o[k++] = '-';
	o[k] = 0;
}

static void item_line(char *l, size_t n, const char *kind, const struct item *it)
{
	char f[10];
	flags_str(it->flags, f);
	snprintf(l, n, "REC|%s|%lld|%u|%s|%u|%s|%s", kind, it->id, (it->ms + 500) / 1000, it->station[0] ? it->station : "-", it->kb, f,
		 door_kind(it->station));
}

static void space_now(void)
{
	struct statvfs sv;
	space_at = mono_f();
	if (statvfs(dir, &sv) != 0)
		return;
	total_mb = (long long)sv.f_blocks * (long long)sv.f_frsize / 1048576;
	used_mb = total_mb - (long long)sv.f_bavail * (long long)sv.f_frsize / 1048576;
}

/* REC lines go to every pad, v1 and v2 (event() reaches only v1 pads; REC is not a broker topic) */
static void to_all(const char *l)
{
	struct conn *list[CONN_SNAP];
	int n = conns_snapshot(list);
	for (int i = 0; i < n; i++)
		send_to(list[i], l);
	logmsg("event %s -> %d panel(s)", l, n);
}

static void status_line(char *l, size_t n)
{
	snprintf(l, n, "REC|S|%s|%d|%lld|%lld", state, nl, used_mb, total_mb);
}

static void status_push(void)
{
	char l[64];
	status_line(l, sizeof l);
	snprintf(state_sent, sizeof state_sent, "%s", state);
	to_all(l);
}

void rec_hello(struct conn *c)
{
	char l[64];
	if (!on)
		return;   /* no line at all: the pad records by itself */
	status_line(l, sizeof l);
	send_to(c, l);
}

static struct item *item_find(long long id)
{
	for (int i = 0; i < nl; i++)
		if (L[i].id == id)
			return &L[i];
	return NULL;
}

static struct item *item_add(long long id)
{
	if (nl == capl) {
		int c = capl ? capl * 2 : 64;
		struct item *n = realloc(L, sizeof *L * (size_t)c);
		if (!n)
			abort();
		L = n;
		capl = c;
	}
	int i = nl++;
	while (i > 0 && L[i - 1].id > id) {
		L[i] = L[i - 1];
		i--;
	}
	memset(&L[i], 0, sizeof L[i]);
	L[i].id = id;
	return &L[i];
}

static void item_del(long long id)
{
	for (int i = 0; i < nl; i++)
		if (L[i].id == id) {
			memmove(L + i, L + i + 1, sizeof *L * (size_t)(nl - i - 1));
			nl--;
			return;
		}
}

/* the head of a file, or what its records say when the head was never finished (power cut) */
static int file_item(const char *p, struct item *it)
{
	unsigned char h[HDR];
	struct stat st;
	int f = open(p, O_RDONLY | O_CLOEXEC);
	if (f < 0)
		return 0;
	int ok = read(f, h, HDR) == HDR && !memcmp(h, "LCR1", 4) && rd32(h + 4) == 1 && fstat(f, &st) == 0;
	if (ok) {
		it->id = (long long)(rd32(h + 8) | (unsigned long long)rd32(h + 12) << 32);
		memcpy(it->station, h + 16, 15);
		it->station[15] = 0;
		for (char *c = it->station; *c; c++)
			if (!((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || *c == '?'))
				*c = '_';
		it->ms = rd32(h + 32);
		it->flags = rd32(h + 36);
		it->kb = (uint32_t)((st.st_size + 1023) / 1024);
		if (it->flags & F_RUN) {   /* never closed: the last whole record tells how long it is */
			off_t pos = HDR;
			unsigned char r[8];
			uint32_t ms = 0, fl = it->flags & ~(F_RUN | F_VIDEO | F_CALLER | F_HOME);
			while (pread(f, r, 8, pos) == 8) {
				uint32_t ln = r[1] | (uint32_t)r[2] << 8 | (uint32_t)r[3] << 16;
				if (pos + 8 + (off_t)ln > st.st_size || !(r[0] == 'F' || r[0] == 'A' || r[0] == 'B'))
					break;
				ms = rd32(r + 4);
				fl |= r[0] == 'F' ? F_VIDEO : r[0] == 'A' ? F_CALLER : F_HOME;
				pos += 8 + (off_t)ln;
			}
			it->ms = ms;
			it->flags = fl;
		}
	}
	close(f);
	return ok;
}

static void scan(void)
{
	DIR *d = opendir(dir);
	struct dirent *e;
	nl = 0;
	if (!d)
		return;
	while ((e = readdir(d))) {
		size_t n = strlen(e->d_name);
		char p[600];
		struct item it;
		if (n < 5 || strcmp(e->d_name + n - 4, ".lcr"))
			continue;
		snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
		memset(&it, 0, sizeof it);
		if (file_item(p, &it) && it.id > 0 && !item_find(it.id))
			*item_add(it.id) = it;
	}
	closedir(d);
}

static void player_end(struct player *p, const char *why)
{
	char z[16];
	if (!p->v)
		return;
	snprintf(z, sizeof z, "Z%s", why);
	video_send(p->v, (const unsigned char *)z, strlen(z), 0, 0);
	if (p->fd >= 0)
		close(p->fd);
	p->fd = -1;
	p->v = NULL;
}

static void remove_id(long long id)
{
	char p[600];
	for (int i = 0; i < NPLAY; i++)
		if (P[i].v && P[i].id == id)
			player_end(&P[i], "gone");
	path_of(id, p, sizeof p);
	unlink(p);
	item_del(id);
}

/* room for what comes: the oldest go while less than REC_KEEP_MB is free */
static void prune(void)
{
	space_now();
	while (nl && total_mb - used_mb < keep_mb) {
		long long id = L[0].id;
		char l[48];
		if (wfd >= 0 && id == cur.id)
			break;
		logmsg("rec: %lld removed (the oldest; %lld MB free of %lld)", id, total_mb - used_mb, total_mb);
		remove_id(id);
		n_pruned++;
		snprintf(l, sizeof l, "REC|D|%lld|ok", id);
		to_all(l);
		space_now();
	}
}

static int storage_open(void)
{
	struct stat st;
	if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
		logmsg("rec: %s: %s", dir, strerror(errno));
		return 0;
	}
	if (strcmp(dev, "none")) {
		char d[160];
		struct stat a, b;
		snprintf(d, sizeof d, "%s/..", dir);
		int mounted = stat(dir, &a) == 0 && stat(d, &b) == 0 && a.st_dev != b.st_dev;
		if (!mounted && mount(dev, dir, "ext4", MS_NOATIME | MS_NOSUID | MS_NODEV | MS_NOEXEC, "") != 0) {
			logmsg("rec: %s on %s: %s", dev, dir, strerror(errno));
			return 0;
		}
	}
	if (stat(dir, &st) != 0 || access(dir, W_OK) != 0) {
		logmsg("rec: %s cannot be written", dir);
		return 0;
	}
	return 1;
}

/* the partition named "rec" (no udev names are relied on) */
static void find_dev(void)
{
	char rp[PATH_MAX];
	/* udev's name first: a partition added while running (partx) has no PARTNAME in sysfs until the next boot */
	if (realpath("/dev/disk/by-partlabel/rec", rp) && strlen(rp) < sizeof dev) {
		snprintf(dev, sizeof dev, "%s", rp);
		return;
	}
	DIR *d = opendir("/sys/class/block");
	struct dirent *e;
	if (!d)
		return;
	while ((e = readdir(d)) && !dev[0]) {
		char p[400], line[128];
		snprintf(p, sizeof p, "/sys/class/block/%s/uevent", e->d_name);
		FILE *f = fopen(p, "r");
		if (!f)
			continue;
		while (fgets(line, sizeof line, f))
			if (!strcmp(line, "PARTNAME=rec\n"))
				snprintf(dev, sizeof dev, "/dev/%.100s", e->d_name);
		fclose(f);
	}
	closedir(d);
}

void rec_init(void)
{
	const char *s;
	for (int i = 0; i < NPLAY; i++)
		P[i].fd = -1;
	on = cfg_int("REC", 0, 0) == 1;
	if (!on)
		return;
	keep_mb = cfg_int("REC_KEEP_MB", 200, 1);
	snprintf(dir, sizeof dir, "%s", cfg_or("REC_DIR", "/run/lancap-rec"));
	s = cfg("REC_DEV");
	if (s && *s)
		snprintf(dev, sizeof dev, "%s", s);
	else
		find_dev();
	if (!dev[0]) {
		state = "err";
		logmsg("rec: no partition named rec (REC_DEV): calls are not recorded, the pads record by themselves");
		return;
	}
	if (!storage_open()) {
		state = "err";
		return;
	}
	ready = 1;
	state = "ok";
	scan();
	space_now();
	logmsg("rec ON: %s (%s), %d recording(s), %lld of %lld MB used", dir, dev, nl, used_mb, total_mb);
}

static void header_write(int running)
{
	unsigned char h[HDR];
	if (wfd < 0)
		return;
	memset(h, 0, sizeof h);
	memcpy(h, "LCR1", 4);
	le32(h + 4, 1);
	le32(h + 8, (uint32_t)(unsigned long long)cur.id);
	le32(h + 12, (uint32_t)((unsigned long long)cur.id >> 32));
	memcpy(h + 16, cur.station, strlen(cur.station));
	le32(h + 32, cur.ms);
	le32(h + 36, cur.flags | (running ? F_RUN : 0));
	le32(h + 40, n_pic);
	le32(h + 44, n_a);
	le32(h + 48, n_b);
	if (pwrite(wfd, h, HDR, 0) != HDR)
		logmsg("rec: %lld: the head was not written (%s)", cur.id, strerror(errno));
	hdr_at = mono_f();
}

static void fail(const char *what)
{
	logmsg("rec: %lld: %s (%s): this call is not recorded further", cur.id, what, strerror(errno));
	if (wfd >= 0) {
		header_write(0);   /* what got there is kept, and is no longer "running" */
		close(wfd);
	}
	wfd = -1;
	buf_free(&wb);
	memset(&wb, 0, sizeof wb);
	state = "err";
	struct item *it = item_find(cur.id);
	if (it) {
		char l[64];
		*it = cur;
		it->flags &= ~F_RUN;
		item_line(l, sizeof l, "N", it);
		to_all(l);
	}
}

static void flush_now(void)
{
	flush_at = mono_f();
	while (wfd >= 0 && wb.len) {
		ssize_t w = write(wfd, BUF_D(&wb), wb.len);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0) {
			fail("write");
			return;
		}
		buf_drop(&wb, (size_t)w);
	}
}

void rec_calls(void)
{
	for (int i = 0; i < NPLAY; i++)
		player_end(&P[i], "call");
}

void rec_start(const char *station, long long epoch)
{
	char p[600];
	if (!rec_on())
		return;
	if (wfd >= 0)
		rec_stop("", 0);
	rec_calls();
	if (!strcmp(state, "err"))
		state = "ok";   /* a write that failed: tried again with the next call */
	prune();
	memset(&cur, 0, sizeof cur);
	cur.id = epoch > 0 ? epoch : wall_now();
	while (item_find(cur.id))
		cur.id++;
	snprintf(cur.station, sizeof cur.station, "%s", station);
	path_of(cur.id, p, sizeof p);
	wfd = open(p, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (wfd < 0) {
		fail("create");
		return;
	}
	n_pic = n_a = n_b = 0;
	t0 = mono_f();
	unsigned char z[HDR] = { 0 };
	buf_add(&wb, z, HDR);
	flush_now();
	header_write(1);
	struct item *it = item_add(cur.id);
	*it = cur;
	it->flags = F_RUN;
	n_made++;
	logmsg("rec: %lld started (station %s)", cur.id, station);
}

static void put(int kind, const unsigned char *head, int hn, const unsigned char *d, int n)
{
	unsigned char r[8];
	if (wfd < 0 || n <= 0 || hn + n > REC_MAX_PAYLOAD)
		return;
	uint32_t ms = (uint32_t)((mono_f() - t0) * 1000), ln = (uint32_t)(hn + n);
	r[0] = (unsigned char)kind;
	r[1] = (unsigned char)ln;
	r[2] = (unsigned char)(ln >> 8);
	r[3] = (unsigned char)(ln >> 16);
	le32(r + 4, ms);
	buf_add(&wb, r, 8);
	if (hn)
		buf_add(&wb, head, (size_t)hn);
	buf_add(&wb, d, (size_t)n);
	cur.ms = ms;
	if (wb.len >= 65536)
		flush_now();
}

void rec_picture(int intra, const unsigned char *d, int n)
{
	unsigned char h[5];
	if (wfd < 0)
		return;
	if (!n_pic && !intra)
		return;   /* nothing a decoder could begin with */
	h[0] = (unsigned char)intra;
	le32(h + 1, 0);
	put('F', h, 5, d, n);
	n_pic++;
	cur.flags |= F_VIDEO;
}

void rec_audio(int home, const unsigned char *pl, int n)
{
	if (wfd < 0 || n > 512)
		return;
	put(home ? 'B' : 'A', NULL, 0, pl, n);
	if (home) {
		n_b++;
		cur.flags |= F_HOME;
	} else {
		n_a++;
		cur.flags |= F_CALLER;
	}
}

void rec_stop(const char *by, int opened)
{
	char l[64];
	if (wfd < 0)
		return;
	if (!strcmp(by, "wallpad"))
		cur.flags |= F_WALLPAD;
	else if (by[0] && strcmp(by, "-"))
		cur.flags |= F_PAD;
	if (opened)
		cur.flags |= F_OPEN;
	flush_now();
	if (wfd < 0)
		return;
	header_write(0);
	struct stat st;
	cur.kb = fstat(wfd, &st) == 0 ? (uint32_t)((st.st_size + 1023) / 1024) : 0;
	/* on the card for good in a child: fsync can take seconds there */
	pid_t pid = nsync < (int)(sizeof syncers / sizeof *syncers) ? fork() : -1;
	if (pid == 0) {
		for (int i = 0; i < 1024; i++)
			if (i != wfd)
				close(i);   /* sockets held here would keep a pad's link half open and its port taken */
		fsync(wfd);
		_exit(0);
	}
	if (pid > 0)
		syncers[nsync++] = pid;
	else
		fsync(wfd);   /* no child (8 still at it, or fork failed): here, once */
	close(wfd);
	wfd = -1;
	struct item *it = item_find(cur.id);
	if (it)
		*it = cur;
	logmsg("rec: %lld finished: %u s, %u kB, %u pictures, %u + %u audio packets", cur.id, (cur.ms + 500) / 1000, cur.kb, n_pic, n_a, n_b);
	item_line(l, sizeof l, "N", &cur);
	to_all(l);
	space_now();
	status_push();
}

/* ---------------------------------------------------------------- playing */
static struct player *player_of(struct vconn *v)
{
	for (int i = 0; i < NPLAY; i++)
		if (P[i].v == v)
			return &P[i];
	return NULL;
}

void rec_viewer_gone(struct vconn *v)
{
	struct player *p = player_of(v);
	if (!p)
		return;
	if (p->fd >= 0)
		close(p->fd);
	p->fd = -1;
	p->v = NULL;
}

static void zsend(struct vconn *v, const char *why)
{
	char z[16];
	snprintf(z, sizeof z, "Z%s", why);
	video_send(v, (const unsigned char *)z, strlen(z), 0, 0);
}

/* the last INTRA picture at or before ms (the first one when first): its place in the file and its time */
static int find_intra(int f, uint32_t want, int first, off_t *at, uint32_t *ms)
{
	off_t pos = HDR;
	unsigned char r[9];
	int found = 0;
	for (;;) {
		ssize_t k = pread(f, r, 9, pos);
		if (k < 8)
			break;
		uint32_t ln = r[1] | (uint32_t)r[2] << 8 | (uint32_t)r[3] << 16, t = rd32(r + 4);
		if (ln > REC_MAX_PAYLOAD)
			break;
		if (found && t > want)
			break;
		if (r[0] == 'F' && k == 9 && r[8]) {
			*at = pos;
			*ms = t;
			found = 1;
			if (first)
				break;
		}
		pos += 8 + (off_t)ln;
	}
	return found;
}

static int send_rec(struct vconn *v, int f, off_t pos, const unsigned char *head)
{
	uint32_t ln = head[1] | (uint32_t)head[2] << 8 | (uint32_t)head[3] << 16, ms = rd32(head + 4);
	if (ln < 1 || ln > REC_MAX_PAYLOAD)
		return -1;
	unsigned char *b = malloc((size_t)ln + 1);
	if (!b)
		abort();
	int ok = pread(f, b + 1, ln, pos + 8) == (ssize_t)ln;
	if (!ok) {
		free(b);
		return 1;   /* the file ends inside this record (a power cut): its end */
	}
	if (ok) {
		b[0] = head[0];
		if (head[0] == 'F' && ln > 5) {
			be32(b + 2, ms * 90u);   /* 90 kHz, 0 = the recording's start */
			video_send(v, b, (size_t)ln + 1, 1, b[1]);
		} else if (head[0] != 'F') {
			video_send(v, b, (size_t)ln + 1, 0, 0);
		}
	}
	free(b);
	return ok ? 0 : -1;
}

static void play(struct vconn *v, long long id, long start_s, int thumb)
{
	struct item *it = item_find(id);
	struct player *p = player_of(v);
	char path[600], r[64];
	off_t at = 0;
	uint32_t ms = 0;
	if (rec_id() || video_capturing()) {
		zsend(v, "call");
		return;
	}
	if (thumb && p) {
		zsend(v, "busy");
		return;
	}
	if (p)
		player_end(p, "stop");
	if (!it) {
		zsend(v, "gone");
		return;
	}
	if (it->flags & F_RUN) {
		zsend(v, "busy");
		return;
	}
	path_of(id, path, sizeof path);
	int f = open(path, O_RDONLY | O_CLOEXEC);
	if (f < 0) {
		zsend(v, "gone");
		return;
	}
	int has = find_intra(f, start_s < 0 ? 0 : (uint32_t)start_s * 1000u, thumb, &at, &ms);
	if (thumb) {
		unsigned char h[8];
		if (has && pread(f, h, 8, at) == 8) {
			snprintf(r, sizeof r, "R%lld|%u|%s|%u", id, (it->ms + 500) / 1000, it->station[0] ? it->station : "-", ms / 1000);
			video_send(v, (const unsigned char *)r, strlen(r), 0, 0);
			video_resync(v);
			send_rec(v, f, at, h);
			zsend(v, "thumb");
		} else {
			zsend(v, "gone");
		}
		close(f);
		return;
	}
	if (!has) {   /* no picture: the voices from the asked second */
		unsigned char h[8];
		uint32_t want = start_s < 0 ? 0 : (uint32_t)start_s * 1000u;
		at = HDR;
		ms = 0;
		while (want && pread(f, h, 8, at) == 8) {   /* the first record at or after it; R says its second */
			uint32_t ln = h[1] | (uint32_t)h[2] << 8 | (uint32_t)h[3] << 16;
			ms = rd32(h + 4);
			if (ms >= want || ln > REC_MAX_PAYLOAD)
				break;
			at += 8 + (off_t)ln;
		}
	}
	for (int i = 0; i < NPLAY && !p; i++)
		if (!P[i].v)
			p = &P[i];
	if (!p) {
		close(f);
		zsend(v, "busy");
		return;
	}
	p->v = v;
	p->fd = f;
	p->id = id;
	p->pos = at;
	p->have = 0;
	p->t0 = mono_f() - ms / 1000.0;
	snprintf(r, sizeof r, "R%lld|%u|%s|%u", id, (it->ms + 500) / 1000, it->station[0] ? it->station : "-", ms / 1000);
	video_send(v, (const unsigned char *)r, strlen(r), 0, 0);
	video_resync(v);
	n_played++;
}

void rec_viewer(struct vconn *v, const unsigned char *pt, int n)
{
	char s[40];
	if (!rec_on() || n < 1 || n >= (int)sizeof s)
		return;
	memcpy(s, pt, (size_t)n);
	s[n] = 0;
	if (s[0] == 'X') {
		struct player *p = player_of(v);
		if (p)
			player_end(p, "stop");
		return;
	}
	char *bar = strchr(s, '|');
	long start = 0;
	if (bar) {
		*bar = 0;
		start = strtol(bar + 1, NULL, 10);
	}
	long long id = strtoll(s + 1, NULL, 10);
	if (id <= 0)
		return;
	if (start < 0 || start > 86400) {
		zsend(v, "gone");
		return;
	}
	play(v, id, start, s[0] == 'T');
}

static void players_tick(void)
{
	double now = mono_f();
	for (int i = 0; i < NPLAY; i++) {
		struct player *p = &P[i];
		if (!p->v)
			continue;
		for (int turn = 0; turn < 64 && p->v; turn++) {
			if (!p->have) {
				if (pread(p->fd, p->head, 8, p->pos) != 8) {
					player_end(p, "end");
					break;
				}
				p->have = 1;
			}
			if (rd32(p->head + 4) / 1000.0 > now - p->t0)
				break;
			if (video_queued(p->v) > 300000)
				break;   /* a slow link: the rest waits (the pictures are dropped by the link's own rule) */
			struct vconn *v = p->v;
			uint32_t ln = p->head[1] | (uint32_t)p->head[2] << 8 | (uint32_t)p->head[3] << 16;
			int sr = send_rec(v, p->fd, p->pos, p->head);
			if (sr != 0) {
				player_end(p, sr > 0 ? "end" : "err");
				break;
			}
			if (p->v != v)
				break;   /* the link went with that send */
			p->pos += 8 + (off_t)ln;
			p->have = 0;
		}
	}
}

void rec_tick(void)
{
	double now;
	if (!on)
		return;
	now = mono_f();
	for (int i = 0; i < nsync;)   /* only our own children: other helpers are waited for by whoever started them */
		if (waitpid(syncers[i], NULL, WNOHANG) != 0)
			syncers[i] = syncers[--nsync];
		else
			i++;
	if (wfd >= 0) {
		if (wb.len && now - flush_at >= 1)
			flush_now();
		if (wfd >= 0 && now - hdr_at >= 10) {
			header_write(1);
			prune();
		}
	}
	players_tick();
	if (strcmp(state_sent, state))
		status_push();
}

int rec_wait_ms(void)
{
	int w = -1;
	if (!on)
		return -1;
	if (wfd >= 0)
		w = 1000;
	double now = mono_f();
	for (int i = 0; i < NPLAY; i++) {
		if (!P[i].v)
			continue;
		int t = 20;
		if (video_queued(P[i].v) > 300000)
			t = 1000;
		else if (P[i].have) {
			double d = rd32(P[i].head + 4) / 1000.0 - (now - P[i].t0);
			t = d <= 0.002 ? 2 : d > 1 ? 1000 : (int)(d * 1000);
		}
		if (w < 0 || t < w)
			w = t;
	}
	return w;
}

/* ---------------------------------------------------------------- pad lines */
int rec_cmd(struct conn *c, const char *s0, size_t n)
{
	char s[72], *w[5], *save = NULL, l[72];
	int nw = 0;
	if (n < 4 || n > 63 || memcmp(s0, "REC|", 4))
		return 0;
	memcpy(s, s0, n);
	s[n] = 0;
	for (char *t = strtok_r(s, "|", &save); t && nw < 5; t = strtok_r(NULL, "|", &save))
		w[nw++] = t;
	if (!rec_on()) {
		if (on)
			rec_hello(c);   /* REC|S|err: nothing to list */
		return 1;
	}
	if (nw == 4 && !strcmp(w[1], "LIST")) {
		long long before = strtoll(w[2], NULL, 10);
		int want = atoi(w[3]), k = 0, more = 0;
		if (want < 1)
			want = 1;
		if (want > 10)
			want = 10;
		for (int i = nl - 1; i >= 0; i--) {
			if (before > 0 && L[i].id >= before)
				continue;
			if (k == want) {
				more = 1;
				break;
			}
			struct item it = L[i];
			if (wfd >= 0 && it.id == cur.id) {
				it.ms = cur.ms;
				it.flags = cur.flags | F_RUN;
			}
			item_line(l, sizeof l, "L", &it);
			if (!send_to(c, l))
				return 1;
			k++;
		}
		snprintf(l, sizeof l, "REC|LEND|%d|%d", k, more);
		send_to(c, l);
	} else if (nw == 3 && !strcmp(w[1], "DEL")) {
		long long id = strtoll(w[2], NULL, 10);
		struct item *it = item_find(id);
		if (!it || (wfd >= 0 && id == cur.id)) {
			snprintf(l, sizeof l, "REC|D|%.20s|fail", w[2]);
			send_to(c, l);
			return 1;
		}
		remove_id(id);
		logmsg("rec: %lld removed by a pad", id);
		snprintf(l, sizeof l, "REC|D|%lld|ok", id);
		to_all(l);
		space_now();
		status_push();
	}
	return 1;
}

void rec_status(char *o, size_t n)
{
	if (!on) {
		snprintf(o, n, "off (REC=0)");
		return;
	}
	int playing = 0;
	for (int i = 0; i < NPLAY; i++)
		playing += P[i].v != NULL;
	if (mono_f() - space_at > 30 && ready)
		space_now();
	snprintf(o, n, "%s, %s on %s; %d recording(s), %lld of %lld MB used; %s; %ld made, %ld removed for room, %ld played, %d playing now", state, dev,
		 dir, nl, used_mb, total_mb, wfd >= 0 ? "recording now" : "idle", n_made, n_pruned, n_played, playing);
}

void rec_quit(void)
{
	if (wfd >= 0) {
		flush_now();
		if (wfd >= 0) {
			header_write(0);
			fsync(wfd);
			close(wfd);
		}
		wfd = -1;
	}
}
