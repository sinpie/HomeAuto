/* state.h: /run/lancap-wifi.state for lancap-events and lancap-ctl:
 *   MODE=sta|setup|try  SSID=<hex>  LAST=ok|fail:<reason>  AT=<unix time>
 * written to .tmp and renamed (a reader never sees half a file). */
#ifndef LW_STATE_H
#define LW_STATE_H

#include "wifi.h"

void state_write(const struct wifi *w);

#endif
