/*
 * HomePanel: the plain API of the G.723.1 codec taken from FFmpeg (g723_1*.c, LGPL 2.1, COPYING.LGPLv2.1).
 * 8 kHz mono, 16-bit samples, 240 samples (30 ms) per frame. The encoder makes 6.3 kbit/s frames (24 bytes); the
 * decoder takes 6.3 kbit/s (24 bytes), 5.3 kbit/s (20), silence descriptor (4) and untransmitted (1) frames.
 */
#ifndef HOMEPANEL_G723_API_H
#define HOMEPANEL_G723_API_H

#include <stdint.h>
#include "g723_1.h"

#define HP_G723_SAMPLES 240
#define HP_G723_FRAME_BYTES 24

void hp_g723_decode_init(G723_1_Context *s, int postfilter);
/* Returns the frame's size in bytes (24, 20, 4 or 1), 0 if buf_size is shorter than the frame its first byte names. */
int hp_g723_decode(G723_1_Context *s, const uint8_t *buf, int buf_size, int16_t *out);
void hp_g723_encode_init(G723_1_Context *s);
/* Returns 24. */
int hp_g723_encode(G723_1_Context *s, const int16_t *samples, uint8_t *out);

#endif
