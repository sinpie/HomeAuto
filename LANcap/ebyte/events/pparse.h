/* Parsers for the complex server's pages (no I/O; tests/unit.c feeds them synthetic pages of the same structure). */
#ifndef EV_PPARSE_H
#define EV_PPARSE_H
#include "../common/buf.h"
#include <stddef.h>

#define HTTP_MAX (256 * 1024)   /* a response bigger than this is not read (FAIL|parse) */

struct http_resp {
	int status;
	char cookie[64];       /* JSESSIONID value from Set-Cookie ("" = none) */
	struct buf body;       /* de-chunked */
};
/* 1 = complete (r filled), 0 = more bytes needed, -1 = not a response this reader takes (or too big) */
int http_parse(const unsigned char *raw, size_t n, int eof, struct http_resp *r);
void http_resp_free(struct http_resp *r);

/* the text of a page: scripts and styles out, tags -> space, &nbsp; &amp; &lt; &gt; &quot; &#n; decoded (still EUC-KR) */
void html_text(const unsigned char *h, size_t n, struct buf *out);

/* energy.do: five (use, meter) pairs in the order E G W H T; "" = the cell was empty */
struct energy {
	char use[5][24], meter[5][24];
	int year, month;
	int n;                 /* items with a value */
};
/* 0 = ok, -1 = not the page or a value that is no number */
int energy_parse(const unsigned char *body, size_t n, struct energy *e);

struct notice_row {
	char seq[16];
	char date[11];         /* yyyy-mm-dd or "" */
	struct buf title;      /* EUC-KR as on the page (maybe cut with "..") */
};
struct notice_list {
	struct notice_row row[32];
	int n, page, pages;
};
int notice_list_parse(const unsigned char *body, size_t n, struct notice_list *l);   /* 0 ok, -1 not a list */
void notice_list_free(struct notice_list *l);
/* a detail page: title (EUC-KR), date (yyyy-mm-dd or ""), the content frame's address (must be under
 * /seoulapp/ezon_v2/8070/notice, else "") */
int notice_detail_parse(const unsigned char *body, size_t n, struct buf *title, char date[11], char *src, size_t srcn);
int notice_content_parse(const unsigned char *body, size_t n, struct buf *text);   /* the body's text (EUC-KR) */
int is_number(const char *s);   /* -?[0-9]+(\.[0-9]+)? */

#endif
