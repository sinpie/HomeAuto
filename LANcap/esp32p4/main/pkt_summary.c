#include "pkt_summary.h"
#include <stdarg.h>
#include <stdio.h>

typedef struct {
    char *o;
    size_t cap;
    size_t n;
} sb_t;

static void ap(sb_t *s, const char *fmt, ...)
{
    if (s->cap == 0 || s->n >= s->cap - 1) {
        return;
    }
    va_list a;
    va_start(a, fmt);
    int r = vsnprintf(s->o + s->n, s->cap - s->n, fmt, a);
    va_end(a);
    if (r > 0) {
        s->n += (size_t)r;
        if (s->n > s->cap - 1) {
            s->n = s->cap - 1;
        }
    }
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }

static void mac(sb_t *s, const uint8_t *m)
{
    ap(s, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

static void ip4(sb_t *s, const uint8_t *a) { ap(s, "%u.%u.%u.%u", a[0], a[1], a[2], a[3]); }

static void ip6(sb_t *s, const uint8_t *a)
{
    for (int i = 0; i < 8; i++) {
        ap(s, i ? ":%x" : "%x", rd16(a + 2 * i));
    }
}

static void tcp_flags(sb_t *s, uint8_t f)
{
    static const char names[] = "FSRPAU";  // FIN SYN RST PSH ACK URG
    ap(s, " [");
    int any = 0;
    for (int i = 0; i < 6; i++) {
        if (f & (1u << i)) {
            ap(s, "%c", names[i]);
            any = 1;
        }
    }
    ap(s, any ? "]" : ".]");
}

// L4 after IPv4/IPv6. p = L4 start, avail = bytes captured, plen = L4 length per IP header.
static void l4(sb_t *s, uint8_t proto, const uint8_t *p, size_t avail, size_t plen, int v6,
               const uint8_t *src, const uint8_t *dst)
{
    void (*pr)(sb_t *, const uint8_t *) = v6 ? ip6 : ip4;
    if ((proto == 6 && avail >= 20) || (proto == 17 && avail >= 8)) {
        ap(s, proto == 6 ? " TCP " : " UDP ");
        pr(s, src);
        ap(s, v6 ? ".%u > " : ":%u > ", rd16(p));
        pr(s, dst);
        ap(s, v6 ? ".%u" : ":%u", rd16(p + 2));
        if (proto == 6) {
            size_t doff = (size_t)(p[12] >> 4) * 4;
            tcp_flags(s, p[13]);
            ap(s, " len=%u", (unsigned)(plen >= doff ? plen - doff : 0));
        } else {
            uint16_t ul = rd16(p + 4);
            ap(s, " len=%u", (unsigned)(ul >= 8 ? ul - 8 : 0));
        }
        return;
    }
    if ((proto == 1 || proto == 58) && avail >= 2) {
        ap(s, proto == 1 ? " ICMP " : " ICMPv6 ");
        pr(s, src);
        ap(s, " > ");
        pr(s, dst);
        ap(s, " type=%u code=%u", p[0], p[1]);
        return;
    }
    ap(s, " proto=%u ", proto);
    pr(s, src);
    ap(s, " > ");
    pr(s, dst);
    ap(s, " len=%u", (unsigned)plen);
}

size_t lc_pkt_summary(const uint8_t *f, size_t len, char *out, size_t cap)
{
    sb_t s = {out, cap, 0};
    if (cap) {
        out[0] = 0;
    }
    if (len < 14) {
        ap(&s, "short frame %u B", (unsigned)len);
        return s.n;
    }
    mac(&s, f + 6);
    ap(&s, " > ");
    mac(&s, f);
    size_t off = 14;
    uint16_t et = rd16(f + 12);
    while ((et == 0x8100 || et == 0x88A8) && len >= off + 4) {
        ap(&s, " vlan=%u", (unsigned)(rd16(f + off) & 0x0FFF));
        et = rd16(f + off + 2);
        off += 4;
    }
    const uint8_t *p = f + off;
    size_t avail = len - off;

    if (et < 0x0600) {
        ap(&s, " 802.3 len=%u", et);
    } else if (et == 0x0800) {
        if (avail < 20 || (p[0] >> 4) != 4) {
            ap(&s, " IPv4 (truncated)");
        } else {
            size_t ihl = (size_t)(p[0] & 0x0F) * 4;
            size_t tot = rd16(p + 2);
            uint16_t frag = rd16(p + 6);
            ap(&s, " IPv4");
            if (ihl < 20 || avail < ihl) {
                ap(&s, " bad ihl");
            } else if (frag & 0x1FFF) {
                ap(&s, " frag off=%u ", (unsigned)((frag & 0x1FFF) * 8));
                ip4(&s, p + 12);
                ap(&s, " > ");
                ip4(&s, p + 16);
            } else {
                size_t plen = tot >= ihl ? tot - ihl : 0;
                l4(&s, p[9], p + ihl, avail - ihl, plen, 0, p + 12, p + 16);
            }
        }
    } else if (et == 0x0806) {
        if (avail >= 28 && p[4] == 6 && p[5] == 4) {
            uint16_t op = rd16(p + 6);
            ap(&s, " ARP %s ", op == 1 ? "who-has" : op == 2 ? "reply" : "op?");
            ip4(&s, op == 2 ? p + 14 : p + 24);
            ap(&s, op == 2 ? " is-at " : " tell ");
            if (op == 2) {
                mac(&s, p + 8);
            } else {
                ip4(&s, p + 14);
            }
        } else {
            ap(&s, " ARP (other)");
        }
    } else if (et == 0x86DD) {
        if (avail < 40) {
            ap(&s, " IPv6 (truncated)");
        } else {
            ap(&s, " IPv6");
            l4(&s, p[6], p + 40, avail - 40, rd16(p + 4), 1, p + 8, p + 24);
        }
    } else {
        ap(&s, " type=0x%04x", et);
    }
    ap(&s, " (%u B)", (unsigned)len);
    return s.n;
}
