/* lancap-ctl (C port of rootfs/overlay/usr/local/sbin/lancap-ctl): ask the running lancap-events about its state.
 *   lancap-ctl            status        lancap-ctl get TOPIC        lancap-ctl watch [N]
 *   lancap-ctl wifi       the Wi-Fi setup network state; wifi setup S | wifi sta: runs lancap-wifi */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static void fail(int code, const char *fmt, const char *a, const char *b)
{
	fprintf(stderr, fmt, a, b);
	exit(code ? code : 255);
}

static void ask(const char *cmd)
{
	const char *e = getenv("LANCAP_CTL_SOCKET");
	const char *path = e && *e ? e : "/run/lancap-events.sock";
	struct sockaddr_un a;
	int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	memset(&a, 0, sizeof a);
	a.sun_family = AF_UNIX;
	snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
	if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof a) < 0) {
		int er = errno;
		fail(er, "lancap-ctl: cannot reach lancap-events at %s (%s): is it running (systemctl status lancap-events)?\n", path,
		     strerror(er));
	}
	char line[256];
	int n = snprintf(line, sizeof line, "%s\n", cmd);
	if (write(s, line, (size_t)n) < 0) {
		/* the answer (or nothing) tells */
	}
	char b[4096];
	ssize_t k;
	while ((k = read(s, b, sizeof b)) > 0 || (k < 0 && errno == EINTR))
		if (k > 0)
			fwrite(b, 1, (size_t)k, stdout);
	close(s);
	fflush(stdout);
}

static int all_digits(const char *s, size_t lo, size_t hi)   /* ^\d{lo,hi}$ (Perl $: a final newline allowed) */
{
	size_t n = strlen(s);
	if (n && s[n - 1] == '\n')
		n--;
	if (n < lo || n > hi)
		return 0;
	for (size_t i = 0; i < n; i++)
		if (s[i] < '0' || s[i] > '9')
			return 0;
	return 1;
}

static void now_text(time_t t, char *out, size_t n)   /* Perl's scalar localtime */
{
	struct tm tm;
	static const char *wd[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
	static const char *mo[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
	localtime_r(&t, &tm);
	snprintf(out, n, "%s %s %2d %02d:%02d:%02d %d", wd[tm.tm_wday], mo[tm.tm_mon], tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
		 tm.tm_year + 1900);
}

static int hexv(int c) { return c <= '9' ? c - '0' : c - 'a' + 10; }

int main(int argc, char **argv)
{
	const char *cmd = argc > 1 ? argv[1] : "status";
	if (!strcmp(cmd, "get")) {
		if (argc < 3 || !argv[2][0] || !strcmp(argv[2], "0"))
			fail(0, "usage: lancap-ctl get TOPIC (elev, call, wallpad, link)\n%s%s", "", "");
		char c[200];
		snprintf(c, sizeof c, "get %s", argv[2]);
		ask(c);
	} else if (!strcmp(cmd, "watch")) {
		long n = 2;
		if (argc > 2 && all_digits(argv[2], 1, 18) && atol(argv[2]) >= 1)
			n = atol(argv[2]);
		for (;;) {
			char t[64];
			now_text(time(NULL), t, sizeof t);
			printf("\033[H\033[2J%s\n", t);
			fflush(stdout);
			ask("status");
			sleep((unsigned)n);
		}
	} else if (!strcmp(cmd, "wifi")) {
		const char *sub = argc > 2 ? argv[2] : "";
		if (!sub[0]) {
			const char *r = getenv("LANCAP_WIFI_RUN");
			char st[512];
			snprintf(st, sizeof st, "%s/lancap-wifi.state", r && *r ? r : "/run");
			FILE *f = fopen(st, "re");
			if (!f)
				fail(errno, "lancap-ctl: %s missing: is lancap-wifi running (systemctl status lancap-wifi)?\n%s", st, "");
			char *l = NULL;
			size_t cap = 0;
			ssize_t ln;
			while ((ln = getline(&l, &cap, f)) >= 0) {
				if (ln && l[ln - 1] == '\n')
					l[--ln] = 0;
				size_t hl = 0;
				if (!strncmp(l, "SSID=", 5)) {
					const char *h = l + 5;
					while ((h[hl] >= '0' && h[hl] <= '9') || (h[hl] >= 'a' && h[hl] <= 'f'))
						hl++;
					if (!h[hl]) {   /* ^SSID=([0-9a-f]*)$: pack('H*') (an odd last digit is a high nibble) */
						fputs("SSID=", stdout);
						for (size_t i = 0; i < hl; i += 2)
							putchar(hexv(h[i]) << 4 | (i + 1 < hl ? hexv(h[i + 1]) : 0));
						putchar('\n');
						continue;
					}
				}
				if (!strncmp(l, "AT=", 3) && all_digits(l + 3, 1, 18)) {
					char t[64];
					now_text((time_t)atoll(l + 3), t, sizeof t);
					printf("AT=%s\n", t);
					continue;
				}
				printf("%s\n", l);
			}
			free(l);
			fclose(f);
		} else if ((!strcmp(sub, "setup") && argc > 3 && all_digits(argv[3], 1, 4)) || !strcmp(sub, "sta")) {
			char **av = calloc((size_t)argc, sizeof *av);
			if (!av)
				return 255;
			av[0] = "/usr/local/sbin/lancap-wifi";
			for (int i = 2; i < argc; i++)
				av[i - 1] = argv[i];
			execv(av[0], av);
			fail(errno, "lancap-ctl: lancap-wifi: %s\n%s", strerror(errno), "");
		} else {
			fail(0, "usage: lancap-ctl wifi [setup SECONDS | sta]\n%s%s", "", "");
		}
	} else if (!strcmp(cmd, "status")) {
		ask("status");
	} else {
		fail(0, "usage: lancap-ctl [status | get TOPIC | watch [seconds] | wifi [setup SECONDS | sta]]\n%s%s", "", "");
	}
	return 0;
}
