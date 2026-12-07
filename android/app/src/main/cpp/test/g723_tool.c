/* PC test tool for the app's G.723.1 code (built with the host compiler by tools/native_codecs_ref.py, never in the APK).
 *   g723_tool enc IN.s16 OUT.g723   raw 8 kHz mono s16le -> 24-byte frames back to back
 *   g723_tool dec IN.g723 OUT.s16   frames back to back (size from each frame's first bits) -> raw s16le
 *   g723_tool bench SECONDS         encode + decode a synthetic signal, prints the time per 30 ms frame */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include "../g723/g723_api.h"

static G723_1_Context enc, dec;

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "enc")) {
        FILE *in = fopen(argv[2], "rb"), *out = fopen(argv[3], "wb");
        if (!in || !out) return 2;
        int16_t pcm[HP_G723_SAMPLES]; uint8_t f[HP_G723_FRAME_BYTES];
        hp_g723_encode_init(&enc);
        while (fread(pcm, 2, HP_G723_SAMPLES, in) == HP_G723_SAMPLES) fwrite(f, 1, hp_g723_encode(&enc, pcm, f), out);
        fclose(out); return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "dec")) {
        FILE *in = fopen(argv[2], "rb"), *out = fopen(argv[3], "wb");
        if (!in || !out) return 2;
        static uint8_t all[1 << 22]; int n = (int)fread(all, 1, sizeof(all), in), pos = 0;
        int16_t pcm[HP_G723_SAMPLES];
        hp_g723_decode_init(&dec, 1);
        while (pos < n) {
            int used = hp_g723_decode(&dec, all + pos, n - pos, pcm);
            if (used <= 0) break;
            fwrite(pcm, 2, HP_G723_SAMPLES, out); pos += used;
        }
        fclose(out); return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "bench")) {
        int frames = (int)(atof(argv[2]) * 1000 / 30);
        int16_t pcm[HP_G723_SAMPLES], back[HP_G723_SAMPLES]; uint8_t f[HP_G723_FRAME_BYTES];
        hp_g723_encode_init(&enc); hp_g723_decode_init(&dec, 1);
        clock_t t0 = clock(); double te = 0;
        for (int k = 0; k < frames; k++) {
            for (int i = 0; i < HP_G723_SAMPLES; i++) {
                double t = (k * HP_G723_SAMPLES + i) / 8000.0;
                pcm[i] = (int16_t)(6000 * sin(2 * M_PI * 220 * t) * (0.6 + 0.4 * sin(2 * M_PI * 3 * t)) + (rand() % 400 - 200));
            }
            clock_t a = clock(); hp_g723_encode(&enc, pcm, f); te += clock() - a;
            hp_g723_decode(&dec, f, HP_G723_FRAME_BYTES, back);
        }
        double all = (double)(clock() - t0) / CLOCKS_PER_SEC * 1e6 / frames;
        printf("per 30 ms frame: encode %.0f us, encode+decode %.0f us\n", te / CLOCKS_PER_SEC * 1e6 / frames, all);
        return 0;
    }
    fprintf(stderr, "usage: g723_tool enc|dec IN OUT | bench SECONDS\n");
    return 1;
}
