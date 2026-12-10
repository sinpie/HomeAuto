/* Classic BPF filters for the packet sockets, built in-process (no libpcap): a small expression tree of the
 * tcpdump primitives lancap-events used, compiled to the same accept/reject decisions as "tcpdump -dd" gives for the
 * same expression on Ethernet (checked in events/tests). Also an interpreter: the unit test runs both programs over
 * many frames, and the wallpad port's capture splits its combined filter into its parts in user space. */
#ifndef EV_BPF_H
#define EV_BPF_H
#include <linux/filter.h>
#include <stdint.h>

struct bx;   /* expression node */

struct bx *bx_and(struct bx *a, struct bx *b);
struct bx *bx_or(struct bx *a, struct bx *b);
struct bx *bx_not(struct bx *a);
struct bx *bx_arp(void);                       /* arp */
struct bx *bx_icmp(void);                      /* icmp (IPv4) */
struct bx *bx_tcp(void);                       /* tcp (IPv4, IPv6 incl. one fragment header) */
struct bx *bx_udp(void);                       /* udp */
struct bx *bx_tcp_port(int dir, int port);     /* tcp [src|dst] port N, IPv4 and IPv6; dir 0 any, 1 src, 2 dst */
struct bx *bx_tcp_portrange(int dir, int lo, int hi);   /* tcp [src|dst] portrange lo-hi */
struct bx *bx_port(int port);                  /* port N (tcp, udp, sctp; IPv4 and IPv6) */
struct bx *bx_tcpflags(uint8_t mask);          /* tcp[tcpflags] & mask != 0 (IPv4) */
struct bx *bx_tcp_port_flags(int dir, int port, uint8_t mask);   /* tcp [dir] port P and tcp[tcpflags] & mask != 0 */
struct bx *bx_host(int dir, uint32_t ip);      /* [src|dst] host a.b.c.d (IPv4, arp, rarp); ip in host order */
void bx_free(struct bx *e);

#define TCPF_FIN 0x01
#define TCPF_SYN 0x02
#define TCPF_RST 0x04
#define TCPF_PUSH 0x08

struct bpf_prog {
	struct sock_filter *ins;
	int n, cap;
};
/* 0 = ok; the tree is not freed */
int bpf_compile(const struct bx *e, uint32_t snaplen, struct bpf_prog *out);
void bpf_prog_free(struct bpf_prog *p);
/* runs a classic BPF program over a frame: the accepted length (0 = rejected) */
uint32_t bpf_run(const struct sock_filter *ins, int n, const unsigned char *pk, uint32_t len);

#endif
