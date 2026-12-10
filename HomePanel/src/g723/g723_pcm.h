/* HomePanel: a C++-safe face of the G.723.1 decoder (g723_1.h uses C++ keywords as names, so C++ cannot include it).
 * The context is opaque: allocate g723_pcm_size() bytes. 240 samples (30 ms, 8 kHz) per frame. */
#ifndef HOMEPANEL_G723_PCM_H
#define HOMEPANEL_G723_PCM_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define G723_PCM_SAMPLES 240
size_t g723_pcm_size(void);
void g723_pcm_init(void *ctx);
/* Decodes the frame at buf; returns its size in bytes (24, 20, 4 or 1), 0 if buf is shorter than that frame. */
int g723_pcm_decode(void *ctx, const uint8_t *buf, int n, int16_t *out);
#ifdef __cplusplus
}
#endif
#endif
