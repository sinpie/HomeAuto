/* lancap-relay: a lobby station without a script of its own, answered with another station's script (the template) */
#ifndef LANCAP_RELAY_TPL_H
#define LANCAP_RELAY_TPL_H
#include "ep.h"

/* the text of Q.931 information element ie (0x6c calling party number: its digits; 0x28 display) of a SETUP; 0: none */
size_t q931_text(const unsigned char *m, size_t n, int ie, char *out, size_t max);
/* the substitutions that make x->sc (the template) the station of this SETUP; NULL, or why not */
const char *tpl_prepare(struct cx *x, const unsigned char *m, size_t n, uint32_t cip);
/* the substitutions on o[from..n) (a message about to be sent, or the template's SETUP to compare) */
void tpl_apply(const struct cx *x, unsigned char *o, size_t from, size_t n);

#endif
