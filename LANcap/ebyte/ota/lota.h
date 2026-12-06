/* LANcap OTA package format "LOTA0001" (see ../OTA.md).
 *
 *   header (128 bytes, big endian)
 *     0   magic "LOTA0001"
 *     8   u32 version            monotonic image version
 *     12  u32 chunk_size         plain bytes per chunk (1 MiB)
 *     16  u64 boot_size          boot.img  (kernel, written to the boot partition)
 *     24  u64 rootfs_size        rootfs.ext4 (written to the rootfs partition)
 *     32  sha256 of boot.img
 *     64  sha256 of rootfs.ext4
 *     96  salt[16]               scrypt salt
 *     112 zero[16]
 *   then plain = boot.img || rootfs.ext4, cut into chunks; chunk i is
 *     AES-256-GCM(key, nonce = 8 zero bytes || i as u32 BE,
 *                 aad = header || i as u32 BE || final flag (1 byte)) -> ciphertext || tag(16)
 *   key = scrypt(password, salt, N=2^14, r=8, p=3, 32 bytes). 16 MB: the board has 97 MB of RAM, about 30 MB free
 *   (N=2^15 needed 33 MB and was killed by the OOM killer on the board, 2026-12-06).
 *   The last chunk carries final=1; a stream that ends before a verified final chunk, or has
 *   bytes after it, is rejected.
 *
 * Staged on the "ota" partition (ext4) as pending.img (= boot.img || rootfs.ext4, plain,
 * already verified) plus the text file PENDING:
 *   version\nboot_size\nrootfs_size\nboot_sha256_hex\nrootfs_sha256_hex\n
 * The initramfs /init (ota-init) flashes it before the root file system is mounted.
 */
#ifndef LOTA_H
#define LOTA_H
#include <stdint.h>

#define LOTA_MAGIC "LOTA0001"
#define LOTA_HDR 128
#define LOTA_TAG 16
#define LOTA_CHUNK (1u << 20)

#define OTA_BOOT_DEV "/dev/mmcblk0p2"
#define OTA_ROOT_DEV "/dev/mmcblk0p3"
#define OTA_PART_DEV "/dev/mmcblk0p5"   /* p4 is the persistent config partition */

static inline uint32_t be32(const unsigned char *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static inline uint64_t be64(const unsigned char *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
static inline void put32(unsigned char *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
#endif
