#include "pkt.h"
#include <stdio.h>
#include <string.h>

int parse_ip(const unsigned char *pk, int len, struct seg *t)
{
	int ihl, tot, doff;
	if (len < 40)
		return 0;
	if ((pk[0] >> 4) != 4 || pk[9] != 6)
		return 0;
	ihl = (pk[0] & 15) * 4;
	tot = pk[2] << 8 | pk[3];
	if (tot > len)
		tot = len;
	if (tot < ihl + 20)
		return 0;
	const unsigned char *h = pk + ihl;
	doff = (h[12] >> 4) * 4;
	if (doff < 20 || tot < ihl + doff)
		return 0;
	memcpy(t->sab, pk + 12, 4);
	memcpy(t->dab, pk + 16, 4);
	ip_str(pk + 12, t->sa);
	ip_str(pk + 16, t->da);
	t->sp = (uint16_t)(h[0] << 8 | h[1]);
	t->dp = (uint16_t)(h[2] << 8 | h[3]);
	t->seq = (uint32_t)h[4] << 24 | (uint32_t)h[5] << 16 | (uint32_t)h[6] << 8 | h[7];
	t->ack = (uint32_t)h[8] << 24 | (uint32_t)h[9] << 16 | (uint32_t)h[10] << 8 | h[11];
	t->fl = h[13];
	t->win = (uint16_t)(h[14] << 8 | h[15]);
	t->o = h + 20;
	t->olen = doff - 20;
	t->ttl = pk[8];
	t->id = (uint16_t)(pk[4] << 8 | pk[5]);
	t->p = pk + ihl + doff;
	t->plen = tot - ihl - doff;
	t->smac[0] = t->dmac[0] = 0;
	return 1;
}

int parse_eth_tcp(const unsigned char *f, int len, struct seg *t)
{
	if (len < 54 || f[12] != 0x08 || f[13] != 0x00)
		return 0;
	if (!parse_ip(f + 14, len - 14, t))
		return 0;
	mac_str(f, t->dmac);
	mac_str(f + 6, t->smac);
	return 1;
}

void mac_str(const unsigned char *m, char out[18])
{
	snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

int mac_parse(const char *s, unsigned char out[6])
{
	unsigned v[6];
	int i;
	if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
		return 0;
	for (i = 0; i < 6; i++)
		out[i] = (unsigned char)v[i];
	return 1;
}

void ip_str(const unsigned char *a, char out[16])
{
	snprintf(out, 16, "%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
}

int ip_parse(const char *s, unsigned char out[4])
{
	unsigned v[4];
	int i;
	if (sscanf(s, "%u.%u.%u.%u", &v[0], &v[1], &v[2], &v[3]) != 4)
		return 0;
	for (i = 0; i < 4; i++)
		out[i] = (unsigned char)v[i];
	return 1;
}

static uint32_t sum16(const unsigned char *d, size_t n, uint32_t s)
{
	size_t i;
	for (i = 0; i + 1 < n; i += 2)
		s += (uint32_t)(d[i] << 8 | d[i + 1]);
	if (n & 1)
		s += (uint32_t)d[n - 1] << 8;
	return s;
}

static uint16_t fold(uint32_t s)
{
	while (s >> 16)
		s = (s & 0xffff) + (s >> 16);
	return (uint16_t)(~s & 0xffff);
}

uint16_t inet_csum(const unsigned char *d, size_t n)
{
	return fold(sum16(d, n, 0));
}

uint16_t l4_csum(const unsigned char sip[4], const unsigned char dip[4], int proto, const unsigned char *l4, size_t n)
{
	unsigned char ph[12];
	memcpy(ph, sip, 4);
	memcpy(ph + 4, dip, 4);
	ph[8] = 0;
	ph[9] = (unsigned char)proto;
	ph[10] = (unsigned char)(n >> 8);
	ph[11] = (unsigned char)n;
	return fold(sum16(l4, n, sum16(ph, 12, 0)));
}
