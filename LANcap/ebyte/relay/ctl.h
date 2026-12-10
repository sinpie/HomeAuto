/* lancap-relay: control socket to lancap-events */
#ifndef LANCAP_RELAY_CTL_H
#define LANCAP_RELAY_CTL_H
#include "util.h"

void ctl_event(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void ctl_open(void);
void ctl_read(void);

#endif
