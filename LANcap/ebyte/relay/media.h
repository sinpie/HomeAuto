/* lancap-relay: call media held back */
#ifndef LANCAP_RELAY_MEDIA_H
#define LANCAP_RELAY_MEDIA_H
#include "util.h"

int media_hold(int pi, const unsigned char *f, size_t len, uint16_t et);   /* 1: not passed on */

#endif
