/* lancap-relay: a lobby station without a script of its own, answered with another station's script (the template).
 *
 * User approval 2026-12-10: the broker answers lobby calls from any caller (the guard room too); OPEN stays limited to
 * the stations lancap-events allows. The two real scripts (the 1st floor and B2 stations, the same device type) have
 * every message the same length and differ only in the station's own values: its number (in ASCII, in 2 bytes per
 * character, and in 4-bit digits, H.225 dialedDigits, where one byte tracks the station), its IP address and the
 * 2 bytes after it (its call signalling port), besides the per-call values the endpoint fills in anyway (call
 * reference, conference and call identifiers). So the template's messages are made this station's by replacing the
 * template station's values with this one's, found from the structure, not from offsets:
 *   - its address: every place the template's SETUP has the template station's IP (CALLER=), this SETUP must have
 *     the caller's; that IP with the 2 bytes after it (as in the template's SETUP) becomes the caller's IP with the
 *     2 bytes after it in this SETUP; then the IP alone;
 *   - its number: the calling party number (and display) of both SETUPs, the same length; in ASCII, in 2 bytes per
 *     character and in 4-bit digits (at either half-byte; only in a message that also has it in one of the other
 *     two forms, and only for 5 digits or more: 20 bits do not match by chance).
 * Then the template's SETUP with these and the per-call values must BE the station's SETUP, byte for byte (but its own
 * TCP port, as for a script of its own): anything the template cannot explain (another device type, a number of
 * another length) and the call goes to the wallpad as before. The guess is never sent. */
#include "state.h"
#include "tpl.h"

static const char DIG[] = "#*,0123456789";   /* the dialedDigits alphabet, in the order of its 4-bit values */

size_t q931_text(const unsigned char *m, size_t n, int ie, char *out, size_t max)
{
	out[0] = 0;
	if (n < 3 || m[0] != 0x08 || max < 2)
		return 0;
	size_t p = 3 + (size_t)(m[1] & 15);   /* after the call reference and the message type */
	while (p < n) {
		unsigned char id = m[p];
		if (id & 0x80) {   /* single octet element */
			p++;
			continue;
		}
		size_t hl = id == 0x7e ? 3 : 2;   /* user-user: 2 length octets in H.225 */
		if (p + hl > n)
			break;
		size_t len = id == 0x7e ? (size_t)(m[p + 1] << 8 | m[p + 2]) : m[p + 1];
		const unsigned char *c = m + p + hl;
		if (p + hl + len > n)
			break;
		if (id == ie) {
			size_t s = 0;
			if (ie == 0x6c)   /* octet 3 (type, plan), 3a when octet 3 has no extension bit */
				s = len && (c[0] & 0x80) ? 1 : 2;
			size_t k = 0;
			for (; s < len && k + 1 < max; s++) {
				if (c[s] < 0x21 || c[s] > 0x7e)   /* printable, no spaces: it goes into event lines */
					return out[0] = 0, 0;
				out[k++] = (char)c[s];
			}
			if (s < len)
				return out[0] = 0, 0;   /* longer than the room for it */
			out[k] = 0;
			return k;
		}
		p += hl + len;
	}
	return 0;
}

static int add_sub(struct cx *x, const unsigned char *o, const unsigned char *n, size_t len, int num)
{
	if (len > sizeof x->sub[0].o || !memcmp(o, n, len))
		return 0;
	for (int i = 0; i < x->nsub; i++)
		if (x->sub[i].len == len && !memcmp(x->sub[i].o, o, len))
			return memcmp(x->sub[i].n, n, len) ? -1 : 0;   /* the same template bytes, another value: unexplained */
	if (x->nsub >= TSUB_MAX)
		return -1;
	struct tsub *s = &x->sub[x->nsub++];
	memcpy(s->o, o, len);
	memcpy(s->n, n, len);
	s->len = len;
	s->num = num;
	return 0;
}

static int nib(const unsigned char *b, size_t i) { return i & 1 ? b[i / 2] & 15 : b[i / 2] >> 4; }
static void set_nib(unsigned char *b, size_t i, int v)
{
	b[i / 2] = (unsigned char)(i & 1 ? (b[i / 2] & 0xf0) | v : (b[i / 2] & 0x0f) | v << 4);
}

const char *tpl_prepare(struct cx *x, const unsigned char *m, size_t n, uint32_t cip)
{
	const struct script *sc = x->sc;
	const unsigned char *t = sc->m[K_SETUP];
	size_t tn = sc->n[K_SETUP];
	x->nsub = 0;
	x->nib_len = 0;
	if (n != tn)
		return "its length";
	/* the address (with the 2 bytes after it), then the address alone */
	unsigned char oip[4], nip[4];
	memcpy(oip, &sc->caller, 4);
	memcpy(nip, &cip, 4);
	for (size_t p = 0; p + 4 <= n; p++) {
		if (memcmp(t + p, oip, 4))
			continue;
		if (memcmp(m + p, nip, 4))
			return "the caller's address is not where the template has its station's";
		if (p + 6 <= n && add_sub(x, t + p, m + p, 6, 0) < 0)
			return "the bytes after the caller's address";
		p += 3;
	}
	if (add_sub(x, oip, nip, 4, 0) < 0)
		return "too many differences";
	/* the number: calling party number, display */
	static const int ies[2] = { 0x6c, 0x28 };
	for (int i = 0; i < 2; i++) {
		char a[24], b[24];
		size_t an = q931_text(t, tn, ies[i], a, sizeof a), bn = q931_text(m, n, ies[i], b, sizeof b);
		if (!an && !bn)
			continue;
		if (!an || !bn)
			return "the caller's number is in one SETUP only";
		if (an < 4)   /* a short number could match other bytes of the template by chance */
			return "the caller's number is too short";
		if (an != bn)
			return "the caller's number has another length";
		if (!strcmp(a, b))
			continue;
		unsigned char wa[40], wb[40];
		if (add_sub(x, (const unsigned char *)a, (const unsigned char *)b, an, 1) < 0)
			return "too many differences";
		if (2 * an <= sizeof wa) {   /* 2 bytes per character (BMPString) */
			for (size_t j = 0; j < an; j++) {
				wa[2 * j] = wb[2 * j] = 0;
				wa[2 * j + 1] = (unsigned char)a[j];
				wb[2 * j + 1] = (unsigned char)b[j];
			}
			if (add_sub(x, wa, wb, 2 * an, 1) < 0)
				return "too many differences";
		}
		int digits = an >= 5 && an <= sizeof x->nib_o;
		for (size_t j = 0; digits && j < an; j++)
			digits = strchr(DIG, a[j]) && strchr(DIG, b[j]);
		if (digits && !x->nib_len) {
			for (size_t j = 0; j < an; j++) {
				x->nib_o[j] = (unsigned char)(strchr(DIG, a[j]) - DIG);
				x->nib_n[j] = (unsigned char)(strchr(DIG, b[j]) - DIG);
			}
			x->nib_len = (int)an;
		}
	}
	for (int i = 1; i < x->nsub; i++)   /* the longer first: a shorter one may be part of it */
		for (int j = i; j > 0 && x->sub[j].len > x->sub[j - 1].len; j--) {
			struct tsub s = x->sub[j];
			x->sub[j] = x->sub[j - 1];
			x->sub[j - 1] = s;
		}
	return NULL;
}

void tpl_apply(const struct cx *x, unsigned char *o, size_t from, size_t n)
{
	int num = 0;
	for (int k = 0; k < x->nsub; k++) {
		const struct tsub *s = &x->sub[k];
		for (size_t i = from; i + s->len <= n;)
			if (!memcmp(o + i, s->o, s->len)) {
				memcpy(o + i, s->n, s->len);
				i += s->len;
				num |= s->num;
			} else
				i++;
	}
	if (!num || !x->nib_len)
		return;
	size_t L = (size_t)x->nib_len;
	for (size_t i = 2 * from; i + L <= 2 * n;) {
		size_t j = 0;
		while (j < L && nib(o, i + j) == x->nib_o[j])
			j++;
		if (j < L) {
			i++;
			continue;
		}
		for (j = 0; j < L; j++)
			set_nib(o, i + j, x->nib_n[j]);
		i += L;
	}
}
