// Host-side harness for main/frame.c and main/pkt_summary.c (no ESP-IDF).
// Used by tools/test_lancap_rx.py when a C compiler (gcc/cc) is available.
//   host_harness frames <outfile>   : writes sample encoded frames
//   host_harness summary            : prints summaries of sample frames, one per line
#include <stdio.h>
#include <string.h>
#include "frame.h"
#include "pkt_summary.h"

static const uint8_t UDP_FRAME[] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02, 0x11, 0x22, 0x33, 0x44, 0x55, 0x08, 0x00,
    0x45, 0x00, 0x00, 0x20, 0x00, 0x01, 0x00, 0x00, 0x40, 0x11, 0x00, 0x00,
    10, 0, 0, 2, 10, 0, 0, 1,
    0x13, 0x88, 0x13, 0x89, 0x00, 0x0c, 0x00, 0x00, 'p', 'i', 'n', 'g'};

static const uint8_t ARP_FRAME[] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02, 0x11, 0x22, 0x33, 0x44, 0x55, 0x08, 0x06,
    0x00, 0x01, 0x08, 0x00, 6, 4, 0x00, 0x01,
    0x02, 0x11, 0x22, 0x33, 0x44, 0x55, 192, 168, 0, 10,
    0, 0, 0, 0, 0, 0, 192, 168, 0, 1};

static const uint8_t TCP_FRAME[] = {
    0x02, 0, 0, 0, 0, 0x01, 0x02, 0, 0, 0, 0, 0x02, 0x81, 0x00, 0x00, 0x05, 0x08, 0x00,
    0x45, 0x00, 0x00, 0x2c, 0, 0, 0x40, 0x00, 0x40, 0x06, 0, 0,
    172, 16, 0, 5, 172, 16, 0, 9,
    0x04, 0xd2, 0x00, 0x50, 0, 0, 0, 1, 0, 0, 0, 0, 0x50, 0x12, 0xff, 0xff, 0, 0, 0, 0,
    'a', 'b', 'c', 'd'};

int main(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "frames") == 0) {
        FILE *f = fopen(argv[2], "wb");
        if (!f) {
            return 1;
        }
        uint8_t out[2048], hdr[LC_PKT_HDR];
        lc_pkt_header(hdr, 1, LC_F_FWD_OK, 123456789LL, sizeof(UDP_FRAME));
        size_t n = lc_frame_encode(LC_T_PKT, hdr, sizeof(hdr), UDP_FRAME, sizeof(UDP_FRAME), out, sizeof(out));
        fwrite(out, 1, n, f);
        const char *t = "hello text";
        n = lc_frame_encode(LC_T_TEXT, (const uint8_t *)t, strlen(t), NULL, 0, out, sizeof(out));
        fwrite(out, 1, n, f);
        fclose(f);
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "summary") == 0) {
        char s[256];
        lc_pkt_summary(UDP_FRAME, sizeof(UDP_FRAME), s, sizeof(s));
        puts(s);
        lc_pkt_summary(ARP_FRAME, sizeof(ARP_FRAME), s, sizeof(s));
        puts(s);
        lc_pkt_summary(TCP_FRAME, sizeof(TCP_FRAME), s, sizeof(s));
        puts(s);
        lc_pkt_summary(UDP_FRAME, 10, s, sizeof(s));
        puts(s);
        char tiny[8];
        lc_pkt_summary(UDP_FRAME, sizeof(UDP_FRAME), tiny, sizeof(tiny));
        puts(tiny);
        return 0;
    }
    return 2;
}
