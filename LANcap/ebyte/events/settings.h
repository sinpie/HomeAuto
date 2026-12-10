/* Shared settings (SET|key|value): a setting changed on any panel applies on all the others. */
#ifndef EV_SETTINGS_H
#define EV_SETTINGS_H
#include "../common/buf.h"

struct conn;
void settings_init(void);
void load_settings(void);
void settings_tick(void);
void setting_from(struct conn *c, const char *k, const char *v);
void settings_status(struct buf *out);   /* "loc=..., ..." or "none" */

#endif
