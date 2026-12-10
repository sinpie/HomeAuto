/* profile.c: see profile.h. Never logs the name or the password. */
#include "profile.h"
#include "clock.h"
#include "log.h"
#include "wpa.h"

#include <ctype.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PAD_TAG "\"lancap_pad\""

static int run_of(const char *p, size_t n, int (*ok)(unsigned char))
{
	size_t i = 0;
	while (i < n && ok((unsigned char)p[i]))
		i++;
	return (int)i;
}

static int printable(unsigned char c)
{
	return c >= 0x20 && c <= 0x7e;
}

static int hexc(unsigned char c)
{
	return is_hex(c);
}

int psk_printable(const char *p, size_t n)
{
	size_t k = (size_t)run_of(p, n, printable);   /* "\n" is not printable: k stops before it */
	return k >= 8 && k <= 63 && at_eol(p, n, k);
}

int psk_hex64(const char *p, size_t n)
{
	size_t k = (size_t)run_of(p, n, hexc);
	return k >= 64 && at_eol(p, n, 64);
}

/* one line (with its "\n"): /^(SSID|PSK)=([0-9a-f]*)\s*$/ */
static void profile_line(const char *l, size_t n, struct buf *ssid, int *has_s, struct buf *psk, int *has_p)
{
	size_t k;
	if (n >= 5 && memcmp(l, "SSID=", 5) == 0)
		k = 5;
	else if (n >= 4 && memcmp(l, "PSK=", 4) == 0)
		k = 4;
	else
		return;
	size_t i = k;
	while (i < n && ((l[i] >= '0' && l[i] <= '9') || (l[i] >= 'a' && l[i] <= 'f')))
		i++;
	for (size_t j = i; j < n; j++)
		if (!is_space((unsigned char)l[j]))
			return;
	struct buf *b = k == 5 ? ssid : psk;
	buf_clear(b);
	buf_add(b, l + k, i - k);
	*(k == 5 ? has_s : has_p) = 1;
}

int profile_parse(const char *text, size_t len, struct buf *ssid_hex, struct buf *psk)
{
	struct buf s = { 0 }, p = { 0 };
	int has_s = 0, has_p = 0, ok = 0;
	for (size_t pos = 0; pos < len;) {
		const char *nl = memchr(text + pos, '\n', len - pos);
		size_t end = nl ? (size_t)(nl - text) + 1 : len;
		profile_line(text + pos, end - pos, &s, &has_s, &p, &has_p);
		pos = end;
	}
	if (has_s && has_p && s.len >= 2 && s.len <= 64 && !(s.len % 2) && p.len >= 16 && p.len <= 128 && !(p.len % 2)) {
		hex_decode(p.p, p.len, psk);
		if (psk_printable(psk->p, psk->len) || psk_hex64(psk->p, psk->len)) {
			buf_clear(ssid_hex);
			buf_add(ssid_hex, s.p, s.len);
			ok = 1;
		}
	}
	buf_free(&s);
	buf_free(&p);
	return ok;
}

int profile_read(const char *path, struct buf *ssid_hex, struct buf *psk)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	struct buf b = { 0 };
	char tmp[1024];
	ssize_t r;
	while ((r = read(fd, tmp, sizeof tmp)) > 0)
		buf_add(&b, tmp, (size_t)r);
	close(fd);
	int ok = profile_parse(buf_str(&b), b.len, ssid_hex, psk);
	buf_free(&b);
	return ok;
}

int pad_profile_add(struct wifi *w, const char *ssid_hex, const struct buf *psk)
{
	const struct cfg *c = &w->c;
	struct netlist have = { 0 };
	struct buf out = { 0 }, arg = { 0 };
	char *id = NULL;
	wpa_pad_ids(c, &have);
	for (size_t i = 0; i < have.n; i++)
		WPA(c, "remove_network", have.v[i].id);
	netlist_free(&have);
	wifi_set_pad_id(w, NULL);
	WPA_OUT(c, &out, "add_network");
	int ok = parse_net_id(buf_str(&out), out.len, &id);
	buf_free(&out);
	if (!ok) {
		logmsg("add_network failed");
		return 0;
	}
	if (psk_hex64(psk->p, psk->len)) {
		for (size_t i = 0; i < psk->len; i++)
			buf_addc(&arg, (char)tolower((unsigned char)psk->p[i]));
	} else {
		buf_addc(&arg, '"');
		buf_add(&arg, psk->p, psk->len);
		buf_addc(&arg, '"');
	}
	int r;
	if (!(WPA_OK(c, "set_network", id, "ssid", ssid_hex) && WPA_OK(c, "set_network", id, "psk", buf_str(&arg))
		&& WPA_OK(c, "set_network", id, "key_mgmt", "WPA-PSK") && WPA_OK(c, "set_network", id, "scan_ssid", "1")
		&& WPA_OK(c, "set_network", id, "priority", "10") && WPA_OK(c, "set_network", id, "id_str", PAD_TAG))) {
		WPA(c, "remove_network", id);
		logmsg("pad profile not accepted by wpa_supplicant");
		r = 0;
	} else {
		WPA(c, "enable_network", id);
		wifi_set_pad_id(w, id);
		logmsg("pad profile added (%zu-byte name)", strlen(ssid_hex) / 2);
		r = 1;
	}
	free(id);
	memset(arg.p, 0, arg.len);
	buf_free(&arg);
	return r;
}

void pad_ensure(struct wifi *w)
{
	struct buf s = { 0 }, p = { 0 };
	w->pad_at = clock_now();
	if (profile_read(w->c.wifi_file, &s, &p)) {
		struct netlist have = { 0 };
		wpa_pad_ids(&w->c, &have);
		if (have.n == 1)
			wifi_set_pad_id(w, have.v[0].id);
		else {
			if (w->wpa_ok == 1 || have.n)
				logmsg(have.n ? "more than one pad profile: replaced" : "saved pad profile not in wpa_supplicant: added");
			pad_profile_add(w, buf_str(&s), &p);
		}
		netlist_free(&have);
	}
	buf_free(&s);
	if (p.p)
		memset(p.p, 0, p.len);
	buf_free(&p);
}
