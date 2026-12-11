/* Unit tests of the C lancap-events (run by events/tests/run.sh):
 *   unit filters      the packet filters as "name|tcpdump expression" (run.sh compiles each with tcpdump -dd)
 *   unit run DIR      every test; DIR holds f.<name> (tcpdump -dd output) and tpl.txt (Perl tpl_fill cases)
 * SHA-256/HMAC vectors (FIPS 180-4, RFC 4231), sealing byte for byte as the Perl daemon makes it, the BPF builder
 * against tcpdump's own programs over a corpus of frames, and the parsers. */
#include "../../common/sha256.h"
#include "../../common/tstream.h"
#include "../bpf.h"
#include "../crypto.h"
#include "../euckr.h"
#include "../pparse.h"
#include "../ev.h"
#include "../itpl.h"
#include "../pkt.h"
#include "../video.h"
#include "../rsbus.h"
#include "../estore.h"
#include "../../common/buf.h"
#include "vectors.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---- what main.c gives the modules ---- */
long STARTED;
char **MAIN_ARGV;
void quit(int rc) { _exit(rc); }
void die(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	_exit(1);
}
int kill_switch(void) { return 0; }
static uint32_t rs = 1;
void rnd_bytes(void *p, size_t n)
{
	unsigned char *b = p;
	while (n--)
		*b++ = (unsigned char)((rs = rs * 1103515245u + 12345u) >> 16);
}
uint32_t rnd32(void)
{
	unsigned char b[4];
	rnd_bytes(b, 4);
	return get32(b);
}
void capture_drain(void) {}
unsigned long capture_drops(char *detail, size_t n) { if (detail && n) detail[0] = 0; return 0; }

static int fails, checks;
#define CHECK(c, ...)                                                                                                          \
	do {                                                                                                                   \
		checks++;                                                                                                      \
		if (!(c)) {                                                                                                    \
			fails++;                                                                                               \
			printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                            \
			printf(__VA_ARGS__);                                                                                   \
			printf("\n");                                                                                          \
		}                                                                                                              \
	} while (0)

static void hx(const unsigned char *d, size_t n, char *out) { hex_enc(d, n, out); }

/* ---- SHA-256 / HMAC ---- */
static void t_sha(void)
{
	static const struct { const char *m, *h; } v[] = {
		{ "", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855" },
		{ "abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" },
		{ "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1" },
	};
	unsigned char o[32];
	char h[65];
	for (size_t i = 0; i < sizeof v / sizeof v[0]; i++) {
		sha256(v[i].m, strlen(v[i].m), o);
		hx(o, 32, h);
		CHECK(!strcmp(h, v[i].h), "sha256(%s) = %s", v[i].m, h);
	}
	struct sha256 s;   /* one million 'a', fed in odd pieces */
	unsigned char a[997];
	memset(a, 'a', sizeof a);
	sha256_init(&s);
	size_t left = 1000000;
	while (left) {
		size_t k = left < sizeof a ? left : sizeof a;
		sha256_update(&s, a, k);
		left -= k;
	}
	sha256_final(&s, o);
	hx(o, 32, h);
	CHECK(!strcmp(h, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"), "sha256(1M a) = %s", h);
	unsigned char k1[20], k6[131];
	memset(k1, 0x0b, sizeof k1);
	memset(k6, 0xaa, sizeof k6);
	hmac_sha256(k1, 20, "Hi There", 8, o);
	hx(o, 32, h);
	CHECK(!strcmp(h, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"), "RFC 4231 case 1: %s", h);
	hmac_sha256("Jefe", 4, "what do ya want for nothing?", 28, o);
	hx(o, 32, h);
	CHECK(!strcmp(h, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"), "RFC 4231 case 2: %s", h);
	const char *m6 = "Test Using Larger Than Block-Size Key - Hash Key First";
	hmac_sha256(k6, sizeof k6, m6, strlen(m6), o);
	hx(o, 32, h);
	CHECK(!strcmp(h, "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"), "RFC 4231 case 6: %s", h);
	struct hmac_key hk;   /* the precomputed-pad form, message in three parts */
	hmac_key_init(&hk, "Jefe", 4);
	hmac_key_run3(&hk, "what do ya ", 11, "want for ", 9, "nothing?", 8, o);
	hx(o, 32, h);
	CHECK(!strcmp(h, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"), "hmac_key_run3: %s", h);
}

/* ---- sealing, against the Perl daemon's bytes ---- */
static void t_seal(void)
{
	unsigned char nl[8], np[8];
	struct buf b = { 0 };
	char big[400];
	for (int i = 0; i < 32; i++)
		PANEL_KEY_BYTES[i] = (unsigned char)i;
	hmac_key_init(&PANEL_HK, PANEL_KEY_BYTES, 32);
	memset(nl, 0x11, 8);
	memset(np, 0x22, 8);
	struct hmac_key kenc, kmac, venc, vmac;
	session_key(&kenc, "enc|", nl, np);
	session_key(&kmac, "mac|", nl, np);
	seal_line(&kenc, &kmac, 1, "PING", &b);
	CHECK(b.len == strlen(SEAL1) + 1 && !memcmp(BUF_D(&b), SEAL1, strlen(SEAL1)), "seal seq 1: %s", buf_cstr(&b));
	buf_clear(&b);
	snprintf(big, sizeof big, "ST|elev|%0300d", 0);
	memset(big + 8, 'x', 300);
	seal_line(&kenc, &kmac, 2, big, &b);
	CHECK(b.len == strlen(SEAL2) + 1 && !memcmp(BUF_D(&b), SEAL2, strlen(SEAL2)), "seal seq 2 (308 bytes)");
	buf_clear(&b);
	unsigned char in[18], m[16];
	char h[2048];
	memcpy(in, "L|", 2);
	memcpy(in + 2, np, 8);
	memcpy(in + 10, nl, 8);
	mac16(&PANEL_HK, in, sizeof in, NULL, 0, m);
	hx(m, 16, h);
	CHECK(!strcmp(h, OKTAG), "OK tag %s", h);
	session_key(&venc, "venc|", nl, np);
	session_key(&vmac, "vmac|", nl, np);
	unsigned char pt[100];
	for (int i = 0; i < 100; i++)
		pt[i] = (unsigned char)i;
	seal_video(&venc, &vmac, 7, pt, 100, &b);
	hx(BUF_D(&b), b.len, h);
	CHECK(!strcmp(h, VIDREC), "video record %s", h);
	buf_free(&b);
	/* a pad frame C|3: its ciphertext opens with keystream "P" seq, its tag is over "P2L|" seq ct */
	unsigned char ct[6], pre[5] = { 'P', 0, 0, 0, 3 }, tag[16], mm[8 + 6];
	char ch[13], th[33], want[80];
	kxor(&kenc, pre, 5, (const unsigned char *)"CALL|D", 6, ct);
	memcpy(mm, "P2L|", 4);
	put32(mm + 4, 3);
	memcpy(mm + 8, ct, 6);
	mac16(&kmac, mm, sizeof mm, NULL, 0, tag);
	hx(ct, 6, ch);
	hx(tag, 16, th);
	snprintf(want, sizeof want, "C|3|%s|%s", ch, th);
	CHECK(!strcmp(want, PADC), "pad frame %s", want);
	CHECK(ct_eq((const unsigned char *)"abc", (const unsigned char *)"abc", 3) && !ct_eq((const unsigned char *)"abc", (const unsigned char *)"abd", 3),
	      "ct_eq");
}

/* ---- packet filters: built here, compared with tcpdump -dd over many frames ---- */
static uint32_t ip(int a, int b, int c, int d) { return (uint32_t)a << 24 | (uint32_t)b << 16 | (uint32_t)c << 8 | (uint32_t)d; }
#define SIDE "arp or icmp or (tcp and tcp[tcpflags] & (tcp-syn|tcp-fin|tcp-rst) != 0) or (udp and port 1719)"
static struct bx *side(void)
{
	return bx_or(bx_or(bx_or(bx_arp(), bx_icmp()), bx_and(bx_tcp(), bx_tcpflags(TCPF_SYN | TCPF_FIN | TCPF_RST))),
		     bx_and(bx_udp(), bx_port(1719)));
}
static struct bx *lan(int relay)
{
	return bx_or(bx_tcp_port_flags(0, 7020, TCPF_PUSH),
		     relay ? bx_tcp_port(0, 1720) : bx_tcp_port_flags(0, 1720, TCPF_PUSH | TCPF_FIN | TCPF_RST));
}
static struct bx *wan(int poll, int links, int relay)
{
	struct bx *e = side();
	if (poll) {
		struct bx *dr = bx_tcp_portrange(2, 40000, 40063);
		if (links)
			dr = bx_or(dr, bx_tcpflags(TCPF_PUSH));
		e = bx_or(e, bx_and(bx_tcp_port(1, 7020), dr));
	}
	e = bx_or(e, bx_tcp_port(2, 7001));
	if (relay)
		e = bx_or(e, bx_tcp_port(0, 1720));
	return e;
}
static struct bx *video(void) { return bx_and(bx_and(bx_udp(), bx_host(1, ip(10, 1, 2, 3))), bx_host(2, ip(10, 1, 2, 4))); }

static const struct flt {
	const char *name, *expr;
	int kind;   /* builder below */
} FL[] = {
	{ "side", SIDE, 0 },
	{ "lan0", "(tcp port 7020 and (tcp[tcpflags] & tcp-push != 0)) or (tcp port 1720 and (tcp[tcpflags] & (tcp-push|tcp-fin|tcp-rst) != 0))", 1 },
	{ "lan1", "(tcp port 7020 and (tcp[tcpflags] & tcp-push != 0)) or (tcp port 1720)", 2 },
	{ "wan000", "(" SIDE ") or (tcp dst port 7001)", 3 },
	{ "wan100", "(" SIDE ") or (tcp src port 7020 and dst portrange 40000-40063) or (tcp dst port 7001)", 4 },
	{ "wan111", "(" SIDE ") or (tcp src port 7020 and (dst portrange 40000-40063 or tcp[tcpflags] & tcp-push != 0)) or (tcp dst port 7001) or (tcp port 1720)", 5 },
	{ "video", "udp and src host 10.1.2.3 and dst host 10.1.2.4", 6 },
	{ "wcap", "udp and src host 10.1.2.4 and dst host 10.1.2.3", 7 },
	{ "lanboth", "((tcp port 7020 and (tcp[tcpflags] & tcp-push != 0)) or (tcp port 1720)) or (" SIDE ")", 8 },
	{ "tcp", "tcp", 9 },
	{ "udp", "udp", 10 },
	{ "dsthost", "dst host 10.1.2.4", 11 },
	{ "port", "port 1719", 12 },
	{ "srcrange", "tcp src portrange 40000-40063", 13 },
};
#define NFL (int)(sizeof FL / sizeof FL[0])

static struct bx *build(int k)
{
	switch (k) {
	case 0: return side();
	case 1: return lan(0);
	case 2: return lan(1);
	case 3: return wan(0, 0, 0);
	case 4: return wan(1, 0, 0);
	case 5: return wan(1, 1, 1);
	case 6: return video();
	case 7: return bx_and(bx_and(bx_udp(), bx_host(1, ip(10, 1, 2, 4))), bx_host(2, ip(10, 1, 2, 3)));
	case 8: return bx_or(lan(1), side());
	case 9: return bx_tcp();
	case 10: return bx_udp();
	case 11: return bx_host(2, ip(10, 1, 2, 4));
	case 12: return bx_port(1719);
	default: return bx_tcp_portrange(1, 40000, 40063);
	}
}

static int load_dd(const char *path, struct sock_filter *out, int max)
{
	FILE *f = fopen(path, "r");
	int n = 0;
	unsigned c, jt, jf, k;
	char l[200];
	if (!f)
		return -1;
	while (fgets(l, sizeof l, f) && n < max)
		if (sscanf(l, " { 0x%x, %u, %u, 0x%x },", &c, &jt, &jf, &k) == 4) {
			out[n].code = (uint16_t)c;
			out[n].jt = (uint8_t)jt;
			out[n].jf = (uint8_t)jf;
			out[n].k = k;
			n++;
		}
	fclose(f);
	return n;
}

static uint32_t prng = 12345;
static unsigned rr(unsigned n) { prng = prng * 1664525u + 1013904223u; return (prng >> 8) % n; }

static const int PORTS[] = { 7020, 1720, 7001, 1719, 40000, 40031, 40063, 40064, 39999, 80, 0, 65535 };
static uint16_t rport(void) { return (uint16_t)(rr(4) ? (unsigned)PORTS[rr(sizeof PORTS / sizeof PORTS[0])] : rr(65536)); }
static void rip(unsigned char *a)
{
	static const unsigned char A[][4] = { { 10, 1, 2, 3 }, { 10, 1, 2, 4 }, { 192, 168, 0, 1 } };
	if (rr(4)) memcpy(a, A[rr(3)], 4);
	else for (int i = 0; i < 4; i++) a[i] = (unsigned char)rr(256);
}

static int make_frame(unsigned char *f)   /* a random frame of the kinds the filters must tell apart; its length */
{
	memset(f, 0, 200);
	for (int i = 0; i < 12; i++) f[i] = (unsigned char)rr(256);
	unsigned kind = rr(10), len;
	if (kind < 5) {   /* IPv4 */
		f[12] = 0x08; f[13] = 0x00;
		unsigned char *p = f + 14;
		int ihl = rr(5) ? 5 : 5 + (int)rr(11);
		p[0] = (unsigned char)(0x40 | ihl);
		static const int PR[] = { 6, 6, 6, 17, 17, 1, 132, 47 };
		p[9] = (unsigned char)PR[rr(8)];
		unsigned fo = rr(6) ? 0 : rr(8192);
		if (rr(5) == 0) fo |= 0x2000;   /* more fragments */
		if (rr(4) == 0) fo |= 0x4000;   /* DF */
		put16(p + 6, (uint16_t)fo);
		rip(p + 12); rip(p + 16);
		unsigned char *l4 = p + ihl * 4;
		put16(l4, rport()); put16(l4 + 2, rport());
		l4[12] = (unsigned char)(rr(3) ? 0x50 : rr(256));
		l4[13] = (unsigned char)rr(256);
		len = 14 + (unsigned)ihl * 4 + 20 + rr(40);
		put16(p + 2, (uint16_t)(len - 14));
	} else if (kind < 7) {   /* IPv6 */
		f[12] = 0x86; f[13] = 0xdd;
		unsigned char *p = f + 14;
		p[0] = 0x60;
		static const int NX[] = { 6, 17, 44, 132, 58, 0 };
		p[6] = (unsigned char)NX[rr(6)];
		unsigned char *l4 = p + 40;
		if (p[6] == 44) {
			l4[0] = (unsigned char)NX[rr(4)];
			l4 += 8;
		}
		put16(l4, rport()); put16(l4 + 2, rport());
		l4[13] = (unsigned char)rr(256);
		len = 14 + 40 + 28 + rr(20);
	} else if (kind < 9) {   /* ARP / RARP */
		f[12] = kind == 7 ? 0x08 : 0x80; f[13] = kind == 7 ? 0x06 : 0x35;
		unsigned char *p = f + 14;
		put16(p, 1); put16(p + 2, 0x0800); p[4] = 6; p[5] = 4; put16(p + 6, (uint16_t)(1 + rr(2)));
		rip(p + 14); rip(p + 24);
		len = 42;
	} else {   /* VLAN, 802.3 lengths, anything */
		static const int ET[] = { 0x8100, 0x0042, 0x88cc, 0x0800 };
		put16(f + 12, (uint16_t)ET[rr(4)]);
		for (int i = 14; i < 80; i++) f[i] = (unsigned char)rr(256);
		len = 14 + rr(80);
	}
	if (rr(8) == 0)   /* cut short */
		len = rr(len + 1);
	return (int)len;
}

static void t_bpf(const char *dir)
{
	static struct sock_filter ref[4096];
	unsigned char fr[256];
	for (int i = 0; i < NFL; i++) {
		char path[600];
		snprintf(path, sizeof path, "%s/f.%s", dir, FL[i].name);
		int rn = load_dd(path, ref, 4096);
		CHECK(rn > 0, "no tcpdump program for %s", FL[i].name);
		if (rn <= 0)
			continue;
		struct bx *e = build(FL[i].kind);
		struct bpf_prog p = { 0 };
		CHECK(bpf_compile(e, 262144, &p) == 0, "compile %s", FL[i].name);
		long acc = 0, diff = 0;
		prng = 777u + (uint32_t)i;
		for (int k = 0; k < 300000; k++) {
			int n = make_frame(fr);
			uint32_t a = bpf_run(p.ins, p.n, fr, (uint32_t)n), b = bpf_run(ref, rn, fr, (uint32_t)n);
			acc += b != 0;
			if (a != b && diff++ < 3) {
				char h[2 * 96 + 1];
				hx(fr, n < 96 ? (size_t)n : 96, h);
				printf("  %s: ours %u tcpdump %u, frame (%d bytes) %s\n", FL[i].name, a, b, n, h);
			}
		}
		CHECK(!diff, "%s: %ld of 300000 frames decided otherwise than tcpdump", FL[i].name, diff);
		CHECK(acc > 100, "%s: the corpus hardly reaches it (%ld accepted)", FL[i].name, acc);
		printf("  filter %-8s %3d instructions (tcpdump %3d), %6ld of 300000 frames accepted, same verdicts: %s\n", FL[i].name, p.n,
		       rn, acc, diff ? "NO" : "yes");
		bpf_prog_free(&p);
		bx_free(e);
	}
}

/* The wallpad port's one socket carries two of the Perl daemon's captures (main filter, both directions; arrivals,
 * in only): its program must accept exactly what either part accepts (a load past a short frame's end in one part
 * must not hide the other), and main.c splits the frame with the parts again. */
static void t_merge(void)
{
	unsigned char fr[256];
	for (int relay = 0; relay < 2; relay++) {
		struct bx *m = lan(relay), *sd = side(), *both = bx_or(lan(relay), side());
		struct bpf_prog pm = { 0 }, ps = { 0 }, pb = { 0 };
		CHECK(!bpf_compile(m, 262144, &pm) && !bpf_compile(sd, 262144, &ps) && !bpf_compile(both, 262144, &pb), "compile");
		long diff = 0;
		prng = 4242u + (uint32_t)relay;
		for (int k = 0; k < 300000; k++) {
			int n = make_frame(fr);
			int a = bpf_run(pb.ins, pb.n, fr, (uint32_t)n) != 0;
			int e = bpf_run(pm.ins, pm.n, fr, (uint32_t)n) || bpf_run(ps.ins, ps.n, fr, (uint32_t)n);
			diff += a != e;
		}
		CHECK(!diff, "merged wallpad-port filter (relay %d): %ld frames differ from main-or-arrivals", relay, diff);
		printf("  merged wallpad-port filter (relay %d) = main or arrivals on 300000 frames: %s\n", relay, diff ? "NO" : "yes");
		bpf_prog_free(&pm);
		bpf_prog_free(&ps);
		bpf_prog_free(&pb);
		bx_free(m);
		bx_free(sd);
		bx_free(both);
	}
}

/* ---- template filling, against the Perl daemon's tpl_fill ---- */
static void t_tpl(const char *dir)
{
	char path[600], *l = NULL;
	size_t cap = 0;
	snprintf(path, sizeof path, "%s/tpl.txt", dir);
	FILE *f = fopen(path, "r");
	CHECK(f != NULL, "no %s", path);
	if (!f)
		return;
	int n = 0, bad = 0;
	while (getline(&l, &cap, f) > 0) {
		char *w[5], *save = NULL;
		int nw = 0;
		for (char *p = strtok_r(l, " \n", &save); p && nw < 5; p = strtok_r(NULL, " \n", &save))
			w[nw++] = p;
		if (nw != 5)
			continue;
		unsigned char t[512], o[512], nr[512];
		long tl = hex_dec(w[0], strlen(w[0]), t), ol = hex_dec(w[1], strlen(w[1]), o), nl = hex_dec(w[2], strlen(w[2]), nr);
		int outl = 0;
		unsigned char *r = tpl_fill(t, (int)tl, o, nr, (int)ol, (int)nl, atoi(w[3]), &outl);
		char got[1100];
		if (r)
			hx(r, (size_t)outl, got);
		else
			strcpy(got, "-");
		if (strcmp(got, w[4]) && bad++ < 3)
			printf("  tpl case %d: got %s want %s\n", n + 1, got, w[4]);
		free(r);
		n++;
	}
	free(l);
	fclose(f);
	CHECK(n >= 400 && !bad, "tpl_fill: %d of %d cases differ from the Perl", bad, n);
	printf("  tpl_fill: %d cases, %d differ from the Perl daemon\n", n, bad);
}

/* ---- parsers ---- */
static void t_parse(void)
{
	unsigned char f[128];
	struct seg t;
	memset(f, 0, sizeof f);
	memcpy(f, "\x02\x00\x00\x00\x00\x01\x02\x00\x00\x00\x00\x02\x08\x00", 14);
	unsigned char *p = f + 14;
	p[0] = 0x45;
	put16(p + 2, 20 + 24 + 5);
	put16(p + 4, 0x1234);
	p[8] = 63;
	p[9] = 6;
	memcpy(p + 12, "\x0a\x01\x02\x03", 4);
	memcpy(p + 16, "\x0a\x01\x02\x04", 4);
	unsigned char *h = p + 20;
	put16(h, 7020);
	put16(h + 2, 40001);
	put32(h + 4, 0xfffffff0u);
	put32(h + 8, 7);
	h[12] = 0x60;   /* 24-byte header: one option word */
	h[13] = 0x18;
	put16(h + 14, 512);
	memcpy(h + 24, "hello", 5);
	CHECK(parse_eth_tcp(f, 14 + 20 + 24 + 5 + 3, &t), "parse_eth_tcp");   /* trailer bytes after the IP length */
	CHECK(!strcmp(t.sa, "10.1.2.3") && !strcmp(t.da, "10.1.2.4") && t.sp == 7020 && t.dp == 40001, "addresses %s %s %u %u", t.sa, t.da,
	      t.sp, t.dp);
	CHECK(t.seq == 0xfffffff0u && t.ack == 7 && t.fl == 0x18 && t.win == 512 && t.olen == 4 && t.plen == 5 && !memcmp(t.p, "hello", 5) &&
		      t.ttl == 63 && t.id == 0x1234,
	      "fields");
	CHECK(!strcmp(t.smac, "02:00:00:00:00:02") && !strcmp(t.dmac, "02:00:00:00:00:01"), "macs %s %s", t.smac, t.dmac);
	p[9] = 17;
	CHECK(!parse_eth_tcp(f, 72, &t), "udp is not tcp");
	p[9] = 6;
	h[12] = 0x40;   /* data offset 16 < 20 */
	CHECK(!parse_eth_tcp(f, 72, &t), "bad data offset");
	h[12] = 0x60;
	put16(p + 2, 30);   /* IP length shorter than the headers */
	CHECK(!parse_eth_tcp(f, 72, &t), "short IP length");
	unsigned char m[6];
	CHECK(mac_parse("0a:1b:2c:3d:4e:5f", m) && m[0] == 0x0a && m[5] == 0x5f, "mac_parse");
	unsigned char ck[20] = { 0x45, 0, 0, 0x73, 0, 0, 0x40, 0, 0x40, 0x11, 0, 0, 0xc0, 0xa8, 0, 1, 0xc0, 0xa8, 0, 0xc7 };
	CHECK(inet_csum(ck, 20) == 0xb861, "inet_csum %04x", inet_csum(ck, 20));

	/* H.263 picture start and type (PTYPE bit 9 of the type field: 0 = INTRA) */
	unsigned char pic[12] = { 0, 0, 0x80, 0x02, 0x08, 0, 0, 0, 0, 0, 0, 0 };   /* PSC, TR 0, PTYPE: QCIF (010), I */
	CHECK(h263_intra(pic, 12), "intra picture");
	pic[4] = 0x0a;   /* picture coding type bit set: INTER */
	CHECK(!h263_intra(pic, 12), "inter picture");

	/* RTP depacketizing: two packets, the second starts inside the last byte of the first (sbit/ebit) */
	h263_reset();
	long before = ST.v_frames;
	unsigned char a[4 + 10] = { 0x03, 0, 0, 0, 0, 0, 0x80, 0x02, 0x08, 1, 2, 3, 4, 0xf0 };   /* mode A, ebit 3 */
	unsigned char b[4 + 3] = { 0x28, 0, 0, 0, 0x07, 5, 6 };                                     /* mode A, sbit 5 */
	h263_rtp(a, sizeof a, 100, 9000, 0);
	h263_rtp(b, sizeof b, 101, 9000, 1);
	CHECK(ST.v_frames == before + 1, "one picture from two packets");
	long bad = ST.v_bad;
	h263_rtp(a, sizeof a, 200, 12000, 0);
	h263_rtp(b, sizeof b, 202, 12000, 1);   /* a packet missing */
	CHECK(ST.v_bad == bad + 1, "a gap spoils the picture");

	/* config lines: the Perl rule ^\s*([A-Z_]+)=("?)([^"#\s]*)\2 */
	char path[] = "/tmp/lancap-unit-XXXXXX";
	int fd = mkstemp(path);
	const char *txt = "A=1\n  B=\"two\"\nC=\"has space\"\nD=x#comment\nlower=1\nE=\"unclosed\nF=\nA=3\n";
	CHECK(fd >= 0 && write(fd, txt, strlen(txt)) == (ssize_t)strlen(txt), "temp file");
	close(fd);
	static struct conf c;   /* kept: the process ends right after */
	conf_load(&c, path);
	unlink(path);
	CHECK(!strcmp(conf_get(&c, "A"), "3") && !strcmp(conf_get(&c, "B"), "two") && !strcmp(conf_get(&c, "C"), "") && !strcmp(conf_get(&c, "D"), "x") &&
		      !conf_get(&c, "lower") && !strcmp(conf_get(&c, "F"), ""),
	      "conf rules");
	const char *e = conf_get(&c, "E");
	CHECK(e && !strcmp(e, ""), "E=\"unclosed reads as %s", e ? e : "(none)");
	CHECK(perl_num("12abc") == 12 && perl_num(" -3") == -3 && perl_num("") == 0 && perl_num("1.9") == 1, "perl_num");
}

/* TCP stream in sequence order (common/tstream.c): the cases of the corner suite and a random shuffle */
static int any_tpkt(const unsigned char *p, int len) { return len >= 1 && p[0] == 3 && (len < 2 || p[1] == 0); }
static void t_tstream(void)
{
	unsigned char m[100];
	for (int i = 0; i < 100; i++)
		m[i] = (unsigned char)(i ? 0x40 + i : 3);
	m[1] = 0;
	struct tstream s;
	struct buf o = { 0 };
	/* in order, then repeat, then overlap */
	memset(&s, 0, sizeof s);
	ts_push(&s, 1000, m, 30, any_tpkt, &o);
	ts_push(&s, 1000, m, 30, any_tpkt, &o);
	ts_push(&s, 1010, m + 10, 50, any_tpkt, &o);
	ts_push(&s, 1060, m + 60, 40, any_tpkt, &o);
	CHECK(o.len == 100 && !memcmp(BUF_D(&o), m, 100), "tstream: repeat and overlap cut (%zu)", o.len);
	ts_free(&s); buf_clear(&o);
	/* second piece first */
	memset(&s, 0, sizeof s);
	ts_push(&s, 5000 + 40, m + 40, 60, any_tpkt, &o);
	CHECK(o.len == 0, "tstream: a later piece waits");
	ts_push(&s, 5000, m, 40, any_tpkt, &o);
	CHECK(o.len == 100 && !memcmp(BUF_D(&o), m, 100), "tstream: reordered pieces joined");
	ts_free(&s); buf_clear(&o);
	/* the first piece lost, then the whole again; around the sequence wrap */
	memset(&s, 0, sizeof s);
	ts_push(&s, 0xffffffe0u + 40, m + 40, 60, any_tpkt, &o);
	ts_push(&s, 0xffffffe0u, m, 100, any_tpkt, &o);
	CHECK(o.len == 100 && !memcmp(BUF_D(&o), m, 100), "tstream: first piece lost, whole again (wrap)");
	ts_free(&s); buf_clear(&o);
	/* random shuffles with duplicates */
	unsigned r = 12345;
	int good = 1;
	for (int k = 0; k < 500 && good; k++) {
		int cut[12], n = 0, at = 0;
		while (at < 100) {
			r = r * 1103515245u + 12345u;
			int l = 1 + (int)(r >> 16) % 30;
			if (at + l > 100)
				l = 100 - at;
			cut[n++] = at;
			at += l;
			if (n == 11)
				break;
		}
		cut[n] = at < 100 ? 100 : at;
		if (at < 100)
			cut[n] = 100;
		int ord[12];
		for (int i = 0; i < n; i++)
			ord[i] = i;
		for (int i = n - 1; i > 0; i--) {
			r = r * 1103515245u + 12345u;
			int j = (int)(r >> 16) % (i + 1), t = ord[i];
			ord[i] = ord[j];
			ord[j] = t;
		}
		memset(&s, 0, sizeof s);
		uint32_t base = r;
		for (int i = 0; i < n; i++) {
			int a = cut[ord[i]], b = cut[ord[i] + 1];
			ts_push(&s, base + (uint32_t)a, m + a, b - a, any_tpkt, &o);
			if (i & 1)
				ts_push(&s, base + (uint32_t)a, m + a, b - a, any_tpkt, &o);
		}
		good = o.len == 100 && !memcmp(BUF_D(&o), m, 100);
		ts_free(&s);
		buf_clear(&o);
	}
	CHECK(good, "tstream: 500 shuffled segmentations with repeats");
	/* a gap that never fills: starts again at a kept TPKT start */
	memset(&s, 0, sizeof s);
	ts_push(&s, 100, m, 10, any_tpkt, &o);
	int last = 0;
	for (int i = 0; i < TS_MAXSEG + 1; i++)
		last = ts_push(&s, 200 + (uint32_t)i * 100, m, 10, any_tpkt, &o);
	CHECK(last == -1 && s.anchored, "tstream: a gap that never fills starts again");
	ts_free(&s);
	buf_free(&o);
}

/* Page parsers and the EUC-KR text (events/pparse.c, events/euckr.c): synthetic pages with the structure of the
 * captured ones (made-up values and titles; the EUC-KR words are the page's labels) */
#define U_EQ(buf, s) ((buf).len == strlen(s) && !memcmp(BUF_D(&(buf)), s, strlen(s)))
static void t_pages(void)
{
	struct buf o = { 0 };
	/* EUC-KR -> UTF-8 */
	euckr_to_utf8((const unsigned char *)"A\xb0\xa1" "B", 4, &o);
	CHECK(U_EQ(o, "A\xea\xb0\x80" "B"), "ga");
	buf_clear(&o);
	euckr_to_utf8((const unsigned char *)"\xa7\xa9\x81\x41", 4, &o);   /* m3 sign, a CP949 extension syllable */
	CHECK(U_EQ(o, "\xe3\x8e\xa5\xea\xb0\x82"), "m3 + U+AC02");
	buf_clear(&o);
	euckr_to_utf8((const unsigned char *)"\xff\x41\xb0", 3, &o);   /* no lead byte; a lead at the very end */
	CHECK(U_EQ(o, "?A?"), "bad bytes: %.*s", (int)o.len, BUF_D(&o));
	buf_clear(&o);
	euckr_to_utf8((const unsigned char *)"\xb0\x20", 2, &o);   /* a lead byte with a trail that is no trail */
	CHECK(U_EQ(o, "? "), "lead + space");
	/* cleaning */
	char c1[] = "  a|b\x01" "c \t d\r\n\xc2\x85" "e\xe2\x80\xa8" "f\xe2\x80\xa9 \xc2\xa0 g  ";
	size_t cl = text_clean(c1);
	CHECK(!strcmp(c1, "a b c d e f g") && cl == 13, "clean: [%s]", c1);
	char c2[] = "\xff\xea\xb0\x80\xea\xb0";   /* a stray byte, a syllable, a cut syllable */
	text_clean(c2);
	CHECK(!strcmp(c2, "?\xea\xb0\x80??"), "clean broken utf-8: [%s]", c2);
	/* pieces on character boundaries */
	const char *g3 = "\xea\xb0\x80\xeb\x82\x98\xeb\x8b\xa4";   /* three syllables, 9 bytes */
	size_t pos = 0, a = utf8_piece(g3, 9, &pos, 7), b = utf8_piece(g3, 9, &pos, 7), z = utf8_piece(g3, 9, &pos, 7);
	CHECK(a == 6 && b == 3 && z == 0 && pos == 9, "pieces %zu %zu %zu", a, b, z);
	/* HTTP */
	struct http_resp r = { 0 };
	const char *h1 = "HTTP/1.1 200 OK\r\nContent-Type: text/html;charset=euc-kr\r\nContent-Length: 5\r\nSet-Cookie: JSESSIONID=ABC123; Path=/seoulapp\r\n\r\nhel";
	CHECK(http_parse((const unsigned char *)h1, strlen(h1), 0, &r) == 0, "content-length: not yet");
	CHECK(http_parse((const unsigned char *)h1, strlen(h1), 1, &r) == -1, "content-length: closed early");
	char h2[300];
	snprintf(h2, sizeof h2, "%slo", h1);
	CHECK(http_parse((const unsigned char *)h2, strlen(h2), 0, &r) == 1 && r.status == 200 && U_EQ(r.body, "hello") &&
	      !strcmp(r.cookie, "ABC123"), "content-length: whole");
	const char *h3 = "HTTP/1.1 500 \r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n4\r\nwiki\r\n5;x=1\r\npedia\r\n0\r\n\r\n";
	for (size_t cut = 0; cut < strlen(h3); cut++) {   /* every split point: never complete early, never wrong */
		int k = http_parse((const unsigned char *)h3, cut, 0, &r);
		if (k != 0) {
			CHECK(0, "chunked cut at %zu: %d", cut, k);
			break;
		}
	}
	CHECK(http_parse((const unsigned char *)h3, strlen(h3), 0, &r) == 1 && r.status == 500 && U_EQ(r.body, "wikipedia") && !r.cookie[0],
	      "chunked 500");
	const char *h4 = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\nxx\r\n0\r\n\r\n";
	CHECK(http_parse((const unsigned char *)h4, strlen(h4), 0, &r) == -1, "chunk size garbage");
	const char *h5 = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nwikiXX0\r\n\r\n";
	CHECK(http_parse((const unsigned char *)h5, strlen(h5), 0, &r) == -1, "chunk without its CRLF");
	const char *h6 = "HTTP/1.1 200 OK\r\nContent-Length: 999999999\r\n\r\n";
	CHECK(http_parse((const unsigned char *)h6, strlen(h6), 0, &r) == -1, "too big");
	const char *h7 = "SSH-2.0-x\r\n\r\n";
	CHECK(http_parse((const unsigned char *)h7, strlen(h7), 0, &r) == -1, "not http");
	const char *h8 = "HTTP/1.1 200 OK\r\nServer: x\r\n\r\nall of it";
	CHECK(http_parse((const unsigned char *)h8, strlen(h8), 0, &r) == 0, "no length: until closed");
	CHECK(http_parse((const unsigned char *)h8, strlen(h8), 1, &r) == 1 && U_EQ(r.body, "all of it"), "no length: closed");
	http_resp_free(&r);
	/* energy.do */
#define TDV(v) "<td width=\"50%\" bgcolor=\"#CDDDF9\" align=\"right\" style=\"padding-right:5px;\">" v "&nbsp;</td>\r\n"
#define ROW(a, b) "<tr>\r\n" TDV(a) TDV(b) "</tr>\r\n"
	const char *E1 = "<html><head><title>x</title><script>var a='<td>1 kWh</td>';</script></head><body>"
			 "<table><tr><td width=\"50%\" align=\"center\">\xbb\xe7\xbf\xeb\xb7\xae</td>"
			 "<td width=\"50%\" align=\"center\">\xb0\xcb\xc4\xa7\xb7\xae</td></tr>\r\n"
			 ROW("12.5 kWh", "1000.5 kWh") ROW("0.7 ton", "57.3 ton") ROW("3 \xa7\xa9", "1345.6 \xa7\xa9")
			 ROW("3.6 ton", "1027.9 ton") ROW("0 ton", "24.58 ton") "</table>"
			 "<table><tr><td>2026</td><td>\xb3\xe2</td><td>12</td><td>\xbf\xf9</td></tr></table></body></html>";
	struct energy e;
	CHECK(energy_parse((const unsigned char *)E1, strlen(E1), &e) == 0 && e.year == 2026 && e.month == 12 && e.n == 5 &&
	      !strcmp(e.use[0], "12.5") && !strcmp(e.meter[0], "1000.5") && !strcmp(e.use[2], "3") && !strcmp(e.meter[2], "1345.6") &&
	      !strcmp(e.use[4], "0") && !strcmp(e.meter[4], "24.58"), "energy: E %s/%s T %s/%s %d-%d n%d", e.use[0], e.meter[0], e.use[4],
	      e.meter[4], e.year, e.month, e.n);
	const char *E2 = "<table><tr><td>\xbb\xe7\xbf\xeb\xb7\xae</td><td>\xb0\xcb\xc4\xa7\xb7\xae</td></tr>"
			 ROW("12.5 kWh", "1000.5 kWh") ROW("", "") ROW(" kWh", "") ROW("3.6 ton", "1027.9 ton") ROW("", "24.58 ton") "</table>"
			 "2026 \xb3\xe2 5 \xbf\xf9";
	CHECK(energy_parse((const unsigned char *)E2, strlen(E2), &e) == -1, "energy: a unit without a value is no number");
	const char *E3 = "<table><tr><td>\xbb\xe7\xbf\xeb\xb7\xae</td><td>\xb0\xcb\xc4\xa7\xb7\xae</td></tr>"
			 ROW("12.5 kWh", "1000.5 kWh") ROW("", "") ROW("", "") ROW("3.6 ton", "1027.9 ton") ROW("", "24.58 ton") "</table>"
			 "2026 \xb3\xe2 5 \xbf\xf9";
	CHECK(energy_parse((const unsigned char *)E3, strlen(E3), &e) == 0 && e.n == 3 && !e.use[1][0] && !e.meter[2][0] &&
	      !e.use[4][0] && !strcmp(e.meter[4], "24.58") && e.month == 5, "energy: missing values n=%d", e.n);
	const char *E4 = "<table><tr><td>\xbb\xe7\xbf\xeb\xb7\xae</td><td>\xb0\xcb\xc4\xa7\xb7\xae</td></tr>"
			 ROW("1,2 kWh", "1000.5 kWh") ROW("", "") ROW("", "") ROW("", "") ROW("", "") "</table>2026 \xb3\xe2 5 \xbf\xf9";
	CHECK(energy_parse((const unsigned char *)E4, strlen(E4), &e) == -1, "energy: 1,2 is no number");
	CHECK(energy_parse((const unsigned char *)"<html>500</html>", 16, &e) == -1, "energy: an error page");
	const char *E5 = "<table><tr><td>\xbb\xe7\xbf\xeb\xb7\xae</td><td>\xb0\xcb\xc4\xa7\xb7\xae</td></tr>" ROW("1 kWh", "2 kWh") "</table>";
	CHECK(energy_parse((const unsigned char *)E5, strlen(E5), &e) == -1, "energy: cut short");
	/* notice lists */
#define NROW(date, seq, title) "<tr><td width=\"18\" height=\"38\"></td><td width=\"78\" height=\"38\" align=\"left\">" date "</td>" \
	"<td width=\"240\" height=\"38\" align=\"left\" style=\"cursor: pointer\">&nbsp;<img src=\"/x/icon.jpg\">&nbsp;<a style=\"text-decoration: none;\" " \
	"href=\"javascript:noticeAction('" seq "');\">" title "</a></td><td width=\"60\" align=\"center\">\xb0\xa1..</td></tr>\r\n"
	const char *L1 = "<script>function noticeAction(noticeSeq){ if(noticeSeq != '0'){} }</script>"
			 "<input type=\"hidden\" name=\"pageNum\" value=\"1\"/><input type=\"hidden\" name=\"totalPageNum\" value=\"2\"/><table>"
			 NROW("26-12-01", "0", "\xb0\xa1\xb3\xaa/\xb4\xd9 &amp; \xb6\xf3..") NROW("26-11-30", "1234", "B  C") "</table>";
	struct notice_list nl;
	memset(&nl, 0, sizeof nl);
	CHECK(notice_list_parse((const unsigned char *)L1, strlen(L1), &nl) == 0 && nl.n == 2 && nl.page == 1 && nl.pages == 2 &&
	      !strcmp(nl.row[0].seq, "0") && !strcmp(nl.row[0].date, "2026-12-01") && U_EQ(nl.row[0].title, "\xb0\xa1\xb3\xaa/\xb4\xd9 & \xb6\xf3..") &&
	      !strcmp(nl.row[1].seq, "1234") && !strcmp(nl.row[1].date, "2026-11-30") && U_EQ(nl.row[1].title, "B C"),
	      "list: n%d %s %s", nl.n, nl.row[0].date, nl.row[1].seq);
	const char *L2 = "<input type=\"hidden\" name=\"pageNum\" value=\"1\"/><input type=\"hidden\" name=\"totalPageNum\" value=\"0\"/><table></table>";
	CHECK(notice_list_parse((const unsigned char *)L2, strlen(L2), &nl) == 0 && nl.n == 0, "list: empty");
	CHECK(notice_list_parse((const unsigned char *)"<html>error</html>", 18, &nl) == -1, "list: not a list");
	notice_list_free(&nl);
	/* the detail page and its content */
	const char *D1 = "<body><table><tr><td colspan=\"4\" width=\"366\" height=\"4\"></td></tr><tr><td colspan=\"4\" width=\"366\" height=\"34\" "
			 "align=\"center\">\xb0\xa1\xb3\xaa \xb4\xd9</td></tr><tr><td width=\"20\"></td><td width=\"163\">26-12-01</td>"
			 "<td>\xb0\xa1</td></tr></table><td align=\"center\"><iframe id=\"contentFrame\" "
			 "src=\"/seoulapp/ezon_v2/8070/notice.do?method=ezon_v2.w_8070.notice.UserDetailContent\" frameborder=\"0\"></iframe></td>"
			 "<a href=\"javascript:userInfo();\">x</a></body>";
	struct buf t = { 0 };
	char date[11], src[200];
	CHECK(notice_detail_parse((const unsigned char *)D1, strlen(D1), &t, date, src, sizeof src) == 0 && U_EQ(t, "\xb0\xa1\xb3\xaa \xb4\xd9") &&
	      !strcmp(date, "2026-12-01") && !strcmp(src, "/seoulapp/ezon_v2/8070/notice.do?method=ezon_v2.w_8070.notice.UserDetailContent"),
	      "detail: [%s] [%s]", date, src);
	const char *D2 = "<td colspan=\"4\">T</td><iframe src=\"http://elsewhere/seoulapp/ezon_v2/8070/notice/x\"></iframe>";
	CHECK(notice_detail_parse((const unsigned char *)D2, strlen(D2), &t, date, src, sizeof src) == 0 && !src[0], "detail: elsewhere");
	const char *D3 = "<td colspan=\"4\">T</td><iframe src=\"/seoulapp/ezon_v2/8070/notice/../../user.do\"></iframe>";
	CHECK(notice_detail_parse((const unsigned char *)D3, strlen(D3), &t, date, src, sizeof src) == 0 && !src[0], "detail: ..");
	const char *D4 = "<td colspan=\"4\">T</td><iframe src=\"/seoulapp/ezon_v2/8070/vote.do\"></iframe>";
	CHECK(notice_detail_parse((const unsigned char *)D4, strlen(D4), &t, date, src, sizeof src) == 0 && !src[0], "detail: not notice");
	const char *C1 = "<html><head><style>td{}</style></head><body leftmargin=\"0\"><form><table><tr><td>\xb0\xa1 1.<br>2. &lt;x&gt;"
			 "</td></tr></table></form></body></HTML>";
	CHECK(notice_content_parse((const unsigned char *)C1, strlen(C1), &t) == 0 && U_EQ(t, "\xb0\xa1 1. 2. <x>"), "content: [%.*s]",
	      (int)t.len, BUF_D(&t));
	buf_free(&t);
	buf_free(&o);
	CHECK(is_number("0") && is_number("-1.25") && !is_number("1.") && !is_number(".5") && !is_number("") && !is_number("1e3"), "is_number");
}

/* ---- the RS485 bus: packets out of a byte stream, the commands a pad may send ---- */
static unsigned char rs_got[32][RS_PKT_MAX];
static int rs_len[32], rs_n;

static void rs_pkt(void *ctx, const unsigned char *p, int n)
{
	(void)ctx;
	if (rs_n < 32) {
		memcpy(rs_got[rs_n], p, (size_t)n);
		rs_len[rs_n++] = n;
	}
}

static int rs_put(unsigned char *o, int n, ...)
{
	va_list ap;
	unsigned char x = 0;
	va_start(ap, n);
	for (int i = 0; i < n; i++) {
		o[i] = (unsigned char)va_arg(ap, int);
		x ^= o[i];
	}
	va_end(ap);
	o[n] = x & 0x7f;
	return n + 1;
}

/* the store's file and its copy: every way one or both can be wrong */
static long es_size(const char *p)
{
	FILE *f = fopen(p, "rb");
	long n = -1;
	if (f) {
		fseek(f, 0, SEEK_END);
		n = ftell(f);
		fclose(f);
	}
	return n;
}

static void es_flip(const char *p, long at)
{
	FILE *f = fopen(p, "r+b");
	int c;
	if (!f)
		return;
	fseek(f, at, SEEK_SET);
	c = fgetc(f);
	fseek(f, at, SEEK_SET);
	fputc(c ^ 0x10, f);
	fclose(f);
}

static void es_cut(const char *p, long n)
{
	if (truncate(p, n) != 0)
		perror("truncate");
}

static int es_same(const char *a, const char *b)
{
	char x[4096], y[4096];
	FILE *f = fopen(a, "rb"), *g = fopen(b, "rb");
	size_t n = f ? fread(x, 1, sizeof x, f) : 0, m = g ? fread(y, 1, sizeof y, g) : 0;
	if (f)
		fclose(f);
	if (g)
		fclose(g);
	return f && g && n == m && n > 0 && !memcmp(x, y, n);
}

static void es_open(const char *p, int *months, long *days)
{
	estore_close();
	estore_init(p, 0);
	*months = estore_months();
	*days = estore_days();
}

/* a first start hands over the 62 days the pages file holds: every one is kept (8 were, before) */
static void es_many(void)
{
	char p[128], v[5][16];
	int m;
	long d;
	snprintf(p, sizeof p, "/tmp/lancap-unit-esm-%d.bin", (int)getpid());
	unlink(p);
	es_open(p, &m, &d);
	for (int k = 0; k < 5; k++)
		snprintf(v[k], sizeof v[k], "%d.5", k);
	for (int i = 0; i < 62; i++)
		estore_day_put(20251001 + (i / 31) * 100 + i % 31, v);
	CHECK(estore_days() == 62, "estore: 62 days waiting at once (%ld)", estore_days());
	estore_flush();
	es_open(p, &m, &d);
	CHECK(d == 62, "estore: 62 days on flash after one write (%ld)", d);
	estore_close();
	unlink(p);
	char b[150];
	snprintf(b, sizeof b, "%s.bak", p);
	unlink(b);
}

static void es_files(void)
{
	char p[128], bak[140], cmd[300];
	struct energy e, g;
	char v[5][16];
	int m, fin;
	long d;
	snprintf(p, sizeof p, "/tmp/lancap-unit-es-%d.bin", (int)getpid());
	snprintf(bak, sizeof bak, "%s.bak", p);
	unlink(p);
	unlink(bak);
	es_open(p, &m, &d);
	CHECK(m == 0 && d == 0, "estore: a new store is empty");
	memset(&e, 0, sizeof e);
	for (int k = 0; k < 5; k++) {
		snprintf(e.use[k], sizeof e.use[k], "%d.5", 10 + k);
		snprintf(e.meter[k], sizeof e.meter[k], "%d.25", 1000 + k);
		snprintf(v[k], sizeof v[k], "%d.25", 1000 + k);
	}
	estore_month_put(202510, &e, 20251105);
	estore_month_put(202511, &e, 20251130);
	estore_day_put(20251129, v);
	estore_day_put(20251130, v);
	estore_flush();
	CHECK(!estore_dirty() && es_size(p) == 32 + 2 * 96 + 2 * 48 && es_same(p, bak), "estore: written, and the copy is the same file (%ld B)", es_size(p));
	CHECK(estore_check() == 1, "estore: the check finds both right");
	es_open(p, &m, &d);
	CHECK(m == 2 && d == 2 && estore_month_get(202510, &g, &fin) && fin == 1 && !strcmp(g.meter[4], "1004.25") && estore_month_get(202511, &g, &fin) && fin == 0,
	      "estore: read again: 2 months (one final), 2 days");
	long sz = es_size(p);
	/* one byte wrong in the file: every place of it, the copy puts it right */
	int ok = 1;
	for (long at = 0; at < sz; at += 7) {
		es_flip(p, at);
		es_open(p, &m, &d);
		ok &= m == 2 && d == 2 && es_same(p, bak) && estore_check() == 1;
	}
	CHECK(ok, "estore: a wrong byte anywhere in the file: read from the copy and the file restored");
	ok = 1;
	for (long at = 0; at < sz; at += 7) {
		es_flip(bak, at);
		es_open(p, &m, &d);
		ok &= m == 2 && d == 2 && es_same(p, bak);
	}
	CHECK(ok, "estore: a wrong byte anywhere in the copy: the copy written again");
	/* cut short, empty, gone */
	es_cut(p, sz - 5);
	es_open(p, &m, &d);
	CHECK(m == 2 && d == 2 && es_same(p, bak), "estore: the file cut short: restored");
	es_cut(p, 0);
	es_open(p, &m, &d);
	CHECK(m == 2 && d == 2 && es_same(p, bak), "estore: the file empty: restored");
	unlink(p);
	es_open(p, &m, &d);
	CHECK(m == 2 && d == 2 && es_same(p, bak), "estore: the file gone: restored");
	unlink(bak);
	es_open(p, &m, &d);
	CHECK(m == 2 && d == 2 && es_same(p, bak), "estore: the copy gone: written again");
	/* the power went between the two writes: the file is the newer one */
	snprintf(cmd, sizeof cmd, "cp %s %s.old", p, p);
	CHECK(system(cmd) == 0, "estore: (a copy for the next case)");
	estore_day_put(20251201, v);
	estore_month_put(202511, &e, 20251201);
	estore_flush();
	snprintf(cmd, sizeof cmd, "cp %s.old %s", p, bak);
	CHECK(system(cmd) == 0 && !es_same(p, bak), "estore: (the copy is the older state)");
	es_open(p, &m, &d);
	CHECK(m == 2 && d == 3 && es_same(p, bak) && estore_month_get(202511, &g, &fin) && fin == 1, "estore: an older copy: the file wins, the copy follows");
	/* damaged while running: found by the check, and a write that follows keeps the days */
	es_flip(p, 40);
	CHECK(estore_check() == 1 && es_same(p, bak), "estore: damaged while running: the check restores it");
	es_flip(p, sz + 10);
	estore_day_put(20251202, v);
	estore_flush();
	es_open(p, &m, &d);
	CHECK(m == 2 && d == 4 && es_same(p, bak), "estore: the file damaged before a write: the days come from the copy (%ld days)", d);
	/* both wrong: nothing invented; what RAM holds is written again */
	es_flip(p, 50);
	es_flip(bak, 60);
	CHECK(estore_check() == 0 && estore_dirty(), "estore: both damaged while running: to be written from memory");
	estore_flush();
	es_open(p, &m, &d);
	CHECK(m == 2 && d == 0 && es_same(p, bak) && estore_check() == 1, "estore: then the months are back, the days on flash lost (%d, %ld)", m, d);
	es_flip(p, 50);
	es_flip(bak, 60);
	es_open(p, &m, &d);
	CHECK(m == 0 && d == 0, "estore: both damaged at the start: started anew");
	estore_close();
	unlink(p);
	unlink(bak);
	snprintf(cmd, sizeof cmd, "%s.old", p);
	unlink(cmd);
}

static void t_estore(void)
{
	static const char *v[] = { "0", "0.0", "183.4", "43210.5", "24.58", "1027.90", "-3.25", "-7", "0.007", "123456789012.25", "00012.50" };
	char o[32];
	for (size_t i = 0; i < sizeof v / sizeof *v; i++) {
		estore_dec(estore_enc(v[i]), o, sizeof o);
		const char *want = !strcmp(v[i], "00012.50") ? "12.50" : v[i];
		CHECK(!strcmp(o, want), "estore: %s comes back as %s", v[i], o);
	}
	static const char *none[] = { "", "-", "1,5", "abc", "1.2.3", "." };
	for (size_t i = 0; i < sizeof none / sizeof *none; i++) {
		estore_dec(estore_enc(none[i]), o, sizeof o);
		CHECK(!o[0], "estore: \"%s\" is no value (%s)", none[i], o);
	}
	CHECK(estore_enc("0") / 16 == 0 && estore_enc("0.00") / 16 == 0 && estore_enc("0.1") / 16 != 0, "estore: zero is told from a value");
	es_files();
	es_many();
}

static void t_rsbus(void)
{
	struct rsbus b;
	unsigned char s[128];
	int n = 0;
	memset(&b, 0, sizeof b);
	b.pkt = rs_pkt;
	n += rs_put(s + n, 7, 0xae, 0x7c, 1, 0, 0, 0, 0);
	n += rs_put(s + n, 7, 0xb0, 0x7c, 1, 1, 24, 22, 0xff);
	n += rs_put(s + n, 3, 0xab, 0x41, 0);
	n += rs_put(s + n, 3, 0xb0, 0x41, 1);
	n += rs_put(s + n, 9, 0xc6, 0x4a, 1, 0, 0, 0, 0, 0, 0);          /* outlet: 10 bytes by its head */
	n += rs_put(s + n, 9, 0xb0, 0x4a, 1, 1, 0, 0x12, 0x34, 0, 0);    /* its reply: 10 by the query before it */
	n += rs_put(s + n, 5, 0xc2, 0x4e, 0, 0, 0);
	n += rs_put(s + n, 5, 0xb0, 0x4e, 3, 0, 0);
	n += rs_put(s + n, 3, 0xaa, 0x6f, 0);
	n += rs_put(s + n, 6, 0xb0, 0x6f, 1, 2, 3, 4);                   /* meter reply: 7 */
	n += rs_put(s + n, 3, 0xac, 0x5a, 0);                             /* a scan nobody answers */
	for (int i = 0; i < n; i++)
		rsbus_feed(&b, s + i, 1);   /* byte by byte, as a serial port hands them over */
	CHECK(rs_n == 10 && b.len == 4 && b.bad == 0, "ten packets, the last waits for its end (%d, %d left, %lu bad)", rs_n, b.len, b.bad);
	rsbus_idle(&b);
	CHECK(rs_n == 11 && b.len == 0 && rs_len[10] == 4 && rs_got[10][0] == 0xac, "the line went quiet: the last one too");
	static const int want[] = { 8, 8, 4, 4, 10, 10, 6, 6, 4, 7, 4 };
	int same = 1;
	for (int i = 0; i < 11; i++)
		same &= rs_len[i] == want[i] && rsbus_sum_ok(rs_got[i], rs_len[i]);
	CHECK(same, "each with its length and a right checksum");
	CHECK(b.qh == 0xac && b.qc == 0x5a && b.packets == 11, "the last wallpad packet is remembered");
	/* noise: low bytes, a packet with a wrong checksum, then a good one */
	rs_n = 0;
	n = 0;
	s[n++] = 0x11;
	s[n++] = 0x22;
	n += rs_put(s + n, 7, 0xae, 0x7c, 2, 0, 0, 0, 0);
	s[n - 1] ^= 0x01;
	n += rs_put(s + n, 3, 0xab, 0x41, 0);
	n += rs_put(s + n, 3, 0xb0, 0x41, 1);
	rsbus_feed(&b, s, (size_t)n);
	rsbus_idle(&b);
	CHECK(rs_n >= 1 && rs_len[rs_n - 1] == 4 && rs_got[rs_n - 1][0] == 0xb0 && b.bad >= 2 && b.len == 0, "noise is counted and the stream is found again (%d packets, %lu bad)", rs_n, b.bad);
	/* a stream of nothing but noise never grows */
	memset(s, 0x80, sizeof s);
	for (int i = 0; i < 40; i++)
		rsbus_feed(&b, s, sizeof s);
	rsbus_idle(&b);
	CHECK(b.len < (int)sizeof b.buf, "noise does not fill the buffer (%d)", b.len);
	/* a packet that lost a byte (parity error): after the quiet it is dropped and counted, not kept (it made the loop
	 * wake every 1 ms until the next byte) */
	n = rs_put(s, 7, 0xae, 0x7c, 2, 0, 0, 0, 0);
	unsigned long bad0 = b.bad;
	rsbus_feed(&b, s, (size_t)n - 2);
	rsbus_idle(&b);
	CHECK(b.len == 0 && b.bad == bad0 + (unsigned long)n - 2, "a packet cut short is dropped after the quiet (%d left, %lu bad)", b.len, b.bad - bad0);
	/* the commands a pad may send */
	struct rs_cmd ci;
	static const struct { const char *hex; int ok; } C[] = {
		{ "ab7800", 1 }, { "ab7801", 0 }, { "ab4100", 0 },
		{ "ae7d0101000000", 1 }, { "ae7d0800000000", 1 }, { "ae7d0001000000", 0 }, { "ae7d0901000000", 0 }, { "ae7d0102000000", 0 }, { "ae7d0101000001", 0 },
		{ "ae7f010a000000", 1 }, { "ae7f081e000000", 1 }, { "ae7f0109000000", 0 }, { "ae7f011f000000", 0 }, { "ae7f0114", 0 },
		{ "ac7a0101", 1 }, { "ac7a0000", 1 }, { "ac7a0001", 0 }, { "ac7a0901", 0 }, { "ac7a0102", 0 },
		{ "c66e010100000000 00", 0 }, { "c66e01010000000000", 1 }, { "c66e09010000000000", 0 }, { "c66e01010000000001", 0 },
		{ "c24f010000", 1 }, { "c24f060000", 1 }, { "c24f000000", 0 }, { "c24f070000", 0 }, { "c24f010100", 0 },
		{ "ad2f00", 0 }, { "ad4100", 0 }, { "cc0100", 0 }, { "a13b00", 0 }, { "a55a00", 0 }, { "b07c01", 0 }, { "aa6f00", 0 }, { "ae7c01000000 00", 0 }, { "ae5a00", 0 },
	};
	int bad = 0;
	for (size_t i = 0; i < sizeof C / sizeof *C; i++) {
		unsigned char p[16];
		size_t hl = strlen(C[i].hex);
		long k = hl % 2 || hl > 32 ? -1 : hex_dec(C[i].hex, hl, p);
		int got = k > 0 && rsbus_cmd_ok(p, (int)k, &ci);
		if (got != C[i].ok) {
			bad++;
			printf("  rs command %s: %d, wanted %d\n", C[i].hex, got, C[i].ok);
		}
	}
	CHECK(!bad, "only the approved commands pass (%d wrong of %zu)", bad, sizeof C / sizeof *C);
	unsigned char p[8] = { 0xae, 0x7f, 3, 21, 0, 0, 0 };
	CHECK(rsbus_cmd_ok(p, 7, &ci) && ci.r1 == 0x7f && ci.grp == 3 && ci.target == 3 && rsbus_sum(p, 7) == ((0xae ^ 0x7f ^ 3 ^ 21) & 0x7f), "the reply that confirms it and the checksum");
}

int main(int argc, char **argv)
{
	if (argc >= 2 && !strcmp(argv[1], "filters")) {
		for (int i = 0; i < NFL; i++)
			printf("%s|%s\n", FL[i].name, FL[i].expr);
		return 0;
	}
	if (argc < 3 || strcmp(argv[1], "run"))
		return 2;
	log_init("unit");
	t_sha();
	t_seal();
	t_bpf(argv[2]);
	t_merge();
	t_tpl(argv[2]);
	t_parse();
	t_tstream();
	t_pages();
	t_rsbus();
	t_estore();
	printf("%d checks, %d failed\n", checks, fails);
	return fails ? 1 : 0;
}
