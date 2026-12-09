// Baseline H.263 decoder (see h263.h). Follows ITU-T H.263 (01/2005) sections 5 (syntax) and 6 (decoding); the VLC
// tables are the standard's Tables 7, 8, 12, 14 and 16 (code values as ffmpeg's h263data.c lists them). Checked on the
// PC against ffmpeg's decoder with tools/h263_test (pictures from ffmpeg's own H.263 encoder).
#include "h263.h"
#include <initializer_list>
#include <string.h>

namespace {

constexpr int MAX_W = 704, MAX_H = 576;   // 4CIF

// ---- bit reader (MSB first; reads past the end as zeros and remembers it) ----
}  // namespace
struct H263Bits {
  const uint8_t* p; size_t bytes; size_t pos = 0;   // pos in bits
  H263Bits(const uint8_t* d, size_t n) : p(d), bytes(n) {}
  uint32_t peek(int k) const {   // k <= 24
    const size_t i = pos >> 3;
    uint32_t v = 0;
    for(int j = 0; j < 4; ++j) v = (v << 8) | (i + j < bytes ? p[i + j] : 0);
    return (v << (pos & 7)) >> (32 - k);
  }
  void skip(int k) { pos += k; }
  uint32_t get(int k) { const uint32_t v = peek(k); pos += k; return v; }
  bool get1() { return get(1) != 0; }
  bool over() const { return pos > bytes * 8; }
};
namespace {

// ---- VLC tables: {code, length}; index = the decoded value ----
struct Code { uint16_t code; uint8_t len; };
// Table 7, I pictures: index = cbpc | 4 * dquant; 8 = stuffing
const Code MCBPC_I[9] = {{1,1},{1,3},{2,3},{3,3},{1,4},{1,6},{2,6},{3,6},{1,9}};
// Table 8, P pictures: index = cbpc | 4 * intra | 8 * dquant | 16 * four MVs; 20 = stuffing; len 0 = unused
const Code MCBPC_P[28] = {
  {1,1},{3,4},{2,4},{5,6},      // INTER
  {3,5},{4,8},{3,8},{3,7},      // INTRA
  {3,3},{7,7},{6,7},{5,9},      // INTER+Q
  {4,6},{4,9},{3,9},{2,9},      // INTRA+Q
  {2,3},{5,7},{4,7},{5,8},      // INTER4V (annex F only)
  {1,9},{0,0},{0,0},{0,0},      // stuffing
  {2,11},{12,13},{14,13},{15,13},   // INTER4V+Q (annex F only)
};
// Table 12: CBPY for intra macroblocks (inter ones use 15 - value)
const Code CBPY[16] = {{3,4},{5,5},{4,5},{9,4},{3,5},{7,4},{2,6},{11,4},{2,5},{3,6},{5,4},{10,4},{4,4},{8,4},{6,4},{3,2}};
// Table 14: MVD magnitude in half pels 0..32 (a sign bit follows a non-zero one)
const Code MVD[33] = {
  {1,1},{1,2},{1,3},{1,4},{3,6},{5,7},{4,7},{3,7},{11,9},{10,9},{9,9},{17,10},{16,10},{15,10},{14,10},{13,10},
  {12,10},{11,10},{10,10},{9,10},{8,10},{7,10},{6,10},{5,10},{4,10},{7,11},{6,11},{5,11},{4,11},{3,11},{2,11},
  {3,12},{2,12}};
// Table 16: TCOEF (LAST, RUN, LEVEL); index 102 = ESCAPE. 0..57 LAST=0, 58..101 LAST=1.
const Code TCOEF[103] = {
  {0x2,2},{0xf,4},{0x15,6},{0x17,7},{0x1f,8},{0x25,9},{0x24,9},{0x21,10},{0x20,10},{0x7,11},{0x6,11},{0x20,11},
  {0x6,3},{0x14,6},{0x1e,8},{0xf,10},{0x21,11},{0x50,12},{0xe,4},{0x1d,8},{0xe,10},{0x51,12},{0xd,5},{0x23,9},
  {0xd,10},{0xc,5},{0x22,9},{0x52,12},{0xb,5},{0xc,10},{0x53,12},{0x13,6},{0xb,10},{0x54,12},{0x12,6},{0xa,10},
  {0x11,6},{0x9,10},{0x10,6},{0x8,10},{0x16,7},{0x55,12},{0x15,7},{0x14,7},{0x1c,8},{0x1b,8},{0x21,9},{0x20,9},
  {0x1f,9},{0x1e,9},{0x1d,9},{0x1c,9},{0x1b,9},{0x1a,9},{0x22,11},{0x23,11},{0x56,12},{0x57,12},{0x7,4},{0x19,9},
  {0x5,11},{0xf,6},{0x4,11},{0xe,6},{0xd,6},{0xc,6},{0x13,7},{0x12,7},{0x11,7},{0x10,7},{0x1a,8},{0x19,8},
  {0x18,8},{0x17,8},{0x16,8},{0x15,8},{0x14,8},{0x13,8},{0x18,9},{0x17,9},{0x16,9},{0x15,9},{0x14,9},{0x13,9},
  {0x12,9},{0x11,9},{0x7,10},{0x6,10},{0x5,10},{0x4,10},{0x24,11},{0x25,11},{0x26,11},{0x27,11},{0x58,12},{0x59,12},
  {0x5a,12},{0x5b,12},{0x5c,12},{0x5d,12},{0x5e,12},{0x5f,12},{0x3,7}};
const uint8_t TC_RUN[102] = {
  0,0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,1,1,2,2,2,2,3,3,3,4,4,4,5,5,5,6,6,6,7,7,8,8,9,9,10,10,11,12,13,14,15,16,
  17,18,19,20,21,22,23,24,25,26,0,0,0,1,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,
  27,28,29,30,31,32,33,34,35,36,37,38,39,40};
const uint8_t TC_LEVEL[102] = {
  1,2,3,4,5,6,7,8,9,10,11,12,1,2,3,4,5,6,1,2,3,4,1,2,3,1,2,3,1,2,3,1,2,3,1,2,1,2,1,2,1,2,1,1,1,1,1,1,
  1,1,1,1,1,1,1,1,1,1,1,2,3,1,2,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1};
constexpr int TC_ESCAPE = 102, TC_FIRST_LAST = 58;

const uint8_t ZIGZAG[64] = {
  0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,
  35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63};

// Lookup table over the longest code: entry = value | length << 8, 0xFFFF = no code.
struct Vlc {
  uint16_t* t = nullptr; int bits = 0;
  bool build(const Code* codes, int n, void* (*alloc)(size_t)) {
    bits = 0;
    for(int i = 0; i < n; ++i) if(codes[i].len > bits) bits = codes[i].len;
    t = static_cast<uint16_t*>(alloc(sizeof(uint16_t) << bits));
    if(!t) return false;
    memset(t, 0xFF, sizeof(uint16_t) << bits);
    for(int i = 0; i < n; ++i) {
      if(!codes[i].len) continue;
      const int shift = bits - codes[i].len;
      for(uint32_t k = uint32_t(codes[i].code) << shift; k < (uint32_t(codes[i].code) + 1) << shift; ++k) {
        if(t[k] != 0xFFFF) return false;   // codes overlap: a table is wrong
        t[k] = uint16_t(i | codes[i].len << 8);
      }
    }
    return true;
  }
  int read(H263Bits& b) const {
    const uint16_t e = t[b.peek(bits)];
    if(e == 0xFFFF) return -1;
    b.skip(e >> 8);
    return e & 0xFF;
  }
};
Vlc vlcMcbpcI, vlcMcbpcP, vlcCbpy, vlcMvd, vlcTcoef;
int tablesUsers = 0;

inline uint8_t clip8(int v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }

// 8x8 inverse DCT, integer, separable (the arrangement of ffmpeg's "simple" IDCT: W = cos(k pi/16) sqrt2 2^14).
constexpr int W1 = 22725, W2 = 21407, W3 = 19266, W4 = 16383, W5 = 12873, W6 = 8867, W7 = 4520;
void idctRow(int16_t* r) {
  if(!(r[1] | r[2] | r[3] | r[4] | r[5] | r[6] | r[7])) {
    const int16_t v = int16_t(r[0] * 8);   // (W4 * r0 + 2^10) >> 11, exact up to rounding
    for(int i = 0; i < 8; ++i) r[i] = v;
    return;
  }
  int a0 = W4 * r[0] + (1 << 10), a1 = a0, a2 = a0, a3 = a0;
  a0 += W2 * r[2]; a1 += W6 * r[2]; a2 -= W6 * r[2]; a3 -= W2 * r[2];
  int b0 = W1 * r[1] + W3 * r[3], b1 = W3 * r[1] - W7 * r[3], b2 = W5 * r[1] - W1 * r[3], b3 = W7 * r[1] - W5 * r[3];
  a0 += W4 * r[4] + W6 * r[6]; a1 += -W4 * r[4] - W2 * r[6]; a2 += -W4 * r[4] + W2 * r[6]; a3 += W4 * r[4] - W6 * r[6];
  b0 += W5 * r[5] + W7 * r[7]; b1 += -W1 * r[5] - W5 * r[7]; b2 += W7 * r[5] + W3 * r[7]; b3 += W3 * r[5] - W1 * r[7];
  r[0] = int16_t((a0 + b0) >> 11); r[7] = int16_t((a0 - b0) >> 11);
  r[1] = int16_t((a1 + b1) >> 11); r[6] = int16_t((a1 - b1) >> 11);
  r[2] = int16_t((a2 + b2) >> 11); r[5] = int16_t((a2 - b2) >> 11);
  r[3] = int16_t((a3 + b3) >> 11); r[4] = int16_t((a3 - b3) >> 11);
}
void idctCol(int16_t* c, int out[8]) {
  int a0 = W4 * (c[0] + ((1 << 19) / W4)), a1 = a0, a2 = a0, a3 = a0;
  a0 += W2 * c[16]; a1 += W6 * c[16]; a2 -= W6 * c[16]; a3 -= W2 * c[16];
  int b0 = W1 * c[8] + W3 * c[24], b1 = W3 * c[8] - W7 * c[24], b2 = W5 * c[8] - W1 * c[24], b3 = W7 * c[8] - W5 * c[24];
  a0 += W4 * c[32] + W6 * c[48]; a1 += -W4 * c[32] - W2 * c[48]; a2 += -W4 * c[32] + W2 * c[48]; a3 += W4 * c[32] - W6 * c[48];
  b0 += W5 * c[40] + W7 * c[56]; b1 += -W1 * c[40] - W5 * c[56]; b2 += W7 * c[40] + W3 * c[56]; b3 += W3 * c[40] - W1 * c[56];
  out[0] = (a0 + b0) >> 20; out[7] = (a0 - b0) >> 20;
  out[1] = (a1 + b1) >> 20; out[6] = (a1 - b1) >> 20;
  out[2] = (a2 + b2) >> 20; out[5] = (a2 - b2) >> 20;
  out[3] = (a3 + b3) >> 20; out[4] = (a3 - b3) >> 20;
}
// Residual (or intra values) into dst: add = true adds to the prediction already there.
void idctPut(int16_t* blk, uint8_t* dst, int stride, bool add) {
  for(int r = 0; r < 8; ++r) idctRow(blk + 8 * r);
  for(int c = 0; c < 8; ++c) {
    int v[8]; idctCol(blk + c, v);
    for(int r = 0; r < 8; ++r) { uint8_t& d = dst[r * stride + c]; d = clip8(add ? d + v[r] : v[r]); }
  }
}

// Half-pel prediction of an n x n block (bilinear, rounding up as baseline H.263 does). Reads clamp at the edges.
void predict(const uint8_t* ref, int stride, int pw, int ph, int x, int y, int hx, int hy, uint8_t* dst, int n) {
  const bool inside = x >= 0 && y >= 0 && x + n + hx <= pw && y + n + hy <= ph;
  for(int r = 0; r < n; ++r) {
    uint8_t* d = dst + r * stride;
    if(inside) {
      const uint8_t* s0 = ref + (y + r) * stride + x;
      const uint8_t* s1 = s0 + stride;
      if(!hx && !hy) memcpy(d, s0, n);
      else if(hx && !hy) for(int c = 0; c < n; ++c) d[c] = uint8_t((s0[c] + s0[c + 1] + 1) >> 1);
      else if(!hx && hy) for(int c = 0; c < n; ++c) d[c] = uint8_t((s0[c] + s1[c] + 1) >> 1);
      else for(int c = 0; c < n; ++c) d[c] = uint8_t((s0[c] + s0[c + 1] + s1[c] + s1[c + 1] + 2) >> 2);
      continue;
    }
    auto at = [&](int xx, int yy) {
      xx = xx < 0 ? 0 : xx >= pw ? pw - 1 : xx; yy = yy < 0 ? 0 : yy >= ph ? ph - 1 : yy;
      return int(ref[yy * stride + xx]);
    };
    for(int c = 0; c < n; ++c) {
      const int X = x + c, Y = y + r;
      d[c] = uint8_t((at(X, Y) + at(X + hx, Y) + at(X, Y + hy) + at(X + hx, Y + hy) + 2) >> 2);   // also right when hx/hy = 0
    }
  }
}

// TCOEF of one block (from scan position `start`), dequantised (section 6.2.1) into blk.
bool readCoefficients(H263Bits& b, int16_t* blk, int start, int quant) {
  int i = start;
  for(;;) {
    const int idx = vlcTcoef.read(b);
    if(idx < 0) return false;
    int run, level; bool last;
    if(idx == TC_ESCAPE) {
      last = b.get1(); run = int(b.get(6)); level = int8_t(b.get(8));
      if(level == 0 || level == -128) return false;   // forbidden in baseline
    } else {
      run = TC_RUN[idx]; level = TC_LEVEL[idx]; last = idx >= TC_FIRST_LAST;
      if(b.get1()) level = -level;
    }
    i += run;
    if(i > 63) return false;
    const int a = level < 0 ? -level : level;
    int rec = quant * (2 * a + 1) - (quant % 2 == 0 ? 1 : 0);
    if(rec > 2047) rec = 2047;
    blk[ZIGZAG[i]] = int16_t(level < 0 ? (rec > 2048 ? -2048 : -rec) : rec);
    ++i;
    if(last) return !b.over();
  }
}

int median3(int a, int b, int c) {
  if(a > b) { const int t = a; a = b; b = t; }
  return c < a ? a : c > b ? b : c;
}

}  // namespace

bool H263Decoder::begin(void* (*alloc)(size_t), void (*release)(void*)) {
  if(mem) return true;
  allocFn = alloc; releaseFn = release;
  if(!tablesUsers) {
    if(!vlcMcbpcI.build(MCBPC_I, 9, alloc) || !vlcMcbpcP.build(MCBPC_P, 28, alloc) || !vlcCbpy.build(CBPY, 16, alloc) ||
       !vlcMvd.build(MVD, 33, alloc) || !vlcTcoef.build(TCOEF, 103, alloc)) {
      for(Vlc* v : {&vlcMcbpcI, &vlcMcbpcP, &vlcCbpy, &vlcMvd, &vlcTcoef}) { if(v->t) release(v->t); v->t = nullptr; }
      return false;
    }
  }
  const size_t frame = size_t(MAX_W) * MAX_H * 3 / 2, mvBytes = size_t(MAX_W / 16) * (MAX_H / 16) * 2;
  mem = static_cast<uint8_t*>(alloc(2 * frame + mvBytes));
  if(!mem) {
    if(!tablesUsers) for(Vlc* v : {&vlcMcbpcI, &vlcMcbpcP, &vlcCbpy, &vlcMvd, &vlcTcoef}) { release(v->t); v->t = nullptr; }
    return false;
  }
  ++tablesUsers;
  memset(mem, 128, 2 * frame);
  mvs = reinterpret_cast<int8_t*>(mem + 2 * frame);
  w = h = 0; haveRef = false;
  return true;
}

void H263Decoder::end() {
  if(!mem) return;
  releaseFn(mem); mem = nullptr; mvs = nullptr;
  if(--tablesUsers == 0) for(Vlc* v : {&vlcMcbpcI, &vlcMcbpcP, &vlcCbpy, &vlcMvd, &vlcTcoef}) { releaseFn(v->t); v->t = nullptr; }
}

void H263Decoder::copyMacroblock(int mbx, int mby) {
  const Frame& d = frames[cur]; const Frame& s = frames[cur ^ 1];
  for(int r = 0; r < 16; ++r) memcpy(d.y.p + (mby * 16 + r) * d.y.stride + mbx * 16, s.y.p + (mby * 16 + r) * s.y.stride + mbx * 16, 16);
  for(int r = 0; r < 8; ++r) {
    memcpy(d.u.p + (mby * 8 + r) * d.u.stride + mbx * 8, s.u.p + (mby * 8 + r) * s.u.stride + mbx * 8, 8);
    memcpy(d.v.p + (mby * 8 + r) * d.v.stride + mbx * 8, s.v.p + (mby * 8 + r) * s.v.stride + mbx * 8, 8);
  }
}

// Section 6.1.1: median of left, above, above-right. Outside the picture: left 0, above-right 0; above row in another
// GOB that has a header (sliceRow) or outside: above and above-right take the left one.
void H263Decoder::predictMv(int mbx, int mby, int sliceRow, int& px, int& py) const {
  auto mv = [&](int x, int y, int k) { return int(mvs[(y * mbw + x) * 2 + k]); };
  const int ax = mbx > 0 ? mv(mbx - 1, mby, 0) : 0, ay = mbx > 0 ? mv(mbx - 1, mby, 1) : 0;
  if(mby == sliceRow) { px = ax; py = ay; return; }
  const int bx = mv(mbx, mby - 1, 0), by = mv(mbx, mby - 1, 1);
  const int cx = mbx + 1 < mbw ? mv(mbx + 1, mby - 1, 0) : 0, cy = mbx + 1 < mbw ? mv(mbx + 1, mby - 1, 1) : 0;
  px = median3(ax, bx, cx); py = median3(ay, by, cy);
}

bool H263Decoder::decodeMacroblock(H263Bits& b, int mbx, int mby, bool intraPicture, int& quant, int sliceRow) {
  int8_t* mv = mvs + (mby * mbw + mbx) * 2;
  int idx; bool intra, dq;
  if(!intraPicture) {
    if(b.get1()) { mv[0] = mv[1] = 0; copyMacroblock(mbx, mby); return !b.over(); }   // COD: not coded
    do { idx = vlcMcbpcP.read(b); if(idx < 0) return false; } while(idx == 20);
    if(idx & 16) { unsupported = "4MV"; return false; }
    intra = idx & 4; dq = idx & 8;
  } else {
    do { idx = vlcMcbpcI.read(b); if(idx < 0) return false; } while(idx == 8);
    intra = true; dq = idx & 4;
  }
  int cbpy = vlcCbpy.read(b);
  if(cbpy < 0) return false;
  if(!intra) cbpy ^= 15;
  if(dq) {
    static const int8_t DQ[4] = {-1, -2, 1, 2};
    quant += DQ[b.get(2)];
    quant = quant < 1 ? 1 : quant > 31 ? 31 : quant;
  }
  int mx = 0, my = 0;
  if(!intra) {
    int px, py; predictMv(mbx, mby, sliceRow, px, py);
    int v[2] = {px, py};
    for(int k = 0; k < 2; ++k) {
      const int code = vlcMvd.read(b);
      if(code < 0) return false;
      if(code) { int d = b.get1() ? -code : code; d += v[k]; v[k] = ((d + 32) & 63) - 32; }   // range -16..15.5 pels
    }
    mx = v[0]; my = v[1];
  }
  mv[0] = int8_t(mx); mv[1] = int8_t(my);

  const Frame& d = frames[cur]; const Frame& r = frames[cur ^ 1];
  uint8_t* dy = d.y.p + mby * 16 * d.y.stride + mbx * 16;
  uint8_t* du = d.u.p + mby * 8 * d.u.stride + mbx * 8;
  uint8_t* dv = d.v.p + mby * 8 * d.v.stride + mbx * 8;
  if(!intra) {   // prediction first, residuals are added below
    predict(r.y.p, r.y.stride, w, h, mbx * 16 + (mx >> 1), mby * 16 + (my >> 1), mx & 1, my & 1, dy, 16);
    const int cx = mbx * 8 + (mx >> 2), cy = mby * 8 + (my >> 2), hx = (mx & 3) != 0, hy = (my & 3) != 0;
    predict(r.u.p, r.u.stride, w / 2, h / 2, cx, cy, hx, hy, du, 8);
    predict(r.v.p, r.v.stride, w / 2, h / 2, cx, cy, hx, hy, dv, 8);
  }
  const int cbp = cbpy << 2 | (idx & 3);
  int16_t blk[64];
  for(int i = 0; i < 6; ++i) {
    const bool coded = cbp & (32 >> i);
    uint8_t* dst = i < 4 ? dy + (i >> 1) * 8 * d.y.stride + (i & 1) * 8 : i == 4 ? du : dv;
    const int stride = i < 4 ? d.y.stride : d.u.stride;
    if(intra) {
      memset(blk, 0, sizeof(blk));
      int dc = int(b.get(8));
      if(dc == 0 || dc == 128) return false;   // not used codes
      if(dc == 255) dc = 128;
      blk[0] = int16_t(dc * 8);
      if(coded && !readCoefficients(b, blk, 1, quant)) return false;
      idctPut(blk, dst, stride, false);
    } else if(coded) {
      memset(blk, 0, sizeof(blk));
      if(!readCoefficients(b, blk, 0, quant)) return false;
      idctPut(blk, dst, stride, true);
    }
  }
  return !b.over();
}

// GBSC (17 bits 0..01), possibly after zero stuffing to the byte boundary, then GN, GSBI (CPM), GFID, GQUANT.
static bool gobHeader(H263Bits& b, bool cpm, int& gn, int& quant) {
  const size_t save = b.pos;
  const int pad = int((8 - (b.pos & 7)) & 7);
  for(int t = 0; t < 2; ++t) {
    if(t == 1) { if(!pad || b.peek(pad) != 0) break; b.skip(pad); }
    if(b.peek(17) == 1) {
      b.skip(17);
      gn = int(b.get(5));
      if(cpm) b.skip(2);
      b.skip(2);                    // GFID
      quant = int(b.get(5));
      if(quant == 0) break;
      return true;
    }
  }
  b.pos = save;
  return false;
}

bool H263Decoder::decodePicture(H263Bits& b, bool intraPicture, int quant, bool cpm) {
  const int rowsPerGob = h > 288 ? 2 : 1, gobs = mbh / rowsPerGob;
  int sliceRow = 0;
  for(int g = 0; g < gobs; ++g) {
    if(g > 0) {
      int gn, q;
      if(gobHeader(b, cpm, gn, q)) {
        if(gn < g || gn >= gobs) return false;   // 31 = end of sequence too early, or out of order
        if(gn > g) {                              // GOBs missing: keep the previous picture there
          if(!haveRef) return false;
          for(int y = g * rowsPerGob; y < gn * rowsPerGob; ++y)
            for(int x = 0; x < mbw; ++x) { mvs[(y * mbw + x) * 2] = mvs[(y * mbw + x) * 2 + 1] = 0; copyMacroblock(x, y); }
          g = gn;
        }
        quant = q; sliceRow = g * rowsPerGob;
      }
    }
    if(tracePos && g < 36) { tracePos[g] = b.pos; traceQuant[g] = quant; }
    for(int y = g * rowsPerGob; y < (g + 1) * rowsPerGob; ++y)
      for(int x = 0; x < mbw; ++x)
        if(!decodeMacroblock(b, x, y, intraPicture, quant, sliceRow)) {
          // Conceal from (x, y) on with the previous picture.
          if(haveRef) for(int k = y * mbw + x; k < mbw * mbh; ++k) copyMacroblock(k % mbw, k / mbw);
          return false;
        }
  }
  return true;
}

H263Result H263Decoder::decode(const uint8_t* data, size_t len) {
  if(!mem) return H263_NO_MEMORY;
  H263Bits b(data, len);
  if(len < 8 || b.get(22) != 0x20) return H263_BAD;       // PSC 0000 0000 0000 0000 1000 00
  b.skip(8);                                              // TR
  if(!b.get1() || b.get1()) return H263_BAD;              // PTYPE bits 1, 2: "10"
  b.skip(3);                                              // split screen, document camera, freeze release
  static const int16_t SIZES[8][2] = {{0,0},{128,96},{176,144},{352,288},{704,576},{1408,1152},{0,0},{0,0}};
  const int fmt = int(b.get(3));
  if(fmt == 7) { unsupported = "H.263+ (PLUSPTYPE)"; return H263_UNSUPPORTED; }
  if(fmt == 0 || fmt > 4) { unsupported = fmt == 5 ? "16CIF" : "format"; return fmt == 5 ? H263_UNSUPPORTED : H263_BAD; }
  const bool inter = b.get1(), umv = b.get1(), sac = b.get1(), ap = b.get1(), pb = b.get1();
  if(umv || sac || ap || pb) {
    unsupported = umv ? "annex D (UMV)" : sac ? "annex E (SAC)" : ap ? "annex F (AP)" : "annex G (PB)";
    return H263_UNSUPPORTED;
  }
  const int quant = int(b.get(5));
  const bool cpm = b.get1();
  if(cpm) b.skip(2);                                      // PSBI
  while(b.get1()) { b.skip(8); if(b.over()) return H263_BAD; }   // PEI + PSPARE
  if(quant == 0) return H263_BAD;

  const int nw = SIZES[fmt][0], nh = SIZES[fmt][1];
  if(nw != w || nh != h) {   // new size: lay the planes out again, a P picture can't follow
    w = nw; h = nh; mbw = w / 16; mbh = h / 16; haveRef = false;
    const size_t frame = size_t(MAX_W) * MAX_H * 3 / 2;
    for(int i = 0; i < 2; ++i) {
      uint8_t* base = mem + i * frame;
      frames[i].y = {base, w};
      frames[i].u = {base + w * h, w / 2};
      frames[i].v = {base + w * h + (w / 2) * (h / 2), w / 2};
    }
  }
  if(inter && !haveRef) return H263_NEED_INTRA;
  cur ^= 1;                  // write the other frame; the shown one is the reference
  intraPic = !inter;
  unsupported = "";
  const bool ok = decodePicture(b, !inter, quant, cpm);
  if(!ok && *unsupported) { cur ^= 1; return H263_UNSUPPORTED; }   // keep showing the last good picture
  haveRef = true;
  return ok ? H263_OK : H263_DAMAGED;
}

void H263Decoder::toRgb565(uint16_t* dst, int dstStride, int num, int den) const {
  if(!w) return;
  const Frame& f = frames[cur];
  const int ow = w * num / den, oh = h * num / den;
  for(int oy = 0; oy < oh; ++oy) {
    const int sy = oy * den / num;
    const uint8_t* Y = f.y.p + sy * f.y.stride;
    const uint8_t* U = f.u.p + (sy >> 1) * f.u.stride;
    const uint8_t* V = f.v.p + (sy >> 1) * f.v.stride;
    uint16_t* o = dst + oy * dstStride;
    for(int ox = 0; ox < ow; ++ox) {
      const int sx = ox * den / num;
      const int c = (Y[sx] - 16) * 298, du = U[sx >> 1] - 128, dv = V[sx >> 1] - 128;
      const int R = (c + 409 * dv + 128) >> 8, G = (c - 100 * du - 208 * dv + 128) >> 8, B = (c + 516 * du + 128) >> 8;
      o[ox] = uint16_t((clip8(R) & 0xF8) << 8 | (clip8(G) & 0xFC) << 3 | clip8(B) >> 3);
    }
  }
}
