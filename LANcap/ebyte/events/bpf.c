/* Classic BPF builder and interpreter (see bpf.h). The primitives follow libpcap's code generation (gencode.c) for
 * Ethernet: "tcp port N" = IPv6 (next header tcp, ports at 54/56) or IPv4 (protocol tcp, not a later fragment, ports
 * after the IPv4 header), "tcp[tcpflags]" = IPv4 only, "host" without a protocol = ip, arp or rarp. */
#include "bpf.h"
#include <stdlib.h>
#include <string.h>

enum { BX_AND, BX_OR, BX_NOT, BX_LEAF };

struct bx {
	int t;
	struct bx *a, *b;
	int ind;        /* load relative to the IPv4 header length (X = 4 * ([14] & 15)) */
	int size;       /* BPF_B, BPF_H, BPF_W */
	uint32_t off;
	uint32_t mask;  /* 0 = none */
	int op;         /* BPF_JEQ, BPF_JGT, BPF_JGE, BPF_JSET */
	uint32_t k;
};

static struct bx *node(int t, struct bx *a, struct bx *b)
{
	struct bx *e = calloc(1, sizeof *e);
	if (!e)
		abort();
	e->t = t;
	e->a = a;
	e->b = b;
	return e;
}

static struct bx *leaf(int ind, int size, uint32_t off, uint32_t mask, int op, uint32_t k)
{
	struct bx *e = node(BX_LEAF, NULL, NULL);
	e->ind = ind;
	e->size = size;
	e->off = off;
	e->mask = mask;
	e->op = op;
	e->k = k;
	return e;
}

struct bx *bx_and(struct bx *a, struct bx *b) { return node(BX_AND, a, b); }
struct bx *bx_or(struct bx *a, struct bx *b) { return node(BX_OR, a, b); }
struct bx *bx_not(struct bx *a) { return node(BX_NOT, a, NULL); }

void bx_free(struct bx *e)
{
	if (!e)
		return;
	bx_free(e->a);
	bx_free(e->b);
	free(e);
}

static struct bx *ether(uint32_t t) { return leaf(0, BPF_H, 12, 0, BPF_JEQ, t); }
static struct bx *ip4(void) { return ether(0x0800); }
static struct bx *ip6(void) { return ether(0x86dd); }
static struct bx *ip4proto(uint32_t p) { return bx_and(ip4(), leaf(0, BPF_B, 23, 0, BPF_JEQ, p)); }
static struct bx *ip6nxt(uint32_t p) { return bx_and(ip6(), leaf(0, BPF_B, 20, 0, BPF_JEQ, p)); }
static struct bx *notfrag(void) { return bx_not(leaf(0, BPF_H, 20, 0, BPF_JSET, 0x1fff)); }

struct bx *bx_arp(void) { return ether(0x0806); }
struct bx *bx_icmp(void) { return ip4proto(1); }

static struct bx *proto_abbrev(uint32_t p)   /* tcp / udp: IPv6 (also behind one fragment header) or IPv4 */
{
	struct bx *v6 = bx_and(ip6(), bx_or(leaf(0, BPF_B, 20, 0, BPF_JEQ, p),
					     bx_and(leaf(0, BPF_B, 20, 0, BPF_JEQ, 44), leaf(0, BPF_B, 54, 0, BPF_JEQ, p))));
	return bx_or(v6, ip4proto(p));
}
struct bx *bx_tcp(void) { return proto_abbrev(6); }
struct bx *bx_udp(void) { return proto_abbrev(17); }

/* port tests: v6 at 54 (src) / 56 (dst); v4 after the IPv4 header at 14 / 16 (indexed) */
static struct bx *ports6(int dir, int op_lo, uint32_t lo, uint32_t hi)
{
	struct bx *s = NULL, *d = NULL;
	if (dir != 2)
		s = op_lo == BPF_JEQ ? leaf(0, BPF_H, 54, 0, BPF_JEQ, lo)
				     : bx_and(leaf(0, BPF_H, 54, 0, BPF_JGE, lo), bx_not(leaf(0, BPF_H, 54, 0, BPF_JGT, hi)));
	if (dir != 1)
		d = op_lo == BPF_JEQ ? leaf(0, BPF_H, 56, 0, BPF_JEQ, lo)
				     : bx_and(leaf(0, BPF_H, 56, 0, BPF_JGE, lo), bx_not(leaf(0, BPF_H, 56, 0, BPF_JGT, hi)));
	return s && d ? bx_or(s, d) : s ? s : d;
}

static struct bx *ports4(int dir, int op_lo, uint32_t lo, uint32_t hi)
{
	struct bx *s = NULL, *d = NULL;
	if (dir != 2)
		s = op_lo == BPF_JEQ ? leaf(1, BPF_H, 14, 0, BPF_JEQ, lo)
				     : bx_and(leaf(1, BPF_H, 14, 0, BPF_JGE, lo), bx_not(leaf(1, BPF_H, 14, 0, BPF_JGT, hi)));
	if (dir != 1)
		d = op_lo == BPF_JEQ ? leaf(1, BPF_H, 16, 0, BPF_JEQ, lo)
				     : bx_and(leaf(1, BPF_H, 16, 0, BPF_JGE, lo), bx_not(leaf(1, BPF_H, 16, 0, BPF_JGT, hi)));
	return s && d ? bx_or(s, d) : s ? s : d;
}

static struct bx *tcp_ports(int dir, int op, uint32_t lo, uint32_t hi)
{
	struct bx *v6 = bx_and(ip6nxt(6), ports6(dir, op, lo, hi));
	struct bx *v4 = bx_and(bx_and(ip4proto(6), notfrag()), ports4(dir, op, lo, hi));
	return bx_or(v6, v4);
}

struct bx *bx_tcp_port(int dir, int port) { return tcp_ports(dir, BPF_JEQ, (uint32_t)port, 0); }
struct bx *bx_tcp_portrange(int dir, int lo, int hi) { return tcp_ports(dir, BPF_JGE, (uint32_t)lo, (uint32_t)hi); }

struct bx *bx_port(int port)
{
	uint32_t p = (uint32_t)port;
	struct bx *n6 = bx_or(leaf(0, BPF_B, 20, 0, BPF_JEQ, 132), bx_or(leaf(0, BPF_B, 20, 0, BPF_JEQ, 6), leaf(0, BPF_B, 20, 0, BPF_JEQ, 17)));
	struct bx *n4 = bx_or(leaf(0, BPF_B, 23, 0, BPF_JEQ, 132), bx_or(leaf(0, BPF_B, 23, 0, BPF_JEQ, 6), leaf(0, BPF_B, 23, 0, BPF_JEQ, 17)));
	struct bx *v6 = bx_and(bx_and(ip6(), n6), ports6(0, BPF_JEQ, p, 0));
	struct bx *v4 = bx_and(bx_and(bx_and(ip4(), n4), notfrag()), ports4(0, BPF_JEQ, p, 0));
	return bx_or(v6, v4);
}

/* "tcp [dir] port P and tcp[tcpflags] & mask != 0": tcp[tcpflags] is IPv4 only, so is the whole test. Built as
 * tcpdump's optimizer leaves it (no IPv6 port loads): a load past the end of a short frame ends a classic BPF
 * program with "reject", so a needless load could reject a frame another part of the filter accepts. */
struct bx *bx_tcp_port_flags(int dir, int port, uint8_t mask)
{
	return bx_and(bx_and(bx_and(ip4proto(6), notfrag()), ports4(dir, BPF_JEQ, (uint32_t)port, 0)),
		      leaf(1, BPF_B, 14 + 13, 0, BPF_JSET, mask));
}

struct bx *bx_tcpflags(uint8_t mask)
{
	return bx_and(bx_and(ip4proto(6), notfrag()), leaf(1, BPF_B, 14 + 13, 0, BPF_JSET, mask));
}

struct bx *bx_host(int dir, uint32_t ip)
{
	uint32_t ipo = dir == 2 ? 30 : 26, arpo = dir == 2 ? 38 : 28;
	struct bx *v4, *arp, *rarp;
	if (dir == 0) {   /* src or dst */
		v4 = bx_and(ip4(), bx_or(leaf(0, BPF_W, 26, 0, BPF_JEQ, ip), leaf(0, BPF_W, 30, 0, BPF_JEQ, ip)));
		arp = bx_and(ether(0x0806), bx_or(leaf(0, BPF_W, 28, 0, BPF_JEQ, ip), leaf(0, BPF_W, 38, 0, BPF_JEQ, ip)));
		rarp = bx_and(ether(0x8035), bx_or(leaf(0, BPF_W, 28, 0, BPF_JEQ, ip), leaf(0, BPF_W, 38, 0, BPF_JEQ, ip)));
	} else {
		v4 = bx_and(ip4(), leaf(0, BPF_W, ipo, 0, BPF_JEQ, ip));
		arp = bx_and(ether(0x0806), leaf(0, BPF_W, arpo, 0, BPF_JEQ, ip));
		rarp = bx_and(ether(0x8035), leaf(0, BPF_W, arpo, 0, BPF_JEQ, ip));
	}
	return bx_or(v4, bx_or(arp, rarp));
}

/* ---- compiler: each node jumps to a "true" or a "false" label; labels are placed as the code is laid out ---- */
struct cc {
	struct bpf_prog *p;
	int *lab, nlab;
	int (*fix)[3];   /* instruction, true label, false label */
	int nfix;
	int err;
};

static int newlab(struct cc *c)
{
	int *l = realloc(c->lab, sizeof *l * (size_t)(c->nlab + 1));
	if (!l)
		abort();
	c->lab = l;
	c->lab[c->nlab] = -1;
	return c->nlab++;
}

static void emit(struct cc *c, uint16_t code, uint32_t k)
{
	struct bpf_prog *p = c->p;
	if (p->n == p->cap) {
		p->cap = p->cap ? 2 * p->cap : 64;
		p->ins = realloc(p->ins, sizeof *p->ins * (size_t)p->cap);
		if (!p->ins)
			abort();
	}
	p->ins[p->n].code = code;
	p->ins[p->n].jt = p->ins[p->n].jf = 0;
	p->ins[p->n].k = k;
	p->n++;
}

static void jump(struct cc *c, uint16_t op, uint32_t k, int lt, int lf)
{
	int (*f)[3] = realloc(c->fix, sizeof *f * (size_t)(c->nfix + 1));
	if (!f)
		abort();
	c->fix = f;
	c->fix[c->nfix][0] = c->p->n;
	c->fix[c->nfix][1] = lt;
	c->fix[c->nfix][2] = lf;
	c->nfix++;
	emit(c, BPF_JMP | op | BPF_K, k);
}

static void comp(struct cc *c, const struct bx *e, int lt, int lf)
{
	int m;
	switch (e->t) {
	case BX_AND:
		m = newlab(c);
		comp(c, e->a, m, lf);
		c->lab[m] = c->p->n;
		comp(c, e->b, lt, lf);
		break;
	case BX_OR:
		m = newlab(c);
		comp(c, e->a, lt, m);
		c->lab[m] = c->p->n;
		comp(c, e->b, lt, lf);
		break;
	case BX_NOT:
		comp(c, e->a, lf, lt);
		break;
	default:
		if (e->ind)
			emit(c, BPF_LDX | BPF_B | BPF_MSH, 14);
		emit(c, (uint16_t)(BPF_LD | e->size | (e->ind ? BPF_IND : BPF_ABS)), e->off);
		if (e->mask && e->op != BPF_JSET)
			emit(c, BPF_ALU | BPF_AND | BPF_K, e->mask);
		jump(c, (uint16_t)e->op, e->k, lt, lf);
	}
}

int bpf_compile(const struct bx *e, uint32_t snaplen, struct bpf_prog *out)
{
	struct cc c = { out, NULL, 0, NULL, 0, 0 };
	int acc, rej, i;
	out->ins = NULL;
	out->n = out->cap = 0;
	acc = newlab(&c);
	rej = newlab(&c);
	comp(&c, e, acc, rej);
	c.lab[acc] = out->n;
	emit(&c, BPF_RET | BPF_K, snaplen);
	c.lab[rej] = out->n;
	emit(&c, BPF_RET | BPF_K, 0);
	for (i = 0; i < c.nfix; i++) {
		int at = c.fix[i][0];
		int dt = c.lab[c.fix[i][1]] - at - 1, df = c.lab[c.fix[i][2]] - at - 1;
		if (dt < 0 || dt > 255 || df < 0 || df > 255)
			c.err = 1;
		out->ins[at].jt = (uint8_t)dt;
		out->ins[at].jf = (uint8_t)df;
	}
	free(c.lab);
	free(c.fix);
	if (c.err || out->n > BPF_MAXINSNS) {
		bpf_prog_free(out);
		return -1;
	}
	return 0;
}

void bpf_prog_free(struct bpf_prog *p)
{
	free(p->ins);
	p->ins = NULL;
	p->n = p->cap = 0;
}

/* ---- interpreter (the kernel's classic BPF semantics: a load outside the frame rejects it) ---- */
static int load(const unsigned char *pk, uint32_t len, uint32_t at, int size, uint32_t *v)
{
	uint32_t n = size == BPF_W ? 4 : size == BPF_H ? 2 : 1;
	if (at > len || len - at < n)
		return 0;
	if (n == 4)
		*v = (uint32_t)pk[at] << 24 | (uint32_t)pk[at + 1] << 16 | (uint32_t)pk[at + 2] << 8 | pk[at + 3];
	else if (n == 2)
		*v = (uint32_t)pk[at] << 8 | pk[at + 1];
	else
		*v = pk[at];
	return 1;
}

uint32_t bpf_run(const struct sock_filter *ins, int n, const unsigned char *pk, uint32_t len)
{
	uint32_t A = 0, X = 0, M[BPF_MEMWORDS] = { 0 }, v;
	int pc;
	for (pc = 0; pc < n; pc++) {
		const struct sock_filter *f = &ins[pc];
		uint32_t k = f->k;
		switch (BPF_CLASS(f->code)) {
		case BPF_LD:
			switch (BPF_MODE(f->code)) {
			case BPF_ABS: if (!load(pk, len, k, BPF_SIZE(f->code), &v)) return 0; A = v; break;
			case BPF_IND: if (!load(pk, len, X + k, BPF_SIZE(f->code), &v)) return 0; A = v; break;
			case BPF_IMM: A = k; break;
			case BPF_LEN: A = len; break;
			case BPF_MEM: A = M[k % BPF_MEMWORDS]; break;
			default: return 0;
			}
			break;
		case BPF_LDX:
			switch (BPF_MODE(f->code)) {
			case BPF_IMM: X = k; break;
			case BPF_LEN: X = len; break;
			case BPF_MEM: X = M[k % BPF_MEMWORDS]; break;
			case BPF_MSH: if (!load(pk, len, k, BPF_B, &v)) return 0; X = (v & 0xf) << 2; break;
			default: return 0;
			}
			break;
		case BPF_ST: M[k % BPF_MEMWORDS] = A; break;
		case BPF_STX: M[k % BPF_MEMWORDS] = X; break;
		case BPF_ALU: {
			uint32_t o = BPF_SRC(f->code) == BPF_X ? X : k;
			switch (BPF_OP(f->code)) {
			case BPF_ADD: A += o; break;
			case BPF_SUB: A -= o; break;
			case BPF_MUL: A *= o; break;
			case BPF_DIV: if (!o) return 0; A /= o; break;
			case BPF_MOD: if (!o) return 0; A %= o; break;
			case BPF_AND: A &= o; break;
			case BPF_OR: A |= o; break;
			case BPF_XOR: A ^= o; break;
			case BPF_LSH: A = o < 32 ? A << o : 0; break;
			case BPF_RSH: A = o < 32 ? A >> o : 0; break;
			case BPF_NEG: A = (uint32_t)-A; break;
			default: return 0;
			}
			break;
		}
		case BPF_JMP: {
			uint32_t o = BPF_SRC(f->code) == BPF_X ? X : k;
			int t;
			switch (BPF_OP(f->code)) {
			case BPF_JA: pc += (int)k; continue;
			case BPF_JEQ: t = A == o; break;
			case BPF_JGT: t = A > o; break;
			case BPF_JGE: t = A >= o; break;
			case BPF_JSET: t = (A & o) != 0; break;
			default: return 0;
			}
			pc += t ? f->jt : f->jf;
			break;
		}
		case BPF_RET:
			return BPF_RVAL(f->code) == BPF_A ? A : BPF_RVAL(f->code) == BPF_X ? X : k;
		case BPF_MISC:
			if (BPF_MISCOP(f->code) == BPF_TAX)
				X = A;
			else
				A = X;
			break;
		default:
			return 0;
		}
	}
	return 0;
}
