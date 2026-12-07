/*
 * HomePanel: a small H.263 (ITU-T H.263, 1996) picture decoder for the lobby camera's video, used by the app when the
 * tablet has no H.263 decoder of its own. Decodes baseline pictures (I and P, sub-QCIF..16CIF, GOB headers, MCBPC
 * stuffing) and Annex D (unrestricted motion vectors). Pictures that use Annexes E (SAC), F (advanced prediction),
 * G (PB frames) or the H.263+ extended header are refused (HP_H263_UNSUPPORTED): the platform decoders' baseline
 * profile does not take them either.
 */
#ifndef HOMEPANEL_H263DEC_H
#define HOMEPANEL_H263DEC_H

#include <stdint.h>

#define HP_H263_OK 0
#define HP_H263_NOT_PICTURE -1     /* no picture start code / bad header */
#define HP_H263_UNSUPPORTED -2     /* optional mode this decoder does not have, or extended (PLUSPTYPE) header */
#define HP_H263_NO_REFERENCE -3    /* a P picture before any I picture (or after a size change) */
#define HP_H263_DAMAGED -4         /* decoded with errors: the bad part copied from the previous picture */

typedef struct HpH263 HpH263;

HpH263 *hp_h263_new(void);
void hp_h263_free(HpH263 *d);
/* Decode one picture (start code first). On HP_H263_OK or HP_H263_DAMAGED the picture is in the decoder: see
 * hp_h263_size / hp_h263_argb. */
int hp_h263_decode(HpH263 *d, const uint8_t *buf, int len);
void hp_h263_size(const HpH263 *d, int *w, int *h);
/* The last decoded picture as 0xAARRGGBB pixels (w * h), BT.601 studio range like the app's other path. */
void hp_h263_argb(const HpH263 *d, uint32_t *out);
/* The last decoded picture's planes (for tests): Y w*h, Cb and Cr (w/2)*(h/2). */
const uint8_t *hp_h263_plane(const HpH263 *d, int k);

#endif
