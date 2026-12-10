/* lancap-relay: small helpers shared by every module (log, clock, checksums, hex, numbers) */
#ifndef LANCAP_RELAY_UTIL_H
#define LANCAP_RELAY_UTIL_H
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

void logm(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   /* "lancap-relay: ..." on stderr */
double now(void);                       /* monotonic seconds */
void notify(const char *msg);           /* systemd (NOTIFY_SOCKET) */
uint16_t csum16(const void *d, size_t n, uint32_t s);
static inline int seq_lt(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static inline int seq_le(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }
void ip_str(uint32_t a, char *o);       /* o: 16 bytes */
/* UDP payload of an untagged IPv4 frame (no fragment); NULL otherwise */
const unsigned char *udp_of(const unsigned char *f, size_t len, size_t *ihl, size_t *pn);
size_t unhex(const char *h, unsigned char *o, size_t max);   /* "-": 0 bytes; (size_t)-1: not hex or too long */
int tmp_path(char *out, size_t max, const char *path, const char *what);   /* "<path>.tmp"; -1 (logged): too long */
typedef void (*status_fn)(const char *line);   /* one line of the relay's status (ctl STATUS) */
uint32_t rand_iss(void);
void parse_list(const char *s, int *out, int *n_out);       /* up to 8 port numbers */

#endif
