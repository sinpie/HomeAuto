/* lancap-relay: the two wired ports (packet sockets) and passing a frame from one to the other */
#include "state.h"
#include "broker.h"
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <sys/wait.h>

#ifndef PACKET_IGNORE_OUTGOING
#define PACKET_IGNORE_OUTGOING 23
#endif

int bridged(const char *ifn)   /* the port is in a bridge (br0): the kernel forwards, this program must not */
{
	char p[128];
	struct stat st;
	snprintf(p, sizeof p, "/sys/class/net/%s/master", ifn);
	return lstat(p, &st) == 0;
}

int run_ip_nomaster(const char *ifn)
{
	pid_t pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		execlp("ip", "ip", "link", "set", ifn, "nomaster", (char *)NULL);
		_exit(127);
	}
	int st;
	if (waitpid(pid, &st, 0) < 0)
		return -1;
	return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}

int open_port(struct port *p)
{
	p->ix = if_nametoindex(p->name);
	if (!p->ix) {
		logm("no interface %s", p->name);
		return -1;
	}
	p->fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(ETH_P_ALL));
	if (p->fd < 0) {
		logm("socket: %s", strerror(errno));
		return -1;
	}
	struct sockaddr_ll sl = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL), .sll_ifindex = p->ix };
	if (bind(p->fd, (struct sockaddr *)&sl, sizeof sl) < 0) {
		logm("bind %s: %s", p->name, strerror(errno));
		return -1;
	}
	struct packet_mreq mr = { .mr_ifindex = p->ix, .mr_type = PACKET_MR_PROMISC };
	int one = 1, buf = 1 << 20;
	if (setsockopt(p->fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mr, sizeof mr) < 0 ||
	    setsockopt(p->fd, SOL_PACKET, PACKET_IGNORE_OUTGOING, &one, sizeof one) < 0 ||
	    setsockopt(p->fd, SOL_PACKET, PACKET_AUXDATA, &one, sizeof one) < 0) {
		logm("socket options on %s: %s", p->name, strerror(errno));
		return -1;
	}
	setsockopt(p->fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
	setsockopt(p->fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);
	return 0;
}

/* Frames that were queued before the ports left the bridge were forwarded by the kernel already: drop them. */
void drain(struct port *p)
{
	unsigned char b[2048];
	while (recv(p->fd, b, sizeof b, MSG_DONTWAIT) > 0)
		;
}

/* one frame from port pi to the other one; returns 0, or -1 when the receive failed for good. *got: a frame was read */
int pass(int pi, int forward, int *got)
{
	struct port *p = rs.ports[pi], *q = rs.ports[!pi];
	unsigned char buf[65536 + 4];
	union { struct cmsghdr c; char b[CMSG_SPACE(sizeof(struct tpacket_auxdata))]; } cb;
	struct iovec iov = { .iov_base = buf + 4, .iov_len = 65536 };   /* 4 bytes room for a VLAN tag */
	struct sockaddr_ll from;
	struct msghdr m = { .msg_name = &from, .msg_namelen = sizeof from, .msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = &cb, .msg_controllen = sizeof cb };
	*got = 0;
	ssize_t n = recvmsg(p->fd, &m, MSG_DONTWAIT | MSG_TRUNC);
	if (n < 0)
		return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? 0 : -1;
	*got = 1;
	if (from.sll_pkttype == PACKET_OUTGOING)
		return 0;
	p->rx++;
	if (!forward)
		return 0;
	unsigned char *f = buf + 4;
	size_t len = (size_t)n;
	if (len > 65536 || len < 14) {
		p->big++;
		return 0;
	}
	/* STP, pause, LACP: never forwarded (kernel bridge rule, group_fwd_mask 0xfff8) */
	static const unsigned char ll[5] = { 0x01, 0x80, 0xc2, 0x00, 0x00 };
	if (!memcmp(f, ll, 5) && f[5] <= 2) {
		p->ctl++;
		return 0;
	}
	/* a VLAN tag the driver took off: put it back */
	int tagged = 0;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
		if (c->cmsg_level != SOL_PACKET || c->cmsg_type != PACKET_AUXDATA)
			continue;
		struct tpacket_auxdata *ax = (struct tpacket_auxdata *)CMSG_DATA(c);
		if (ax->tp_status & TP_STATUS_VLAN_VALID) {
			unsigned short tpid = (ax->tp_status & TP_STATUS_VLAN_TPID_VALID) ? ax->tp_vlan_tpid : ETH_P_8021Q;
			memmove(buf, f, 12);
			f = buf;
			f[12] = tpid >> 8; f[13] = tpid & 0xff;
			f[14] = ax->tp_vlan_tci >> 8; f[15] = ax->tp_vlan_tci & 0xff;
			len += 4;
			p->vlan++;
			tagged = 1;
		}
	}
	if (!tagged && broker_frame(pi, f, len))
		return 0;
	if (send(q->fd, f, len, MSG_DONTWAIT) < 0) {
		if (errno == EMSGSIZE)
			p->big++;
		else
			p->drop++;
	} else
		q->tx++;
	return 0;
}
