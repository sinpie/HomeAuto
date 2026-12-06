/* ota-init: /init of the LANcap initramfs (static, no libraries).
 *
 * 1. mount /proc /sys /dev, wait for the SD card partitions
 * 2. if the ota partition holds a staged update (PENDING + pending.img), check the image against
 *    the checksums in PENDING, write the rootfs, then the boot partition (kernel last), delete PENDING
 *    and reboot. Power loss before PENDING is deleted just runs this again on the next boot.
 * 3. otherwise mount the real root file system read-only and hand over to /sbin/init.
 *
 * A damaged staged image (checksum mismatch) is discarded and the board boots normally.
 * Test mode (OTA_INIT_TEST=1 in the environment): no mounts, no reboot, no exec; paths from OTA_INIT_*.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>
#include "lota.h"

static int testmode;
static const char *env(const char *n, const char *d) { const char *v = getenv(n); return v && *v ? v : d; }
static void say(const char *m) { fprintf(stderr, "ota-init: %s\n", m); }
static void sayf(const char *m, const char *a) { fprintf(stderr, "ota-init: %s %s\n", m, a); }

/* ---- SHA-256 ---- */
typedef struct { uint32_t h[8]; uint64_t len; unsigned char buf[64]; unsigned n; } sha_t;
static const uint32_t K[64] = {
 0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
 0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
 0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
 0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha_block(sha_t *s, const unsigned char *p) {
  uint32_t w[64], a, b, c, d, e, f, g, h;
  for (int i = 0; i < 16; i++) w[i] = be32(p + 4 * i);
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = ROR(w[i-15], 7) ^ ROR(w[i-15], 18) ^ (w[i-15] >> 3), s1 = ROR(w[i-2], 17) ^ ROR(w[i-2], 19) ^ (w[i-2] >> 10);
    w[i] = w[i-16] + s0 + w[i-7] + s1;
  }
  a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3]; e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
  for (int i = 0; i < 64; i++) {
    uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
    uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
    h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}
static void sha_init(sha_t *s) {
  static const uint32_t i0[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
  memcpy(s->h, i0, sizeof i0); s->len = 0; s->n = 0;
}
static void sha_add(sha_t *s, const unsigned char *p, size_t n) {
  s->len += n;
  while (n) {
    size_t k = 64 - s->n; if (k > n) k = n;
    memcpy(s->buf + s->n, p, k); s->n += k; p += k; n -= k;
    if (s->n == 64) { sha_block(s, s->buf); s->n = 0; }
  }
}
static void sha_hex(sha_t *s, char *out) {
  uint64_t bits = s->len * 8; unsigned char pad[72] = {0x80}; unsigned pl = (s->n < 56 ? 56 : 120) - s->n;
  unsigned char lenb[8]; for (int i = 0; i < 8; i++) lenb[i] = bits >> (56 - 8 * i);
  sha_add(s, pad, pl); sha_add(s, lenb, 8);
  for (int i = 0; i < 8; i++) sprintf(out + 8 * i, "%08x", s->h[i]);
}

/* ---- helpers ---- */
static int write_full(int fd, const unsigned char *p, size_t n) {
  while (n) { ssize_t w = write(fd, p, n); if (w < 0) { if (errno == EINTR) continue; return -1; } p += w; n -= w; }
  return 0;
}
static int read_full(int fd, unsigned char *p, size_t n) {
  size_t got = 0;
  while (got < n) { ssize_t r = read(fd, p + got, n - got); if (r < 0) { if (errno == EINTR) continue; return -1; } if (r == 0) break; got += r; }
  return got == n ? 0 : -1;
}
static int wait_dev(const char *path, int seconds) {
  for (int i = 0; i < seconds * 10; i++) { if (access(path, F_OK) == 0) return 1; usleep(100000); }
  return 0;
}

/* sha256 of [off, off+len) of fd; compare with hex */
static int check_section(int fd, uint64_t off, uint64_t len, const char *want) {
  static unsigned char buf[1 << 20]; sha_t s; sha_init(&s);
  if (lseek(fd, off, SEEK_SET) < 0) return 0;
  while (len) {
    size_t k = len > sizeof buf ? sizeof buf : (size_t)len;
    if (read_full(fd, buf, k)) return 0;
    sha_add(&s, buf, k); len -= k;
  }
  char h[65]; sha_hex(&s, h); return !strcmp(h, want);
}
/* copy [off, off+len) of src to the device, then flush */
static int flash(int src, uint64_t off, uint64_t len, const char *dev) {
  static unsigned char buf[1 << 20];
  int out = open(dev, O_WRONLY); if (out < 0) { sayf("cannot open", dev); return 0; }
  if (lseek(src, off, SEEK_SET) < 0) { close(out); return 0; }
  uint64_t done = 0, next = 0;
  while (done < len) {
    size_t k = len - done > sizeof buf ? sizeof buf : (size_t)(len - done);
    if (read_full(src, buf, k) || write_full(out, buf, k)) { sayf("write failed", dev); close(out); return 0; }
    done += k;
    if (done >= next) { fprintf(stderr, "ota-init: %s %llu / %llu MB\n", dev, (unsigned long long)(done >> 20), (unsigned long long)(len >> 20)); next += 32u << 20; }
  }
  fsync(out); close(out); return 1;
}

/* returns 1 when an update was applied (reboot needed) */
static int apply_pending(const char *mnt) {
  char mark[256], img[256];
  snprintf(mark, sizeof mark, "%s/PENDING", mnt); snprintf(img, sizeof img, "%s/pending.img", mnt);
  FILE *f = fopen(mark, "r"); if (!f) return 0;
  unsigned ver; unsigned long long bs, rs; char bh[80], rh[80];
  int ok = fscanf(f, "%u %llu %llu %79s %79s", &ver, &bs, &rs, bh, rh) == 5; fclose(f);
  int fd = ok ? open(img, O_RDONLY) : -1;
  if (fd < 0 || strlen(bh) != 64 || strlen(rh) != 64) { say("marker or image unreadable; discarding the staged update"); unlink(mark); return 0; }
  fprintf(stderr, "ota-init: staged update version %u found\n", ver);
  if (!check_section(fd, 0, bs, bh) || !check_section(fd, bs, rs, rh)) {
    say("staged image does not match its checksums; discarding"); close(fd); unlink(mark); unlink(img); return 0;
  }
  say("image verified, writing rootfs then boot - do not power off");
  const char *rdev = env("OTA_INIT_ROOT", OTA_ROOT_DEV), *bdev = env("OTA_INIT_BOOT", OTA_BOOT_DEV);
  if (!flash(fd, bs, rs, rdev) || !flash(fd, 0, bs, bdev)) {
    say("writing failed; the update stays staged and is retried on the next boot"); close(fd); return -1;
  }
  close(fd); unlink(mark); unlink(img); sync();
  say("update applied");
  return 1;
}

int main(int argc, char **argv) {
  testmode = getenv("OTA_INIT_TEST") != NULL;
  const char *mnt = env("OTA_INIT_MNT", "/ota");
  if (!testmode) {
    mount("proc", "/proc", "proc", 0, ""); mount("sysfs", "/sys", "sysfs", 0, ""); mount("devtmpfs", "/dev", "devtmpfs", 0, "");
    int con = open("/dev/console", O_RDWR); if (con >= 0) { dup2(con, 0); dup2(con, 1); dup2(con, 2); }
    if (!wait_dev(OTA_ROOT_DEV, 20)) say("root partition did not appear");
    mkdir("/ota", 0700);
    if (wait_dev(OTA_PART_DEV, 3) && mount(OTA_PART_DEV, "/ota", "ext4", MS_NOSUID | MS_NODEV | MS_NOEXEC, "") == 0) {
      int r = apply_pending("/ota"); sync(); umount("/ota");
      if (r > 0) { reboot(RB_AUTOBOOT); for (;;) pause(); }
      if (r < 0) { sleep(5); reboot(RB_AUTOBOOT); for (;;) pause(); }   /* retry the write */
    }
  } else {
    int r = apply_pending(mnt); return r > 0 ? 0 : r < 0 ? 2 : 3;
  }
  /* normal boot: real root, read-only, then hand over */
  mkdir("/newroot", 0755);
  int tries = 0;
  while (mount(OTA_ROOT_DEV, "/newroot", "ext4", MS_RDONLY | MS_NOATIME, "") != 0) {
    if (++tries > 20) { say("cannot mount the root file system"); for (;;) sleep(60); }
    sleep(1);
  }
  mount("/dev", "/newroot/dev", NULL, MS_MOVE, NULL); mount("/proc", "/newroot/proc", NULL, MS_MOVE, NULL); mount("/sys", "/newroot/sys", NULL, MS_MOVE, NULL);
  if (chdir("/newroot") || mount(".", "/", NULL, MS_MOVE, NULL) || chroot(".") || chdir("/")) { say("switch to the root file system failed"); for (;;) sleep(60); }
  argv[0] = "/sbin/init";
  execv("/sbin/init", argv);
  say("exec /sbin/init failed"); for (;;) sleep(60);
}
