#include "g723_pcm.h"
#include "g723_api.h"

size_t g723_pcm_size(void) { return sizeof(G723_1_Context); }
void g723_pcm_init(void *ctx) { hp_g723_decode_init((G723_1_Context *)ctx, 1); }
int g723_pcm_decode(void *ctx, const uint8_t *buf, int n, int16_t *out) { return hp_g723_decode((G723_1_Context *)ctx, buf, n, out); }
