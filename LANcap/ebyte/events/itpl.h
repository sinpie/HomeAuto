/* The relay's message templates (INTERCOM_FILE): the wallpad's own messages from an earlier call, filled with this
 * call's values; used only after one predicted a real later message byte for byte. */
#ifndef EV_ITPL_H
#define EV_ITPL_H
#include "../common/buf.h"

struct h323c;
void itpl_init(void);
void tpl_load(void);
void tpl_learn(const char *kind, const unsigned char *m, int len, const char *ck);
/* this call's message of a kind into out (malloc'd); NULL with *why = notlearned | notseen | format */
unsigned char *tpl_make(const char *kind, struct h323c *hc, int *len, const char **why);
unsigned char *release_msg(const char *kind, struct h323c *hc, int *len);
/* tpkt(m): malloc'd */
unsigned char *tpkt(const unsigned char *m, int len, int *outlen);
void tpl_save_due(void);
void tpl_write_if_dirty(void);
void tpl_status(struct buf *out);
/* exposed for the unit test: template of an old call -> this call; NULL when the reference messages differ in length */
unsigned char *tpl_fill(const unsigned char *tpl, int tl, const unsigned char *oref, const unsigned char *nref, int L, int nl,
			int flip, int *outlen);

#endif
