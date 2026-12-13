/* config.c: see config.h. */
#include "config.h"
#include "text.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void kv_set(struct kvlist *l, const char *k, size_t kn, const char *v, size_t vn)
{
	for (size_t i = 0; i < l->n; i++)
		if (strlen(l->v[i].k) == kn && memcmp(l->v[i].k, k, kn) == 0) {
			free(l->v[i].v);
			l->v[i].v = xmemdup(v, vn);
			return;
		}
	l->v = xrealloc(l->v, (l->n + 1) * sizeof *l->v);
	l->v[l->n].k = xmemdup(k, kn);
	l->v[l->n].v = xmemdup(v, vn);
	l->n++;
}

const char *kv_get(const struct kvlist *l, const char *k)
{
	for (size_t i = 0; i < l->n; i++)
		if (strcmp(l->v[i].k, k) == 0)
			return l->v[i].v;
	return NULL;
}

void kv_free(struct kvlist *l)
{
	for (size_t i = 0; i < l->n; i++) {
		free(l->v[i].k);
		free(l->v[i].v);
	}
	free(l->v);
	l->v = NULL;
	l->n = 0;
}

/* /^\s*SETUP_PSK=(.*?)\s*$/, then s/^"(.*)"$/$1/ */
static int line_psk(const char *s, size_t n, struct kvlist *m)
{
	size_t i = 0;
	while (i < n && is_space((unsigned char)s[i]))
		i++;
	if (n - i < 10 || memcmp(s + i, "SETUP_PSK=", 10) != 0)
		return 0;
	i += 10;
	size_t e = n;
	while (e > i && is_space((unsigned char)s[e - 1]))
		e--;
	if (e - i >= 2 && s[i] == '"' && s[e - 1] == '"') {
		i++;
		e--;
	}
	kv_set(m, "SETUP_PSK", 9, s + i, e - i);
	return 1;
}

/* /^\s*([A-Z_]+)=("?)([^"#\s]*)\2/ */
static void line_kv(const char *s, size_t n, struct kvlist *m)
{
	size_t i = 0;
	while (i < n && is_space((unsigned char)s[i]))
		i++;
	size_t k = i;
	while (i < n && ((s[i] >= 'A' && s[i] <= 'Z') || s[i] == '_'))
		i++;
	if (i == k || i >= n || s[i] != '=')
		return;
	size_t kn = i - k, v = ++i;
	int q = i < n && s[i] == '"';
	if (q)
		v = ++i;
	while (i < n && s[i] != '"' && s[i] != '#' && !is_space((unsigned char)s[i]))
		i++;
	if (q && !(i < n && s[i] == '"'))
		i = v;   /* no closing quote: the pattern matches with no quote and an empty value */
	kv_set(m, s + k, kn, s + v, i - v);
}

void cfg_parse_text(const char *text, size_t len, struct kvlist *m)
{
	size_t pos = 0, ln;
	const char *l;
	while (next_line(text, len, &pos, &l, &ln))
		if (!line_psk(l, ln, m))
			line_kv(l, ln, m);
}

long long cfg_num(const struct kvlist *m, const char *k, long long def, long long min)
{
	const char *v = kv_get(m, k);
	if (!v || !*v)
		return def;
	long long x = 0;
	for (const char *p = v; *p; p++) {
		if (*p < '0' || *p > '9')
			return def;
		if (x < 1000000000000LL)   /* saturates: far beyond any sensible number of seconds */
			x = x * 10 + (*p - '0');
	}
	return x >= min ? x : def;
}

static void read_file(const char *path, struct kvlist *m)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	struct buf b = { 0 };
	char tmp[4096];
	ssize_t r;
	while ((r = read(fd, tmp, sizeof tmp)) > 0)
		buf_add(&b, tmp, (size_t)r);
	close(fd);
	cfg_parse_text(buf_str(&b), b.len, m);
	buf_free(&b);
}

static const char *env_or(const char *name, const char *def, int empty_is_unset)
{
	const char *v = getenv(name);
	return v && (!empty_is_unset || *v) ? v : def;   /* Perl: "||" for the files, "//" for the others */
}

static char *dup_or(const struct kvlist *m, const char *k, const char *def)
{
	const char *v = kv_get(m, k);
	return xstrdup(v ? v : def);
}

static char *join2(const char *a, const char *b)
{
	struct buf x = { 0 };
	buf_adds(&x, a);
	buf_adds(&x, b);
	return x.p;
}

void cfg_load(struct cfg *c)
{
	struct kvlist m = { 0 };
	const char *f = getenv("LANCAP_WIFI_FAST");
	c->fast = f && strcmp(f, "1") == 0;
	read_file(env_or("LANCAP_CONF", "/etc/lancap/lancap.conf", 1), &m);
	read_file(env_or("LANCAP_LOCAL_CONF", "/var/lib/lancap/local.conf", 1), &m);
	read_file(env_or("LANCAP_PANEL_CONF", "/etc/lancap/panel.conf", 1), &m);
	c->wlan_if = dup_or(&m, "WLAN_IF", "wlan0");
	c->setup_ssid = dup_or(&m, "SETUP_SSID", "lancap-wifi-setup");
	c->setup_psk = dup_or(&m, "SETUP_PSK", "");
	c->setup_net = cfg_num(&m, "SETUP_NET", 1, 0) != 0;
	long long one = 1;
	c->after = cfg_num(&m, "SETUP_AFTER", 180, c->fast ? one : 30);
	c->ap_sec = cfg_num(&m, "SETUP_AP_SEC", 300, c->fast ? one : 60);
	c->sta_try = cfg_num(&m, "STA_TRY", 60, c->fast ? one : 20);
	c->freq = cfg_num(&m, "SETUP_FREQ", 2437, c->fast ? one : 2412);
	c->ap_max = c->fast ? 20 : 900;
	c->wifi_file = dup_or(&m, "WIFI_FILE", "/var/lib/lancap/wifi.conf");
	c->run_dir = xstrdup(env_or("LANCAP_WIFI_RUN", "/run", 0));
	c->cmd_file = join2(c->run_dir, "/lancap-wifi.cmd");
	c->new_file = join2(c->run_dir, "/lancap-wifi.new");
	c->state_file = join2(c->run_dir, "/lancap-wifi.state");
	c->wpa_cli = xstrdup(env_or("LANCAP_WPA_CLI", "wpa_cli", 0));
	c->ctrl = dup_or(&m, "WPA_CTRL", "/run/wpa_supplicant");
	kv_free(&m);
}

void cfg_free(struct cfg *c)
{
	char **s[] = { &c->wlan_if, &c->setup_ssid, &c->setup_psk, &c->wifi_file, &c->ctrl, &c->wpa_cli, &c->run_dir,
		&c->cmd_file, &c->new_file, &c->state_file };
	for (size_t i = 0; i < sizeof s / sizeof *s; i++) {
		free(*s[i]);
		*s[i] = NULL;
	}
}
