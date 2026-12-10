#include "capture.h"
#include <stdio.h>
#include "../common/log.h"
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef PACKET_IGNORE_OUTGOING
#define PACKET_IGNORE_OUTGOING 23
#endif

/* The kernel charges an attached filter against net.core.optmem_max (10240 on the board: the merged
 * apartment-port filter with the page replies did not fit, ENOMEM). Raise it once, as root; a failure only
 * shows as the attach error below. */
static void optmem_room(void)
{
	static int done;
	char b[32] = "";
	if (done)
		return;
	done = 1;
	FILE *f = fopen("/proc/sys/net/core/optmem_max", "r");
	if (!f)
		return;
	if (!fgets(b, sizeof b, f))
		b[0] = 0;
	fclose(f);
	if (atol(b) >= 65536)
		return;
	f = fopen("/proc/sys/net/core/optmem_max", "w");
	if (f) {
		fputs("65536\n", f);
		fclose(f);
	}
}

int cap_open(struct cap *c, const char *ifname, const struct bpf_prog *prog, int in_only, int rcvbuf_kib, unsigned snaplen)
{
	struct sockaddr_ll sa;
	struct sock_fprog fp = { (unsigned short)prog->n, prog->ins };
	int one = 1, rb = rcvbuf_kib * 1024, e;
	unsigned idx = if_nametoindex(ifname);
	memset(c, 0, sizeof *c);
	c->fd = -1;
	if (!idx)
		return -1;
	/* protocol 0 first: nothing is queued before the filter is in place */
	c->fd = socket(AF_PACKET, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (c->fd < 0)
		return -1;
	optmem_room();
	if (setsockopt(c->fd, SOL_SOCKET, SO_ATTACH_FILTER, &fp, sizeof fp) < 0)
		goto fail;
	/* as root past net.core.rmem_max (tcpdump -B does the same with its ring): bursts of small frames fit */
	if (setsockopt(c->fd, SOL_SOCKET, SO_RCVBUFFORCE, &rb, sizeof rb) < 0)
		setsockopt(c->fd, SOL_SOCKET, SO_RCVBUF, &rb, sizeof rb);
	setsockopt(c->fd, SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof one);
	if (in_only)   /* kernels before 4.20 do not have it: the pkttype check in cap_recv does the same */
		setsockopt(c->fd, SOL_PACKET, PACKET_IGNORE_OUTGOING, &one, sizeof one);
	memset(&sa, 0, sizeof sa);
	sa.sll_family = AF_PACKET;
	sa.sll_protocol = htons(ETH_P_ALL);
	sa.sll_ifindex = (int)idx;
	if (bind(c->fd, (struct sockaddr *)&sa, sizeof sa) < 0)
		goto fail;
	c->in_only = in_only;
	c->size = snaplen;
	c->buf = malloc(snaplen);
	if (!c->buf)
		goto fail;
	snprintf(c->ifname, sizeof c->ifname, "%s", ifname);
	return 0;
fail:
	e = errno;
	close(c->fd);
	c->fd = -1;
	errno = e;
	return -1;
}

int cap_recv(struct cap *c, struct frame *f)
{
	struct sockaddr_ll sa;
	struct iovec iov = { c->buf, c->size };
	union {
		struct cmsghdr h;
		char b[CMSG_SPACE(sizeof(struct timespec)) + 64];
	} cb;
	struct msghdr m;
	for (;;) {
		memset(&m, 0, sizeof m);
		m.msg_name = &sa;
		m.msg_namelen = sizeof sa;
		m.msg_iov = &iov;
		m.msg_iovlen = 1;
		m.msg_control = cb.b;
		m.msg_controllen = sizeof cb.b;
		ssize_t n = recvmsg(c->fd, &m, MSG_DONTWAIT);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				return 0;
			if (errno == EINTR)
				continue;
			if (errno == ENETDOWN) {   /* the port was set down: the socket stays and reads again once it is up */
				if (!c->down_logged++)
					logmsg("capture on %s: the interface went down", c->ifname);
				continue;
			}
			return -1;
		}
		c->down_logged = 0;
		if (c->in_only && sa.sll_pkttype == PACKET_OUTGOING)
			continue;
		f->d = c->buf;
		f->len = (unsigned)n > c->size ? c->size : (unsigned)n;
		f->outgoing = sa.sll_pkttype == PACKET_OUTGOING;
		f->ts = 0;
		for (struct cmsghdr *h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h))
			if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_TIMESTAMPNS) {
				struct timespec ts;
				memcpy(&ts, CMSG_DATA(h), sizeof ts);
				f->ts = (double)ts.tv_sec + ts.tv_nsec / 1e9;
			}
		if (!f->ts) {
			struct timespec ts;
			clock_gettime(CLOCK_REALTIME, &ts);
			f->ts = (double)ts.tv_sec + ts.tv_nsec / 1e9;
		}
		return 1;
	}
}

unsigned long cap_drops(struct cap *c)
{
	struct tpacket_stats st;
	socklen_t l = sizeof st;
	if (c->fd >= 0 && getsockopt(c->fd, SOL_PACKET, PACKET_STATISTICS, &st, &l) == 0)   /* read = reset in the kernel */
		c->drops += st.tp_drops;
	return c->drops;
}

void cap_close(struct cap *c)
{
	if (c->fd >= 0)
		close(c->fd);
	c->fd = -1;
	free(c->buf);
	c->buf = NULL;
}
