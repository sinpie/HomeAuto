/* lancap-ota: receive, check and stage a LANcap OTA package (runs on the board, as root, over SSH).
 *
 *   lancap-ota stage     stdin: "<root password>\n" followed by the .lota package
 *   lancap-ota status    installed version, staged version (if any), lock state
 *   lancap-ota cancel    delete a staged update
 *
 * Nothing is written to the boot or rootfs partition here: the verified plain image goes to the
 * "ota" partition and the initramfs flasher (ota-init) applies it on the next boot.
 * The password is checked against the root hash in /etc/shadow (5 failures -> locked for 10 min)
 * and is the key material of the package (scrypt), so a package made with another password
 * is rejected by its authentication tags. The password is never written anywhere.
 *
 * Environment overrides exist for the tests only (LOTA_*): they point at files instead of the
 * real partitions.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <linux/fs.h>
#include "lota.h"

/* libcrypto (3.x) and libcrypt, declared by hand so the build needs only the shared objects */
typedef struct evp_cipher_ctx_st EVP_CIPHER_CTX;
typedef struct evp_cipher_st EVP_CIPHER;
typedef struct evp_md_ctx_st EVP_MD_CTX;
typedef struct evp_md_st EVP_MD;
EVP_CIPHER_CTX *EVP_CIPHER_CTX_new(void);
void EVP_CIPHER_CTX_free(EVP_CIPHER_CTX *);
const EVP_CIPHER *EVP_aes_256_gcm(void);
int EVP_DecryptInit_ex(EVP_CIPHER_CTX *, const EVP_CIPHER *, void *, const unsigned char *, const unsigned char *);
int EVP_DecryptUpdate(EVP_CIPHER_CTX *, unsigned char *, int *, const unsigned char *, int);
int EVP_DecryptFinal_ex(EVP_CIPHER_CTX *, unsigned char *, int *);
int EVP_CIPHER_CTX_ctrl(EVP_CIPHER_CTX *, int, int, void *);
EVP_MD_CTX *EVP_MD_CTX_new(void);
void EVP_MD_CTX_free(EVP_MD_CTX *);
const EVP_MD *EVP_sha256(void);
int EVP_DigestInit_ex(EVP_MD_CTX *, const EVP_MD *, void *);
int EVP_DigestUpdate(EVP_MD_CTX *, const void *, size_t);
int EVP_DigestFinal_ex(EVP_MD_CTX *, unsigned char *, unsigned int *);
int EVP_PBE_scrypt(const char *, size_t, const unsigned char *, size_t, uint64_t, uint64_t, uint64_t, uint64_t,
                   unsigned char *, size_t);
char *crypt(const char *, const char *);
#define CTRL_SET_IVLEN 0x9
#define CTRL_GET_TAG 0x10
#define CTRL_SET_TAG 0x11

static const char *env(const char *name, const char *dflt) { const char *v = getenv(name); return v && *v ? v : dflt; }
static void die(const char *msg) { fprintf(stderr, "ERROR %s\n", msg); exit(1); }
static void die_errno(const char *msg) { fprintf(stderr, "ERROR %s: %s\n", msg, strerror(errno)); exit(1); }

static int read_full(int fd, void *buf, size_t n) {
  unsigned char *p = buf; size_t got = 0;
  while (got < n) { ssize_t r = read(fd, p + got, n - got); if (r < 0) { if (errno == EINTR) continue; return -1; } if (r == 0) break; got += r; }
  return got == n ? 0 : got == 0 ? 1 : -1;   /* 0 ok, 1 clean EOF at start, -1 short/error */
}
static int write_full(int fd, const void *buf, size_t n) {
  const unsigned char *p = buf;
  while (n) { ssize_t w = write(fd, p, n); if (w < 0) { if (errno == EINTR) continue; return -1; } p += w; n -= w; }
  return 0;
}
static void hex(const unsigned char *b, int n, char *out) { for (int i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", b[i]); }

/* ---- lock after wrong passwords: count and time of the last failure in a tmpfs file ---- */
static const char *lock_file(void) { return env("LOTA_LOCK", "/run/lancap-ota.lock"); }
static void lock_read(int *fails, long *last) {
  FILE *f = fopen(lock_file(), "r"); *fails = 0; *last = 0;
  if (f) { if (fscanf(f, "%d %ld", fails, last) != 2) { *fails = 0; *last = 0; } fclose(f); }
}
static long now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec; }
static void lock_write(int fails, long last) {
  FILE *f = fopen(lock_file(), "w"); if (!f) return; fprintf(f, "%d %ld\n", fails, last); fclose(f);
}
static long locked_for(void) {
  int fails; long last; lock_read(&fails, &last);
  long window = atol(env("LOTA_LOCK_SEC", "600"));
  if (fails >= 5) { long left = window - (now_s() - last); if (left > 0) return left; lock_write(0, 0); }
  return 0;
}

/* ---- password: root hash in shadow ---- */
static int password_ok(const char *pw) {
  FILE *f = fopen(env("LOTA_SHADOW", "/etc/shadow"), "r"); if (!f) return 0;
  char line[1024]; int ok = 0;
  while (fgets(line, sizeof line, f)) {
    if (strncmp(line, "root:", 5)) continue;
    char *h = line + 5, *e = strchr(h, ':'); if (e) *e = 0;
    if (h[0] != '$') break;                 /* locked, empty or unusable: never accept */
    char *c = crypt(pw, h);
    ok = c && !strcmp(c, h);
    break;
  }
  fclose(f); return ok;
}

static uint32_t installed_version(void) {
  FILE *f = fopen(env("LOTA_VERSION_FILE", "/etc/lancap/ota-version"), "r"); unsigned v = 0;
  if (f) { if (fscanf(f, "%u", &v) != 1) v = 0; fclose(f); }
  return v;
}

static uint64_t dev_size(const char *path) {
  struct stat st; if (stat(path, &st)) return 0;
  if (S_ISBLK(st.st_mode)) { int fd = open(path, O_RDONLY); uint64_t n = 0; if (fd >= 0) { ioctl(fd, BLKGETSIZE64, &n); close(fd); } return n; }
  return st.st_size;
}

/* mount the ota partition (or use a directory in tests) */
static const char *mnt_dir(void) { return env("LOTA_MNT", "/run/lancap-ota"); }
static int mounted_here;
static void ota_mount(void) {
  mkdir(mnt_dir(), 0700);
  if (getenv("LOTA_NOMOUNT")) return;
  if (mount(env("LOTA_PART", OTA_PART_DEV), mnt_dir(), "ext4", MS_NOSUID | MS_NODEV | MS_NOEXEC, "") != 0) die_errno("mount ota partition (not formatted yet?)");
  mounted_here = 1;
}
static void ota_umount(void) { if (mounted_here) { sync(); umount(mnt_dir()); mounted_here = 0; } }
static void path_in(char *out, size_t n, const char *name) { snprintf(out, n, "%s/%s", mnt_dir(), name); }

static void cmd_status(void) {
  printf("installed %u\n", installed_version());
  long l = locked_for(); if (l) printf("locked %ld s\n", l);
  ota_mount();
  char p[256]; path_in(p, sizeof p, "PENDING");
  FILE *f = fopen(p, "r");
  if (f) { unsigned v = 0; if (fscanf(f, "%u", &v) == 1) printf("staged %u\n", v); fclose(f); } else printf("staged none\n");
  ota_umount();
}
static void cmd_cancel(void) {
  ota_mount();
  char p[256]; path_in(p, sizeof p, "PENDING"); unlink(p);
  path_in(p, sizeof p, "pending.img"); unlink(p);
  path_in(p, sizeof p, "pending.img.part"); unlink(p);
  ota_umount(); puts("OK cancelled");
}

static void cmd_stage(void) {
  long l = locked_for();
  if (l) { fprintf(stderr, "ERROR locked after wrong passwords, try again in %ld s\n", l); exit(2); }

  char pw[257]; size_t n = 0;
  for (;;) { char c; ssize_t r = read(0, &c, 1); if (r != 1) die("no password line"); if (c == '\n') break; if (n >= 256) die("password too long"); pw[n++] = c; }
  pw[n] = 0;
  if (!password_ok(pw)) {
    int fails; long last; lock_read(&fails, &last); lock_write(fails + 1, now_s());
    fprintf(stderr, "ERROR wrong password (%d of 5)\n", fails + 1); exit(3);
  }
  lock_write(0, 0);

  unsigned char hdr[LOTA_HDR];
  if (read_full(0, hdr, sizeof hdr)) die("short header");
  if (memcmp(hdr, LOTA_MAGIC, 8)) die("not a LANcap OTA package");
  uint32_t version = be32(hdr + 8), chunk = be32(hdr + 12);
  uint64_t bsz = be64(hdr + 16), rsz = be64(hdr + 24);
  if (chunk == 0 || chunk > (4u << 20)) die("bad chunk size");
  if (bsz == 0 || rsz == 0) die("empty image");
  if (version <= installed_version()) { fprintf(stderr, "ERROR version %u is not newer than installed %u\n", version, installed_version()); exit(4); }
  uint64_t bmax = dev_size(env("LOTA_BOOT", OTA_BOOT_DEV)), rmax = dev_size(env("LOTA_ROOT", OTA_ROOT_DEV));
  if (bmax && bsz > bmax) die("boot image larger than the boot partition");
  if (rmax && rsz > rmax) die("rootfs image larger than the rootfs partition");
  uint64_t total = bsz + rsz;

  unsigned char key[32];
  if (EVP_PBE_scrypt(pw, strlen(pw), hdr + 96, 16, 1u << 14, 8, 3, 40u << 20, key, 32) != 1) die("scrypt failed (memory? it needs 16 MB)");
  memset(pw, 0, sizeof pw);

  ota_mount();
  struct statvfs sv;
  if (statvfs(mnt_dir(), &sv) == 0 && (uint64_t)sv.f_bavail * sv.f_frsize < total + (8u << 20)) { ota_umount(); die("not enough space on the ota partition"); }
  char part[256], pend[256], mark[256], marktmp[256];
  path_in(part, sizeof part, "pending.img.part"); path_in(pend, sizeof pend, "pending.img");
  path_in(mark, sizeof mark, "PENDING"); path_in(marktmp, sizeof marktmp, "PENDING.tmp");
  unlink(mark); unlink(pend);                 /* a half-new stage must never look valid */
  int out = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (out < 0) die_errno("create staging file");

  unsigned char *ct = malloc(chunk + LOTA_TAG), *pt = malloc(chunk);
  if (!ct || !pt) die("out of memory");
  EVP_MD_CTX *hb = EVP_MD_CTX_new(), *hr = EVP_MD_CTX_new();
  EVP_DigestInit_ex(hb, EVP_sha256(), NULL); EVP_DigestInit_ex(hr, EVP_sha256(), NULL);

  uint64_t done = 0; uint32_t idx = 0; int final = 0;
  while (!final) {
    uint64_t left = total - done; uint32_t plen = left > chunk ? chunk : (uint32_t)left;
    final = (left <= chunk);
    int r = read_full(0, ct, plen + LOTA_TAG);
    if (r) { unlink(part); ota_umount(); die("package ends early (cut off)"); }
    unsigned char nonce[12] = {0}, aad[LOTA_HDR + 5]; put32(nonce + 8, idx);
    memcpy(aad, hdr, LOTA_HDR); put32(aad + LOTA_HDR, idx); aad[LOTA_HDR + 4] = final;
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new(); int len = 0, ok = 1;
    ok &= EVP_DecryptInit_ex(c, EVP_aes_256_gcm(), NULL, NULL, NULL);
    ok &= EVP_CIPHER_CTX_ctrl(c, CTRL_SET_IVLEN, 12, NULL);
    ok &= EVP_DecryptInit_ex(c, NULL, NULL, key, nonce);
    ok &= EVP_DecryptUpdate(c, NULL, &len, aad, sizeof aad);
    ok &= EVP_DecryptUpdate(c, pt, &len, ct, plen);
    ok &= EVP_CIPHER_CTX_ctrl(c, CTRL_SET_TAG, LOTA_TAG, ct + plen);
    ok &= EVP_DecryptFinal_ex(c, pt + len, &len);
    EVP_CIPHER_CTX_free(c);
    if (!ok) { unlink(part); ota_umount(); fprintf(stderr, "ERROR chunk %u failed authentication (wrong password or damaged package)\n", idx); exit(5); }
    /* feed the section hashes */
    uint64_t off = done, end = done + plen;
    if (off < bsz) { uint64_t e = end < bsz ? end : bsz; EVP_DigestUpdate(hb, pt, e - off); }
    if (end > bsz) { uint64_t s = off > bsz ? off : bsz; EVP_DigestUpdate(hr, pt + (s - off), end - s); }
    if (write_full(out, pt, plen)) { unlink(part); ota_umount(); die_errno("write staging file"); }
    done += plen; idx++;
  }
  { unsigned char extra; if (read(0, &extra, 1) != 0) { unlink(part); ota_umount(); die("extra bytes after the last chunk"); } }
  unsigned char hb_d[32], hr_d[32]; unsigned int dl;
  EVP_DigestFinal_ex(hb, hb_d, &dl); EVP_DigestFinal_ex(hr, hr_d, &dl);
  if (memcmp(hb_d, hdr + 32, 32) || memcmp(hr_d, hdr + 64, 32)) { unlink(part); ota_umount(); die("image checksum does not match the header"); }
  if (fsync(out) || close(out)) { unlink(part); ota_umount(); die_errno("flush staging file"); }
  if (rename(part, pend)) die_errno("rename staging file");

  char bh[65], rh[65]; hex(hb_d, 32, bh); hex(hr_d, 32, rh);
  FILE *m = fopen(marktmp, "w");
  if (!m) die_errno("write marker");
  fprintf(m, "%u\n%llu\n%llu\n%s\n%s\n", version, (unsigned long long)bsz, (unsigned long long)rsz, bh, rh);
  fflush(m); fsync(fileno(m)); fclose(m);
  if (rename(marktmp, mark)) die_errno("rename marker");
  ota_umount();
  printf("OK staged version %u (%llu bytes); reboot to apply\n", version, (unsigned long long)total);
}

int main(int argc, char **argv) {
  umask(077);
  if (argc < 2) die("usage: lancap-ota stage|status|cancel");
  if (!strcmp(argv[1], "stage")) cmd_stage();
  else if (!strcmp(argv[1], "status")) cmd_status();
  else if (!strcmp(argv[1], "cancel")) cmd_cancel();
  else die("usage: lancap-ota stage|status|cancel");
  return 0;
}
