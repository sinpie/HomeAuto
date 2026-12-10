/* wpa_parse.c: see wpa_parse.h. */
#include "wpa_parse.h"

#include <stdlib.h>
#include <string.h>

void netlist_push(struct netlist *nl, const struct net *n)
{
	nl->v = xrealloc(nl->v, (nl->n + 1) * sizeof *nl->v);
	struct net *d = &nl->v[nl->n++];
	d->id = xstrdup(n->id);
	d->ssid = xmemdup(n->ssid, n->ssid_len);
	d->ssid_len = n->ssid_len;
	d->flags = xstrdup(n->flags);
}

void netlist_free(struct netlist *nl)
{
	for (size_t i = 0; i < nl->n; i++) {
		free(nl->v[i].id);
		free(nl->v[i].ssid);
		free(nl->v[i].flags);
	}
	free(nl->v);
	nl->v = NULL;
	nl->n = 0;
}

static int net_line(const char *s, size_t n, struct netlist *nl)
{
	size_t i = 0;
	while (i < n && s[i] >= '0' && s[i] <= '9')
		i++;
	if (i == 0 || i >= n || s[i] != '\t')
		return 0;
	size_t idn = i++, ss = i;
	while (i < n && s[i] != '\t')
		i++;
	if (i >= n)
		return 0;
	size_t sn = i - ss;
	i++;
	while (i < n && s[i] != '\t')   /* bssid */
		i++;
	if (i < n)
		i++;
	char *id = xmemdup(s, idn), *ssid = xmemdup(s + ss, sn), *flags = xmemdup(s + i, n - i);
	struct net x = { id, ssid, flags, sn };
	netlist_push(nl, &x);
	free(id);
	free(ssid);
	free(flags);
	return 1;
}

void netlist_parse(const char *out, size_t len, struct netlist *nl)
{
	size_t pos = 0, ln;
	const char *l;
	while (next_line(out, len, &pos, &l, &ln))
		net_line(l, ln, nl);
}

void status_parse(const char *out, size_t len, struct kvlist *kl)
{
	size_t pos = 0, ln;
	const char *l;
	while (next_line(out, len, &pos, &l, &ln)) {
		size_t i = 0;
		while (i < ln && is_word((unsigned char)l[i]))
			i++;
		if (i > 0 && i < ln && l[i] == '=')
			kv_set(kl, l, i, l + i + 1, ln - i - 1);
	}
}

void wpa_unescape(const char *s, size_t n, struct buf *out)
{
	buf_clear(out);
	buf_add(out, "", 0);
	for (size_t i = 0; i < n; i++) {
		if (s[i] != '\\' || i + 1 >= n) {
			buf_addc(out, s[i]);
			continue;
		}
		char c = s[i + 1];
		if (c == 'x' && i + 3 < n && is_hex((unsigned char)s[i + 2]) && is_hex((unsigned char)s[i + 3])) {
			struct buf h = { 0 };
			hex_decode(s + i + 2, 2, &h);
			buf_addc(out, h.p[0]);
			buf_free(&h);
			i += 3;
			continue;
		}
		const char *from = "nrte\\\"", *to = "\n\r\t\033\\\"";
		const char *f = c ? strchr(from, c) : NULL;
		if (f) {
			buf_addc(out, to[f - from]);
			i++;
		} else
			buf_addc(out, '\\');
	}
}

int out_ok(const char *out, size_t len)
{
	return len >= 2 && out[0] == 'O' && out[1] == 'K';
}

static int rest_space(const char *s, size_t len, size_t i)
{
	while (i < len && is_space((unsigned char)s[i]))
		i++;
	return i == len;   /* \s*$: whitespace eats a final "\n" too */
}

int parse_net_id(const char *out, size_t len, char **id)
{
	size_t i = 0;
	while (i < len && out[i] >= '0' && out[i] <= '9')
		i++;
	if (i == 0 || !rest_space(out, len, i))
		return 0;
	*id = xmemdup(out, i);
	return 1;
}

int is_pad_tag(const char *out, size_t len)
{
	static const char tag[] = "\"lancap_pad\"";
	size_t t = sizeof tag - 1;
	return len >= t && memcmp(out, tag, t) == 0 && rest_space(out, len, t);
}

int scan_has_ssid(const char *out, size_t len, const char *ssid, size_t ssid_len)
{
	size_t pos = 0, ln;
	const char *l;
	while (next_line(out, len, &pos, &l, &ln)) {
		size_t nf = 0, f4 = 0, f4n = 0, last_nonempty = 0, start = 0;
		for (size_t i = 0; i <= ln; i++) {
			if (i < ln && l[i] != '\t')
				continue;
			if (nf == 4) {
				f4 = start;
				f4n = i - start;
			}
			nf++;
			if (i > start)
				last_nonempty = nf;   /* split drops trailing empty fields */
			start = i + 1;
		}
		if (last_nonempty >= 5 && bytes_eq(l + f4, f4n, ssid, ssid_len))
			return 1;
	}
	return 0;
}
