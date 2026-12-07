/* PC test tool for the app's H.263 decoder (built with the host compiler by tools/native_codecs_ref.py, never in the APK).
 *   h263_tool IN.h263 OUT.yuv   raw H.263 stream (pictures back to back) -> yuv420p frames, prints one line per picture
 *   h263_tool bench IN.h263 N   decode the stream N times, prints the time per picture (with ARGB conversion) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../h263/h263dec.h"

static uint8_t all[1 << 25];

/* next picture start code (0000 0000 0000 0000 1000 00) at a byte boundary after pos, or n */
static int next_psc(const uint8_t *b, int n, int pos)
{
    for (int i = pos; i + 2 < n; i++)
        if (b[i] == 0 && b[i + 1] == 0 && (b[i + 2] & 0xFC) == 0x80) return i;
    return n;
}

int main(int argc, char **argv)
{
    int bench = argc == 4 && !strcmp(argv[1], "bench");
    if (argc != 3 && !bench) { fprintf(stderr, "usage: h263_tool IN.h263 OUT.yuv | bench IN.h263 N\n"); return 1; }
    FILE *in = fopen(argv[bench ? 2 : 1], "rb");
    if (!in) return 2;
    int n = (int)fread(all, 1, sizeof(all), in);
    fclose(in);
    HpH263 *d = hp_h263_new();
    if (bench) {
        int reps = atoi(argv[3]), pics = 0;
        uint32_t *argb = malloc(1408 * 1152 * 4);
        clock_t t0 = clock();
        for (int k = 0; k < reps; k++)
            for (int p = next_psc(all, n, 0); p < n; ) {
                int q = next_psc(all, n, p + 3);
                if (hp_h263_decode(d, all + p, q - p) >= HP_H263_DAMAGED) { hp_h263_argb(d, argb); pics++; }
                p = q;
            }
        printf("%d pictures, %.0f us per picture\n", pics, (double)(clock() - t0) / CLOCKS_PER_SEC * 1e6 / pics);
        return 0;
    }
    FILE *out = fopen(argv[2], "wb");
    if (!out) return 2;
    int idx = 0;
    for (int p = next_psc(all, n, 0); p < n; idx++) {
        int q = next_psc(all, n, p + 3);
        int rc = hp_h263_decode(d, all + p, q - p), w, h;
        hp_h263_size(d, &w, &h);
        printf("%d %d bytes rc %d %dx%d\n", idx, q - p, rc, w, h);
        if (rc == HP_H263_OK || rc == HP_H263_DAMAGED) {
            fwrite(hp_h263_plane(d, 0), 1, (size_t)w * h, out);
            fwrite(hp_h263_plane(d, 1), 1, (size_t)w * h / 4, out);
            fwrite(hp_h263_plane(d, 2), 1, (size_t)w * h / 4, out);
        }
        p = q;
    }
    fclose(out);
    hp_h263_free(d);
    return 0;
}
