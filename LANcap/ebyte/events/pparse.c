/* Parsers for the complex server's pages (see pparse.h). The pages are EUC-KR; every marker below is ASCII or the
 * EUC-KR bytes of the word named next to it. */
#include "pparse.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define K_USE "\xbb\xe7\xbf\xeb\xb7\xae"   /* 사용량 */
#define K_METER "\xb0\xcb\xc4\xa7\xb7\xae" /* 검침량 */
#define K_YEAR "\xb3\xe2"                  /* 년 */
#define K_MONTH "\xbf\xf9"                 /* 월 */

static const unsigned char *memfind(const unsigned char *h, size_t hn, const char *n)
{
	size_t nl = strlen(n);
	if (nl > hn)
		return NULL;
	for (size_t i = 0; i + nl <= hn; i++)
		if (h[i] == (unsigned char)n[0] && !memcmp(h + i, n, nl))
			return h + i;
	return NULL;
}

static const unsigned char *memfind_ci(const unsigned char *h, size_t hn, const char *n)   /* ASCII, case ignored */
{
	size_t nl = strlen(n);
	if (nl > hn)
		return NULL;
	for (size_t i = 0; i + nl <= hn; i++)
		if (tolower(h[i]) == tolower((unsigned char)n[0]) && !strncasecmp((const char *)h + i, n, nl))
			return h + i;
	return NULL;
}

int is_number(const char *s)
{
	if (*s == '-')
		s++;
	if (!isdigit((unsigned char)*s))
		return 0;
	while (isdigit((unsigned char)*s))
		s++;
	if (*s == '.') {
		s++;
		if (!isdigit((unsigned char)*s))
			return 0;
		while (isdigit((unsigned char)*s))
			s++;
	}
	return !*s;
}

/* ---------------------------------------------------------------- HTTP */
void http_resp_free(struct http_resp *r)
{
	buf_free(&r->body);
}

static long hex_num(const unsigned char *p, size_t n, size_t *used)
{
	long v = 0;
	size_t i = 0;
	while (i < n && isxdigit(p[i]) && i < 7) {
		v = v * 16 + (isdigit(p[i]) ? p[i] - '0' : (tolower(p[i]) - 'a' + 10));
		i++;
	}
	*used = i;
	return i ? v : -1;
}

int http_parse(const unsigned char *raw, size_t n, int eof, struct http_resp *r)
{
	if (n > HTTP_MAX)
		return -1;
	const unsigned char *he = memfind(raw, n, "\r\n\r\n");
	size_t hl = he ? (size_t)(he - raw) + 4 : 0;
	if (!he) {
		if (n > 16384 || eof)
			return -1;
		return 0;
	}
	if (n < 12 || memcmp(raw, "HTTP/1.", 7) || raw[8] != ' ' || !isdigit(raw[9]) || !isdigit(raw[10]) || !isdigit(raw[11]))
		return -1;
	r->status = (raw[9] - '0') * 100 + (raw[10] - '0') * 10 + (raw[11] - '0');
	r->cookie[0] = 0;
	long clen = -1;
	int chunked = 0;
	/* headers */
	const unsigned char *p = memfind(raw, hl, "\r\n") + 2;
	while (p < raw + hl - 2) {
		const unsigned char *e = memfind(p, (size_t)(raw + hl - p), "\r\n");
		if (!e)
			break;
		size_t ll = (size_t)(e - p);
		char line[512];
		snprintf(line, sizeof line, "%.*s", (int)(ll < sizeof line - 1 ? ll : sizeof line - 1), (const char *)p);
		if (!strncasecmp(line, "Content-Length:", 15)) {
			char *x = line + 15;
			while (*x == ' ')
				x++;
			if (!isdigit((unsigned char)*x))
				return -1;
			clen = strtol(x, NULL, 10);
			if (clen < 0 || clen > HTTP_MAX)
				return -1;
		} else if (!strncasecmp(line, "Transfer-Encoding:", 18) && strcasestr(line + 18, "chunked")) {
			chunked = 1;
		} else if (!strncasecmp(line, "Set-Cookie:", 11)) {
			char *c = strstr(line, "JSESSIONID=");
			if (c) {
				c += 11;
				size_t k = 0;
				while (c[k] && (isalnum((unsigned char)c[k]) || c[k] == '.' || c[k] == '-' || c[k] == '_') && k < sizeof r->cookie - 1)
					k++;
				snprintf(r->cookie, sizeof r->cookie, "%.*s", (int)k, c);
			}
		}
		p = e + 2;
	}
	buf_clear(&r->body);
	const unsigned char *b = raw + hl;
	size_t bn = n - hl;
	if (chunked) {
		size_t i = 0;
		for (;;) {
			size_t used;
			long cl = hex_num(b + i, bn - i, &used);
			if (cl < 0)
				return bn - i < 10 && !eof ? 0 : -1;
			const unsigned char *le = memfind(b + i + used, bn - i - used, "\r\n");   /* chunk extensions skipped */
			if (!le)
				return eof ? -1 : 0;
			size_t ds = (size_t)(le - b) + 2;
			if (cl == 0) {   /* the last chunk; trailers (none expected) end with an empty line */
				if (bn - ds >= 2 && !memcmp(b + ds, "\r\n", 2))
					return 1;
				const unsigned char *te = memfind(b + ds, bn - ds, "\r\n\r\n");
				if (te)
					return 1;
				return eof ? 1 : 0;   /* the connection closed after "0\r\n": take what came */
			}
			if (r->body.len + (size_t)cl > HTTP_MAX)
				return -1;
			if (bn < ds + (size_t)cl + 2)
				return eof ? -1 : 0;
			if (memcmp(b + ds + cl, "\r\n", 2))
				return -1;
			buf_add(&r->body, b + ds, (size_t)cl);
			i = ds + (size_t)cl + 2;
		}
	}
	if (clen >= 0) {
		if (bn < (size_t)clen)
			return eof ? -1 : 0;
		buf_add(&r->body, b, (size_t)clen);
		return 1;
	}
	if (!eof)
		return 0;
	buf_add(&r->body, b, bn);
	return 1;
}

/* ---------------------------------------------------------------- HTML text */
static size_t skip_block(const unsigned char *h, size_t n, size_t i, const char *open, const char *close)
{
	size_t ol = strlen(open);
	if (i + ol <= n && !strncasecmp((const char *)h + i, open, ol) && (i + ol == n || !isalnum(h[i + ol]))) {
		const unsigned char *e = memfind_ci(h + i, n - i, close);
		return e ? (size_t)(e - h) + strlen(close) : n;
	}
	return i;
}

void html_text(const unsigned char *h, size_t n, struct buf *out)
{
	size_t i = 0;
	int sp = 1;
#define PUT_SP()                                                                                                           \
	do {                                                                                                               \
		if (!sp)                                                                                                   \
			buf_addc(out, ' ');                                                                                \
		sp = 1;                                                                                                    \
	} while (0)
	while (i < n) {
		unsigned char c = h[i];
		if (c == '<') {
			size_t j = skip_block(h, n, i, "<script", "</script>");
			if (j == i)
				j = skip_block(h, n, i, "<style", "</style>");
			if (j == i && i + 4 <= n && !memcmp(h + i, "<!--", 4)) {
				const unsigned char *e = memfind(h + i, n - i, "-->");
				j = e ? (size_t)(e - h) + 3 : n;
			}
			if (j == i) {
				const unsigned char *e = memchr(h + i, '>', n - i);
				j = e ? (size_t)(e - h) + 1 : n;
			}
			PUT_SP();
			i = j;
			continue;
		}
		if (c == '&') {
			static const struct {
				const char *e;
				char c;
			} ents[] = { { "&nbsp;", ' ' }, { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&#39;", '\'' } };
			size_t k;
			for (k = 0; k < sizeof ents / sizeof ents[0]; k++) {
				size_t el = strlen(ents[k].e);
				if (i + el <= n && !strncasecmp((const char *)h + i, ents[k].e, el)) {
					if (ents[k].c == ' ')
						PUT_SP();
					else {
						buf_addc(out, (unsigned char)ents[k].c);
						sp = 0;
					}
					i += el;
					break;
				}
			}
			if (k < sizeof ents / sizeof ents[0])
				continue;
			if (i + 3 < n && h[i + 1] == '#' && isdigit(h[i + 2])) {   /* &#n; (ASCII only; others: ?) */
				size_t j = i + 2;
				long v = 0;
				while (j < n && isdigit(h[j]) && j - i < 9)
					v = v * 10 + (h[j++] - '0');
				if (j < n && h[j] == ';') {
					if (v == 32 || v == 160)
						PUT_SP();
					else {
						buf_addc(out, v > 32 && v < 127 ? (unsigned char)v : '?');
						sp = 0;
					}
					i = j + 1;
					continue;
				}
			}
		}
		if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v') {
			PUT_SP();
		} else {
			buf_addc(out, c);
			sp = 0;
		}
		i++;
	}
	if (out->len && BUF_D(out)[out->len - 1] == ' ')
		out->len--;
#undef PUT_SP
}

/* the text of the cell whose "<td" is at h[i] (and where it ends) */
static int td_text(const unsigned char *h, size_t n, size_t i, struct buf *t, size_t *end)
{
	const unsigned char *gt = memchr(h + i, '>', n - i);
	if (!gt)
		return -1;
	size_t s = (size_t)(gt - h) + 1;
	const unsigned char *e = memfind_ci(h + s, n - s, "</td");
	size_t ee = e ? (size_t)(e - h) : n;
	/* a nested table: the cell ends before it (only plain cells hold values) */
	const unsigned char *nt = memfind_ci(h + s, ee - s, "<td");
	if (nt)
		ee = (size_t)(nt - h);
	buf_clear(t);
	html_text(h + s, ee - s, t);
	*end = ee;
	return 0;
}

static const unsigned char *next_td(const unsigned char *h, size_t n, size_t from)
{
	while (from < n) {
		const unsigned char *p = memfind_ci(h + from, n - from, "<td");
		if (!p)
			return NULL;
		size_t k = (size_t)(p - h) + 3;
		if (k < n && (h[k] == ' ' || h[k] == '>' || h[k] == '\t' || h[k] == '\r' || h[k] == '\n'))
			return p;
		from = k;
	}
	return NULL;
}

/* ---------------------------------------------------------------- energy.do */
int energy_parse(const unsigned char *body, size_t n, struct energy *e)
{
	memset(e, 0, sizeof *e);
	const unsigned char *u = memfind(body, n, K_USE);
	if (!u)
		return -1;
	/* the header cells (사용량, 검침량), then 10 value cells: use, meter of E G W H T */
	struct buf t = { 0 };
	size_t pos = (size_t)(u - body);
	const unsigned char *m = memfind(body + pos, n - pos, K_METER);
	if (!m) {
		buf_free(&t);
		return -1;
	}
	pos = (size_t)(m - body);
	int rc = 0;
	for (int k = 0; k < 10; k++) {
		const unsigned char *td = next_td(body, n, pos);
		size_t end;
		if (!td || td_text(body, n, (size_t)(td - body), &t, &end) < 0) {
			rc = -1;
			break;
		}
		pos = end;
		char cell[64];
		snprintf(cell, sizeof cell, "%.*s", (int)(t.len < 63 ? t.len : 63), (const char *)BUF_D(&t));
		char *val = cell, *sp = strchr(cell, ' ');
		if (sp)
			*sp = 0;
		char *dst = k % 2 ? e->meter[k / 2] : e->use[k / 2];
		if (!*val) {   /* an empty cell: no value for that month */
			dst[0] = 0;
			continue;
		}
		if (!is_number(val) || strlen(val) > 20) {
			rc = -1;
			break;
		}
		snprintf(dst, 24, "%s", val);
	}
	if (!rc) {
		for (int k = 0; k < 5; k++)
			if (e->use[k][0] || e->meter[k][0])
				e->n++;
		/* "YYYY 년 MM 월" after the table */
		buf_clear(&t);
		html_text(body + pos, n - pos, &t);
		const unsigned char *s = BUF_D(&t);
		size_t sl = t.len;
		rc = -1;
		for (size_t i = 0; i + 4 <= sl; i++) {
			if (!(isdigit(s[i]) && isdigit(s[i + 1]) && isdigit(s[i + 2]) && isdigit(s[i + 3])) || (i && isdigit(s[i - 1])))
				continue;
			size_t j = i + 4;
			while (j < sl && s[j] == ' ')
				j++;
			if (j + 2 > sl || memcmp(s + j, K_YEAR, 2))
				continue;
			j += 2;
			while (j < sl && s[j] == ' ')
				j++;
			int mo = 0, d = 0;
			while (j < sl && isdigit(s[j]) && d < 2) {
				mo = mo * 10 + (s[j++] - '0');
				d++;
			}
			while (j < sl && s[j] == ' ')
				j++;
			if (!d || j + 2 > sl || memcmp(s + j, K_MONTH, 2) || mo < 1 || mo > 12)
				continue;
			e->year = (s[i] - '0') * 1000 + (s[i + 1] - '0') * 100 + (s[i + 2] - '0') * 10 + (s[i + 3] - '0');
			e->month = mo;
			rc = 0;
			break;
		}
	}
	buf_free(&t);
	return rc;
}

/* ---------------------------------------------------------------- notices */
void notice_list_free(struct notice_list *l)
{
	for (int i = 0; i < 32; i++)
		buf_free(&l->row[i].title);
}

static int date_at(const unsigned char *s, size_t n, char out[11])   /* "yy-mm-dd" at s */
{
	if (n < 8)
		return 0;
	for (int i = 0; i < 8; i++)
		if ((i == 2 || i == 5) ? s[i] != '-' : !isdigit(s[i]))
			return 0;
	if (n > 8 && isdigit(s[8]))
		return 0;
	snprintf(out, 11, "20%.8s", (const char *)s);
	return 1;
}

static int find_date(const unsigned char *s, size_t n, char out[11])   /* the last yy-mm-dd in s */
{
	int found = 0;
	for (size_t i = 0; i + 8 <= n; i++)
		if ((!i || !isdigit(s[i - 1])) && date_at(s + i, n - i, out))
			found = 1;
	return found;
}

static int hidden_int(const unsigned char *b, size_t n, const char *name)
{
	char pat[48];
	snprintf(pat, sizeof pat, "name=\"%s\"", name);
	const unsigned char *p = memfind_ci(b, n, pat);
	if (!p)
		return -1;
	const unsigned char *v = memfind_ci(p, n - (size_t)(p - b), "value=\"");
	if (!v || v - p > 40)
		return -1;
	v += 7;
	int x = 0, d = 0;
	while (v < b + n && isdigit(*v) && d < 6) {
		x = x * 10 + (*v++ - '0');
		d++;
	}
	return d ? x : -1;
}

int notice_list_parse(const unsigned char *body, size_t n, struct notice_list *l)
{
	const char *mk = "javascript:noticeAction('";
	size_t pos = 0, prev = 0;
	l->n = 0;
	l->page = hidden_int(body, n, "pageNum");
	l->pages = hidden_int(body, n, "totalPageNum");
	if (l->page < 0 || l->pages < 0)
		return -1;
	for (;;) {
		const unsigned char *a = memfind(body + pos, n - pos, mk);
		if (!a)
			break;
		size_t s = (size_t)(a - body) + strlen(mk), k = 0;
		char seq[16];
		while (s + k < n && isdigit(body[s + k]) && k < 15)
			k++;
		if (!k || s + k + 1 >= n || body[s + k] != '\'') {
			pos = s;
			continue;
		}
		snprintf(seq, sizeof seq, "%.*s", (int)k, (const char *)body + s);
		const unsigned char *gt = memchr(body + s, '>', n - s);
		const unsigned char *ae = gt ? memfind_ci(gt, n - (size_t)(gt - body), "</a") : NULL;
		if (!gt || !ae) {
			pos = s;
			continue;
		}
		if (l->n < 32) {
			struct notice_row *r = &l->row[l->n];
			snprintf(r->seq, sizeof r->seq, "%s", seq);
			r->date[0] = 0;
			size_t from = prev, to = (size_t)(a - body);
			if (!find_date(body + from, to - from, r->date))
				r->date[0] = 0;
			buf_clear(&r->title);
			html_text(gt + 1, (size_t)(ae - gt - 1), &r->title);
			l->n++;
		}
		pos = prev = (size_t)(ae - body);
	}
	return 0;
}

int notice_detail_parse(const unsigned char *body, size_t n, struct buf *title, char date[11], char *src, size_t srcn)
{
	struct buf t = { 0 };
	size_t pos = 0;
	int got = 0;
	date[0] = 0;
	src[0] = 0;
	buf_clear(title);
	/* the title: the first cell spanning the columns that has text; the date: the first yy-mm-dd cell after it */
	for (;;) {
		const unsigned char *td = next_td(body, n, pos);
		size_t end;
		if (!td || td_text(body, n, (size_t)(td - body), &t, &end) < 0)
			break;
		const unsigned char *gt = memchr(td, '>', n - (size_t)(td - body));
		int span = gt && memfind_ci(td, (size_t)(gt - td), "colspan") != NULL;
		pos = end;
		if (!got && span && t.len) {
			buf_add(title, BUF_D(&t), t.len);
			got = 1;
		} else if (got && t.len >= 8 && date_at(BUF_D(&t), t.len, date)) {
			break;
		}
	}
	buf_free(&t);
	const unsigned char *f = memfind_ci(body, n, "<iframe");
	if (f) {
		const unsigned char *gt = memchr(f, '>', n - (size_t)(f - body));
		const unsigned char *s = gt ? memfind_ci(f, (size_t)(gt - f), "src=\"") : NULL;
		if (s) {
			s += 5;
			const unsigned char *q = memchr(s, '"', (size_t)(gt - s));
			size_t sl = q ? (size_t)(q - s) : 0;
			const char *base = "/seoulapp/ezon_v2/8070/notice";
			int ok = q && sl < srcn && sl > strlen(base) && !memcmp(s, base, strlen(base));
			for (size_t i = 0; ok && i < sl; i++)   /* a plain path and query: nothing that leaves the server or the folder */
				if (!(isalnum(s[i]) || (s[i] && strchr("/._-?=&;", s[i]))) || (i && s[i] == '.' && s[i - 1] == '.'))
					ok = 0;
			/* read-only pages only: nothing whose name says it changes or shows account data (the notice's
			 * "userInfo" button, a delete, a vote) is ever asked for */
			static const char *const never[] = { "delete", "info", "update", "insert", "save", "vote", "modify", "passw" };
			for (size_t k = 0; ok && k < sizeof never / sizeof *never; k++)
				if (memfind_ci(s, sl, never[k]))
					ok = 0;
			/* and only the address form seen on the real server: notice.do?method=<...>Content[&...] */
			static const char form[] = "/seoulapp/ezon_v2/8070/notice.do?method=";
			if (ok && (sl <= sizeof form - 1 || memcmp(s, form, sizeof form - 1)))
				ok = 0;
			if (ok) {
				size_t e = sizeof form - 1;
				while (e < sl && s[e] != '&')
					e++;
				if (e - (sizeof form - 1) < 7 || memcmp(s + e - 7, "Content", 7))
					ok = 0;
			}
			if (ok)
				snprintf(src, srcn, "%.*s", (int)sl, (const char *)s);
		}
	}
	return got ? 0 : -1;
}

int notice_content_parse(const unsigned char *body, size_t n, struct buf *text)
{
	const unsigned char *b = memfind_ci(body, n, "<body");
	if (!b)
		return -1;
	const unsigned char *e = memfind_ci(b, n - (size_t)(b - body), "</body");
	buf_clear(text);
	html_text(b, e ? (size_t)(e - b) : n - (size_t)(b - body), text);
	return 0;
}
