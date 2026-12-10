/* lancap-relay: small helpers shared by every module (WALLPAD_PROXY.md) */
#include "util.h"
#include <sys/random.h>

void logm(const char *fmt, ...)
{
	va_list a;
	va_start(a, fmt);
	fputs("lancap-relay: ", stderr);
	vfprintf(stderr, fmt, a);
	fputc('\n', stderr);
	va_end(a);
}

double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

void notify(const char *msg)
{
	const char *p = getenv("NOTIFY_SOCKET");
	if (!p || (p[0] != '/' && p[0] != '@'))
		return;
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	size_t n = strlen(p);
	if (n >= sizeof a.sun_path)
		return;
	memcpy(a.sun_path, p, n);
	if (a.sun_path[0] == '@')
		a.sun_path[0] = 0;
	int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return;
	sendto(fd, msg, strlen(msg), MSG_NOSIGNAL, (struct sockaddr *)&a, offsetof(struct sockaddr_un, sun_path) + n);
	close(fd);
}

uint16_t csum16(const void *d, size_t n, uint32_t s)
{
	const unsigned char *p = d;
	for (; n > 1; n -= 2, p += 2)
		s += (uint32_t)(p[0] << 8 | p[1]);
	if (n)
		s += (uint32_t)(p[0] << 8);
	while (s >> 16)
		s = (s & 0xffff) + (s >> 16);
	return (uint16_t)~s;
}

void ip_str(uint32_t a, char *o) { inet_ntop(AF_INET, &a, o, 16); }

/* UDP payload of an untagged IPv4 frame (no fragment); NULL otherwise */
const unsigned char *udp_of(const unsigned char *f, size_t len, size_t *ihl, size_t *pn)
{
	if (len < 14 + 28 || f[12] != 0x08 || f[13] != 0x00)
		return NULL;
	const unsigned char *ip = f + 14;
	size_t h = (size_t)(ip[0] & 15) * 4, tot = (size_t)(ip[2] << 8 | ip[3]);
	if ((ip[0] >> 4) != 4 || ip[9] != 17 || h < 20 || tot > len - 14 || tot < h + 8 || (ip[6] & 0x3f) || ip[7])
		return NULL;
	size_t ul = (size_t)(ip[h + 4] << 8 | ip[h + 5]);
	if (ul < 8 || ul > tot - h)
		return NULL;
	*ihl = h;
	*pn = ul - 8;
	return ip + h + 8;
}

static int hexval(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* exactly two hex digits per byte (sscanf "%2x" also took a sign, spaces and a lone digit: "-1", " 1", "0g") */
size_t unhex(const char *h, unsigned char *o, size_t max)
{
	size_t n = 0;
	if (!strcmp(h, "-"))
		return 0;
	while (h[0]) {
		int a = hexval(h[0]), b = a < 0 ? -1 : hexval(h[1]);
		if (b < 0 || n >= max)
			return (size_t)-1;
		o[n++] = (unsigned char)(a << 4 | b);
		h += 2;
	}
	return n;
}

/* "<path>.tmp" into out; -1 (logged) when it does not fit: a cut name would be written and renamed in its place */
int tmp_path(char *out, size_t max, const char *path, const char *what)
{
	int k = snprintf(out, max, "%s.tmp", path);
	if (k < 0 || (size_t)k >= max) {
		logm("%s: the path %s is too long (%zu bytes at most): not written", what, path, max - 5);
		return -1;
	}
	return 0;
}

/* an initial sequence number of our own: one system call (no file opened per connection) */
uint32_t rand_iss(void)
{
	uint32_t v;
	if (getrandom(&v, sizeof v, GRND_NONBLOCK) == (ssize_t)sizeof v)
		return v;
	return (uint32_t)rand() * 2654435761u ^ (uint32_t)(now() * 1e6);
}

void parse_list(const char *s, int *out, int *n_out)
{
	int n = 0;
	while (s && *s && n < 8) {
		char *e;
		long v = strtol(s, &e, 10);
		if (e == s) {
			s++;
			continue;
		}
		if (v > 0 && v < 65536)
			out[n++] = (int)v;
		s = e;
	}
	*n_out = n;
}
