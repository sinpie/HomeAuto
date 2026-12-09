#pragma once
#include <stddef.h>
#include <stdint.h>

// Baseline H.263 (ITU-T H.263, no optional annexes) software decoder for the lobby door station's video, which
// LANcap forwards as whole pictures (RTP / RFC 2190 headers removed, picture start code first). Plain C++ without
// Arduino so tools/h263_test can build it on the PC and compare it with ffmpeg.
// Sizes: sub-QCIF 128x96, QCIF 176x144, CIF 352x288, 4CIF 704x576. Pictures using an annex (unrestricted MVs, SAC,
// advanced prediction, PB frames, H.263+ PLUSPTYPE) are refused with H263_UNSUPPORTED and unsupportedWhat() says which.
enum H263Result {
  H263_OK = 0,
  H263_DAMAGED,       // bit error part way: the rest of the picture is copied from the previous one (shown, but not clean)
  H263_NEED_INTRA,    // a P picture without a usable previous picture (start, size change, after an error): skipped
  H263_UNSUPPORTED,   // an annex or size this decoder does not do
  H263_BAD,           // no picture start code / header unreadable
  H263_NO_MEMORY,
};

class H263Decoder {
 public:
  // alloc: e.g. PSRAM malloc on the P4 (frames for the largest size, about 1.2 MB). false: out of memory.
  bool begin(void* (*alloc)(size_t), void (*release)(void*));
  void end();
  H263Result decode(const uint8_t* data, size_t len);
  void reset() { haveRef = false; }            // forget the previous picture (a new call)

  int width() const { return w; }
  int height() const { return h; }
  bool lastIntra() const { return intraPic; }
  const char* unsupportedWhat() const { return unsupported; }
  // Last decoded picture as RGB565 into dst (row stride dstStride pixels), scaled by num/den (1/2, 1/1, 2/1),
  // dst must hold (width*num/den) x (height*num/den). BT.601 limited range, as H.263 sources use.
  void toRgb565(uint16_t* dst, int dstStride, int num, int den) const;
  // Tests: record each GOB's start (bit position in the picture) and quantiser while decoding (arrays of 36).
  void traceGobs(size_t* pos, int* quant) { tracePos = pos; traceQuant = quant; }
  // Last decoded picture's plane (0 Y, 1 U, 2 V) for tests.
  const uint8_t* plane(int i, int& stride) const {
    const Plane& p = i == 0 ? frames[cur].y : i == 1 ? frames[cur].u : frames[cur].v;
    stride = p.stride; return p.p;
  }

 private:
  struct Plane { uint8_t* p; int stride; };
  struct Frame { Plane y, u, v; };
  bool decodePicture(struct H263Bits& b, bool intra, int quant, bool cpm);
  bool decodeMacroblock(struct H263Bits& b, int mbx, int mby, bool intra, int& quant, int sliceRow);
  void copyMacroblock(int mbx, int mby);
  void predictMv(int mbx, int mby, int sliceRow, int& px, int& py) const;

  void* (*allocFn)(size_t) = nullptr;
  void (*releaseFn)(void*) = nullptr;
  uint8_t* mem = nullptr;
  Frame frames[2] = {};
  int cur = 0;                 // frames[cur] is written, frames[cur ^ 1] is the reference
  int w = 0, h = 0, mbw = 0, mbh = 0;
  bool haveRef = false, intraPic = false;
  int8_t* mvs = nullptr;       // per macroblock: x, y in half pels (this picture)
  const char* unsupported = "";
  size_t* tracePos = nullptr; int* traceQuant = nullptr;
};
