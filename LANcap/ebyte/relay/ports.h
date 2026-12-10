/* lancap-relay: the two wired ports */
#ifndef LANCAP_RELAY_PORTS_H
#define LANCAP_RELAY_PORTS_H
#include "util.h"

struct port {
	const char *name;
	int fd, ix;
	unsigned long rx, tx, drop, big, ctl, vlan;
};

int bridged(const char *ifn);
int run_ip_nomaster(const char *ifn);
int open_port(struct port *p);
void drain(struct port *p);
int pass(int pi, int forward, int *got);

#endif
