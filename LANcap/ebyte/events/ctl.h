/* Local control (root only): unix socket CTL_SOCKET, used by lancap-ctl (status, get TOPIC). */
#ifndef EV_CTL_H
#define EV_CTL_H
#include "../common/buf.h"

void ctl_init(void);
int ctl_listen_fd(void);
void ctl_serve(void);
int ctl_clients(int *fds, int max);   /* the clients' fds */
void ctl_read_fd(int fd);
void ctl_expire(void);
int ctl_count(void);
void status_text(struct buf *o);
void ctl_relay_status_done(void);   /* the relay answered STATUS: the waiting clients get it */

#endif
