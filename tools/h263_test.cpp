// PC test for HomePanel/h263.cpp (built by tools/h263_ref.py with g++, in WSL on Windows).
// Input: pictures as <u32 LE length><bytes>...; output: each decoded picture's Y plane (w*h bytes) appended to the
// output file, and one line per picture on stdout: index result width height intra annex.
// With --gob: every intra picture is also rewritten with a GOB header before each GOB (every second one after zero
// stuffing to the byte boundary, as encoders do), decoded again by a fresh decoder, and must give the same picture.
#include "../HomePanel/h263.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

struct BitWriter {
  std::vector<uint8_t> out; size_t pos = 0;
  void put(uint32_t v, int n) {
    for(int i = n - 1; i >= 0; --i) {
      if((pos >> 3) >= out.size()) out.push_back(0);
      if((v >> i) & 1) out[pos >> 3] |= uint8_t(0x80 >> (pos & 7));
      ++pos;
    }
  }
  void copy(const uint8_t* src, size_t from, size_t to) {
    for(size_t i = from; i < to; ++i) put((src[i >> 3] >> (7 - (i & 7))) & 1, 1);
  }
};

int main(int argc, char** argv) {
  if(argc < 3) { fprintf(stderr, "usage: h263_test in.pics out.y [--gob]\n"); return 2; }
  const bool gobTest = argc > 3 && !strcmp(argv[3], "--gob");
  FILE* in = fopen(argv[1], "rb");
  FILE* out = fopen(argv[2], "wb");
  if(!in || !out) { fprintf(stderr, "cannot open files\n"); return 2; }
  H263Decoder d;
  if(!d.begin(malloc, free)) { fprintf(stderr, "begin failed (tables overlap?)\n"); return 1; }
  size_t pos[36]; int quant[36];
  d.traceGobs(pos, quant);
  std::vector<uint8_t> buf;
  int gobChecked = 0, gobFailed = 0;
  for(int i = 0;; ++i) {
    unsigned char lb[4];
    if(fread(lb, 1, 4, in) != 4) break;
    const size_t n = lb[0] | lb[1] << 8 | lb[2] << 16 | size_t(lb[3]) << 24;
    buf.resize(n);
    if(fread(buf.data(), 1, n, in) != n) break;
    memset(pos, 0, sizeof(pos));
    const H263Result r = d.decode(buf.data(), n);
    printf("%d %d %d %d %d %s\n", i, int(r), d.width(), d.height(), int(d.lastIntra()), d.unsupportedWhat());
    if(r != H263_OK && r != H263_DAMAGED) continue;
    int stride; const uint8_t* y = d.plane(0, stride);
    for(int row = 0; row < d.height(); ++row) fwrite(y + row * stride, 1, d.width(), out);
    if(!gobTest || !d.lastIntra() || r != H263_OK) continue;
    const int gobs = d.height() > 288 ? d.height() / 32 : d.height() / 16;
    BitWriter w;
    size_t from = 0;
    for(int g = 1; g < gobs; ++g) {
      w.copy(buf.data(), from, pos[g]);
      if(g & 1) while(w.pos & 7) w.put(0, 1);         // stuffing
      w.put(1, 17); w.put(uint32_t(g), 5); w.put(0, 2); w.put(uint32_t(quant[g]), 5);
      from = pos[g];
    }
    w.copy(buf.data(), from, n * 8);
    H263Decoder d2;
    if(!d2.begin(malloc, free)) return 1;
    const H263Result r2 = d2.decode(w.out.data(), w.out.size());
    int s2; const uint8_t* y2 = d2.plane(0, s2);
    bool same = r2 == H263_OK && d2.width() == d.width();
    for(int row = 0; same && row < d.height(); ++row) same = !memcmp(y + row * stride, y2 + row * s2, d.width());
    ++gobChecked; if(!same) { ++gobFailed; fprintf(stderr, "picture %d with GOB headers: result %d, differs\n", i, int(r2)); }
    d2.end();
  }
  if(gobTest) printf("GOB %d %d\n", gobChecked, gobFailed);
  d.end();
  fclose(in); fclose(out);
  return 0;
}
