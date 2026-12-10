/* Frame parsing: Ethernet / IPv4 / TCP as the Perl's parse_ip, and the Internet checksum. */
#ifndef EV_PKT_H
#define EV_PKT_H
#include <stddef.h>
#include <stdint.h>

struct seg {
	char sa[16], da[16];        /* dotted IPv4 */
	unsigned char sab[4], dab[4];
	uint16_t sp, dp, win, id;
	uint32_t seq, ack;
	uint8_t fl, ttl;
	const unsigned char *o;     /* TCP options */
	int olen;
	const unsigned char *p;     /* payload */
	int plen;
	char smac[18], dmac[18];
};

/* IPv4/TCP packet (from its IP header) -> seg; 0 = not one (the Perl's rules: >= 40 bytes, v4, tcp, lengths) */
int parse_ip(const unsigned char *pk, int len, struct seg *t);
/* an Ethernet frame: >= 54 bytes, IPv4, parse_ip; MACs filled */
int parse_eth_tcp(const unsigned char *f, int len, struct seg *t);
void mac_str(const unsigned char *m, char out[18]);
int mac_parse(const char *s, unsigned char out[6]);
void ip_str(const unsigned char *a, char out[16]);
int ip_parse(const char *s, unsigned char out[4]);
uint16_t inet_csum(const unsigned char *d, size_t n);
/* checksum of a TCP/UDP segment with its pseudo header */
uint16_t l4_csum(const unsigned char sip[4], const unsigned char dip[4], int proto, const unsigned char *l4, size_t n);

#endif
