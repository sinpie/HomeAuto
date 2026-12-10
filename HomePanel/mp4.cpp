#include "mp4.h"
#include <string.h>
#include <vector>

namespace {
struct Out {
  std::vector<uint8_t> b;
  void u8(uint32_t v) { b.push_back(uint8_t(v)); }
  void u16(uint32_t v) { u8(v >> 8); u8(v); }
  void u24(uint32_t v) { u8(v >> 16); u16(v); }
  void u32(uint32_t v) { u16(v >> 16); u16(v); }
  void zero(size_t n) { b.insert(b.end(), n, 0); }
  void bytes(const void* p, size_t n) { const uint8_t* q = static_cast<const uint8_t*>(p); b.insert(b.end(), q, q + n); }
  void tag(const char* t) { bytes(t, 4); }
  size_t open(const char* t) { const size_t at = b.size(); u32(0); tag(t); return at; }
  size_t full(const char* t, uint8_t version, uint32_t flags) { const size_t at = open(t); u8(version); u24(flags); return at; }
  void close(size_t at) { const uint32_t n = uint32_t(b.size() - at); b[at] = n >> 24; b[at+1] = n >> 16; b[at+2] = n >> 8; b[at+3] = n; }
  void matrix() { const uint32_t m[9] = {0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000}; for(uint32_t v : m) u32(v); }
};

void dinf(Out& o) {
  const size_t d = o.open("dinf");
  const size_t r = o.full("dref", 0, 0); o.u32(1);
  const size_t u = o.full("url ", 0, 1); o.close(u);
  o.close(r); o.close(d);
}
void hdlr(Out& o, const char* type, const char* name) {
  const size_t h = o.full("hdlr", 0, 0);
  o.u32(0); o.tag(type); o.zero(12); o.bytes(name, strlen(name) + 1);
  o.close(h);
}
void mdhd(Out& o, uint32_t scale, uint32_t duration) {
  const size_t m = o.full("mdhd", 0, 0);
  o.u32(0); o.u32(0); o.u32(scale); o.u32(duration); o.u16(0x55c4); o.u16(0);   // language "und"
  o.close(m);
}
void tkhd(Out& o, uint32_t id, uint32_t durationMs, bool audio, uint16_t w, uint16_t h) {
  const size_t t = o.full("tkhd", 0, 3);
  o.u32(0); o.u32(0); o.u32(id); o.u32(0); o.u32(durationMs); o.zero(8);
  o.u16(0); o.u16(audio ? 1 : 0); o.u16(audio ? 0x0100 : 0); o.u16(0);
  o.matrix(); o.u32(uint32_t(w) << 16); o.u32(uint32_t(h) << 16);
  o.close(t);
}
void oneChunk(Out& o, uint32_t count, uint32_t offset) {
  const size_t c = o.full("stsc", 0, 0); o.u32(1); o.u32(1); o.u32(count); o.u32(1); o.close(c);
  const size_t s = o.full("stco", 0, 0); o.u32(1); o.u32(offset); o.close(s);
}
void descriptor(Out& o, uint8_t tag, size_t len) { o.u8(tag); o.u8(uint8_t(len)); }   // every length here < 128

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
}  // namespace

long mp4AnnexBToAvcc(const uint8_t* in, size_t n, uint8_t* out, size_t room,
                     uint8_t* sps, size_t& spsLen, uint8_t* pps, size_t& ppsLen, size_t paramCap) {
  size_t i = 0, used = 0;
  bool slice = false;
  auto startAt = [&](size_t k) { return k + 3 <= n && in[k] == 0 && in[k+1] == 0 && in[k+2] == 1; };
  while(i < n && !startAt(i)) ++i;
  while(i < n) {
    const size_t nal = i + 3;
    size_t end = nal;
    while(end < n && !startAt(end)) ++end;
    size_t stop = end;   // a 4-byte start code's leading zero belongs to it, not to this NAL
    while(stop > nal && in[stop - 1] == 0 && end < n) --stop;
    if(stop > nal) {
      const uint8_t type = in[nal] & 0x1f;
      const size_t len = stop - nal;
      if(type == 7) { if(!spsLen && len <= paramCap) { memcpy(sps, in + nal, len); spsLen = len; } }
      else if(type == 8) { if(!ppsLen && len <= paramCap) { memcpy(pps, in + nal, len); ppsLen = len; } }
      else if(type != 9 && type != 6) {   // no access unit delimiters or SEI in the file
        if(used + 4 + len > room) return -1;
        out[used] = uint8_t(len >> 24); out[used+1] = uint8_t(len >> 16); out[used+2] = uint8_t(len >> 8); out[used+3] = uint8_t(len);
        memcpy(out + used + 4, in + nal, len);
        used += 4 + len;
        if(type >= 1 && type <= 5) slice = true;
      }
    }
    i = end;
  }
  return slice ? long(used) : 0;
}

bool mp4Write(const Mp4Clip& c, Mp4Io& io) {
  if(!c.videoCount || !c.spsLen || !c.ppsLen || c.spsLen < 4) return false;
  uint32_t videoBytes = 0, audioBytes = 0;
  for(uint32_t i = 0; i < c.videoCount; ++i) videoBytes += c.video[i].size;
  for(uint32_t i = 0; i < c.audioCount; ++i) audioBytes += c.audioSizes[i];
  const bool audio = c.audioCount && c.ascLen && c.audioRate;

  Out head;
  const size_t f = head.open("ftyp"); head.tag("isom"); head.u32(0x200); head.tag("isom"); head.tag("iso2");
  head.tag("avc1"); head.tag("mp41"); head.close(f);
  const uint32_t mdatAt = uint32_t(head.b.size());
  head.u32(8 + videoBytes + (audio ? audioBytes : 0)); head.tag("mdat");
  const uint32_t videoAt = mdatAt + 8, audioAt = videoAt + videoBytes;

  const uint32_t audioSamples = audio ? c.audioCount * 1024 : 0;
  const uint32_t audioMs = audio ? uint32_t(uint64_t(audioSamples) * 1000 / c.audioRate) : 0;
  const uint32_t movieMs = c.durationMs > audioMs ? c.durationMs : audioMs;

  Out m;
  const size_t moov = m.open("moov");
  const size_t mv = m.full("mvhd", 0, 0);
  m.u32(0); m.u32(0); m.u32(1000); m.u32(movieMs); m.u32(0x10000); m.u16(0x0100); m.zero(10); m.matrix(); m.zero(24);
  m.u32(audio ? 3 : 2);
  m.close(mv);

  // video track (timescale 1000: sample times in ms)
  {
    const size_t trak = m.open("trak");
    tkhd(m, 1, c.durationMs, false, c.width, c.height);
    const size_t mdia = m.open("mdia");
    mdhd(m, 1000, c.durationMs);
    hdlr(m, "vide", "VideoHandler");
    const size_t minf = m.open("minf");
    const size_t vm = m.full("vmhd", 0, 1); m.zero(8); m.close(vm);
    dinf(m);
    const size_t stbl = m.open("stbl");
    const size_t stsd = m.full("stsd", 0, 0); m.u32(1);
    const size_t avc1 = m.open("avc1");
    m.zero(6); m.u16(1); m.zero(16); m.u16(c.width); m.u16(c.height); m.u32(0x480000); m.u32(0x480000); m.u32(0);
    m.u16(1); m.zero(32); m.u16(0x18); m.u16(0xffff);
    const size_t avcc = m.open("avcC");
    m.u8(1); m.u8(c.sps[1]); m.u8(c.sps[2]); m.u8(c.sps[3]); m.u8(0xff); m.u8(0xe1);
    m.u16(uint32_t(c.spsLen)); m.bytes(c.sps, c.spsLen); m.u8(1); m.u16(uint32_t(c.ppsLen)); m.bytes(c.pps, c.ppsLen);
    m.close(avcc); m.close(avc1); m.close(stsd);
    // stts: runs of equal durations (the last sample lasts until durationMs)
    {
      const size_t at = m.full("stts", 0, 0);
      const size_t countAt = m.b.size(); m.u32(0);
      uint32_t runs = 0, runLen = 0, runDelta = 0;
      for(uint32_t i = 0; i < c.videoCount; ++i) {
        const uint32_t next = i + 1 < c.videoCount ? c.video[i+1].timeMs : c.durationMs;
        const uint32_t d = next > c.video[i].timeMs ? next - c.video[i].timeMs : 1;
        if(runLen && d == runDelta) { ++runLen; continue; }
        if(runLen) { m.u32(runLen); m.u32(runDelta); ++runs; }
        runLen = 1; runDelta = d;
      }
      if(runLen) { m.u32(runLen); m.u32(runDelta); ++runs; }
      m.b[countAt] = runs >> 24; m.b[countAt+1] = runs >> 16; m.b[countAt+2] = runs >> 8; m.b[countAt+3] = runs;
      m.close(at);
    }
    {
      const size_t at = m.full("stss", 0, 0);
      uint32_t keys = 0; for(uint32_t i = 0; i < c.videoCount; ++i) keys += c.video[i].key;
      m.u32(keys); for(uint32_t i = 0; i < c.videoCount; ++i) if(c.video[i].key) m.u32(i + 1);
      m.close(at);
    }
    {
      const size_t at = m.full("stsz", 0, 0);
      m.u32(0); m.u32(c.videoCount); for(uint32_t i = 0; i < c.videoCount; ++i) m.u32(c.video[i].size);
      m.close(at);
    }
    oneChunk(m, c.videoCount, videoAt);
    m.close(stbl); m.close(minf); m.close(mdia); m.close(trak);
  }
  if(audio) {
    const size_t trak = m.open("trak");
    tkhd(m, 2, audioMs, true, 0, 0);
    const size_t mdia = m.open("mdia");
    mdhd(m, c.audioRate, audioSamples);
    hdlr(m, "soun", "SoundHandler");
    const size_t minf = m.open("minf");
    const size_t sm = m.full("smhd", 0, 0); m.u32(0); m.close(sm);
    dinf(m);
    const size_t stbl = m.open("stbl");
    const size_t stsd = m.full("stsd", 0, 0); m.u32(1);
    const size_t mp4a = m.open("mp4a");
    m.zero(6); m.u16(1); m.zero(8); m.u16(1); m.u16(16); m.u16(0); m.u16(0); m.u32(c.audioRate << 16);
    const size_t esds = m.full("esds", 0, 0);
    const size_t dsi = 2 + c.ascLen, dcd = 13 + dsi, es = 3 + 2 + dcd + 3;
    descriptor(m, 3, es); m.u16(2); m.u8(0);
    descriptor(m, 4, dcd); m.u8(0x40); m.u8(0x15); m.u24(1536); m.u32(32000); m.u32(16000);
    descriptor(m, 5, c.ascLen); m.bytes(c.asc, c.ascLen);
    descriptor(m, 6, 1); m.u8(2);
    m.close(esds); m.close(mp4a); m.close(stsd);
    const size_t st = m.full("stts", 0, 0); m.u32(1); m.u32(c.audioCount); m.u32(1024); m.close(st);
    const size_t sz = m.full("stsz", 0, 0); m.u32(0); m.u32(c.audioCount);
    for(uint32_t i = 0; i < c.audioCount; ++i) m.u32(c.audioSizes[i]);
    m.close(sz);
    oneChunk(m, c.audioCount, audioAt);
    m.close(stbl); m.close(minf); m.close(mdia); m.close(trak);
  }
  m.close(moov);

  if(!io.write(io.ctx, head.b.data(), head.b.size())) return false;
  // video samples: from the store, in order
  for(uint32_t i = 0; i < c.videoCount; ++i)
    if(!io.write(io.ctx, c.videoData + c.video[i].offset, c.video[i].size)) return false;
  if(audio && audioBytes && !io.write(io.ctx, c.audioData, audioBytes)) return false;
  return io.write(io.ctx, m.b.data(), m.b.size());
}

// ---- reader ----
namespace {
struct Box { uint32_t at, size; char type[5]; };
bool readBox(Mp4Io& io, uint32_t at, uint32_t end, Box& b) {
  uint8_t h[8];
  if(at + 8 > end || !io.read(io.ctx, at, h, 8)) return false;
  b.at = at; b.size = be32(h); memcpy(b.type, h + 4, 4); b.type[4] = 0;
  return b.size >= 8 && b.size <= end - at;   // no 64-bit sizes in these files
}
bool find(Mp4Io& io, uint32_t from, uint32_t end, const char* type, Box& out) {
  Box b;
  int boxes = 0;   // a damaged file made of tiny boxes must not keep the reader (and the card) busy
  for(uint32_t at = from; boxes < 512 && readBox(io, at, end, b); at += b.size, ++boxes)
    if(!memcmp(b.type, type, 4)) { out = b; return true; }
  return false;
}
// A table box's body (after version/flags) into memory, capped.
uint8_t* body(Mp4Io& io, const Box& b, uint32_t skip, void* (*alloc)(size_t), void (*release)(void*)) {
  if(b.size < 8 + skip) return nullptr;
  const uint32_t n = b.size - 8 - skip;
  if(n > 4u << 20) return nullptr;
  uint8_t* p = static_cast<uint8_t*>(alloc(n ? n : 1));
  if(p && n && !io.read(io.ctx, b.at + 8 + skip, p, n)) { release(p); return nullptr; }
  return p;
}
}  // namespace

bool mp4Open(Mp4Reader& r, Mp4Io& io, void* (*alloc)(size_t), void (*release)(void*)) {
  r = Mp4Reader();
  Box moov, trak;
  if(!find(io, 0, io.size, "moov", moov)) return false;
  const uint32_t moovEnd = moov.at + moov.size;
  bool found = false;
  Box stbl; uint32_t timescale = 0;
  for(uint32_t at = moov.at + 8; readBox(io, at, moovEnd, trak); at += trak.size) {
    if(memcmp(trak.type, "trak", 4)) continue;
    Box mdia, hd, minf, md;
    const uint32_t te = trak.at + trak.size;
    if(!find(io, trak.at + 8, te, "mdia", mdia)) continue;
    const uint32_t me = mdia.at + mdia.size;
    if(!find(io, mdia.at + 8, me, "hdlr", hd) || !find(io, mdia.at + 8, me, "mdhd", md)) continue;
    uint8_t ht[4]; if(!io.read(io.ctx, hd.at + 16, ht, 4)) continue;
    if(!memcmp(ht, "soun", 4)) { r.hasAudio = true; continue; }
    if(memcmp(ht, "vide", 4) || found) continue;
    uint8_t mh[24]; if(!io.read(io.ctx, md.at + 8, mh, 24)) continue;
    timescale = mh[0] == 1 ? 0 : be32(mh + 12);   // version 0 only
    if(!timescale || !find(io, mdia.at + 8, me, "minf", minf) || !find(io, minf.at + 8, minf.at + minf.size, "stbl", stbl)) continue;
    found = true;
  }
  if(!found) return false;
  const uint32_t se = stbl.at + stbl.size;
  Box stsd, stsz, stco, stsc, stts;
  if(!find(io, stbl.at + 8, se, "stsd", stsd) || !find(io, stbl.at + 8, se, "stsz", stsz) ||
     !find(io, stbl.at + 8, se, "stco", stco) || !find(io, stbl.at + 8, se, "stsc", stsc) ||
     !find(io, stbl.at + 8, se, "stts", stts)) return false;
  // stsd -> avc1 -> avcC
  Box avc1, avcC;
  if(!readBox(io, stsd.at + 16, stsd.at + stsd.size, avc1) || memcmp(avc1.type, "avc1", 4)) return false;
  uint8_t dims[4]; if(!io.read(io.ctx, avc1.at + 32, dims, 4)) return false;
  r.width = be16(dims); r.height = be16(dims + 2);
  if(!find(io, avc1.at + 8 + 78, avc1.at + avc1.size, "avcC", avcC) || avcC.size > 8 + 256) return false;
  uint8_t cfg[256]; const uint32_t cn = avcC.size - 8;
  if(!io.read(io.ctx, avcC.at + 8, cfg, cn) || cn < 7) return false;
  {
    uint32_t p = 5;
    const int nsps = cfg[p++] & 0x1f;
    for(int i = 0; i < nsps; ++i) {
      if(p + 2 > cn) return false;
      const uint32_t l = be16(cfg + p); p += 2;
      if(p + l > cn) return false;
      if(!r.spsLen && l <= sizeof(r.sps)) { memcpy(r.sps, cfg + p, l); r.spsLen = l; }
      p += l;
    }
    if(p >= cn) return false;
    const int npps = cfg[p++];
    for(int i = 0; i < npps; ++i) {
      if(p + 2 > cn) return false;
      const uint32_t l = be16(cfg + p); p += 2;
      if(p + l > cn) return false;
      if(!r.ppsLen && l <= sizeof(r.pps)) { memcpy(r.pps, cfg + p, l); r.ppsLen = l; }
      p += l;
    }
    if(!r.spsLen || !r.ppsLen) return false;
  }
  uint8_t* sz = body(io, stsz, 4, alloc, release);
  uint8_t* co = body(io, stco, 4, alloc, release);
  uint8_t* sc = body(io, stsc, 4, alloc, release);
  uint8_t* ts = body(io, stts, 4, alloc, release);
  bool ok = sz && co && sc && ts;
  const uint32_t szN = stsz.size - 12, coN = stco.size - 12, scN = stsc.size - 12, tsN = stts.size - 12;
  uint32_t count = 0;
  if(ok) { ok = szN >= 8 && be32(sz) == 0; count = ok ? be32(sz + 4) : 0; ok = ok && count && count <= 100000 && 8 + 4ull * count <= szN; }
  if(ok) {
    r.offsets = static_cast<uint32_t*>(alloc(4 * count));
    r.sizes = static_cast<uint32_t*>(alloc(4 * count));
    r.timesMs = static_cast<uint32_t*>(alloc(4 * count));
    ok = r.offsets && r.sizes && r.timesMs;
  }
  if(ok) {
    for(uint32_t i = 0; i < count; ++i) r.sizes[i] = be32(sz + 8 + 4 * i);
    // chunks: stsc runs over stco offsets
    const uint32_t chunks = coN >= 4 ? be32(co) : 0, runs = scN >= 4 ? be32(sc) : 0;
    ok = chunks && runs && 4 + 4ull * chunks <= coN && 4 + 12ull * runs <= scN;
    uint32_t s = 0;
    for(uint32_t k = 0; ok && k < runs && s < count; ++k) {
      const uint32_t first = be32(sc + 4 + 12 * k), per = be32(sc + 8 + 12 * k);
      const uint32_t last = k + 1 < runs ? be32(sc + 4 + 12 * (k + 1)) : chunks + 1;
      if(!first || !per || last <= first) { ok = false; break; }
      for(uint32_t ch = first; ch < last && ch <= chunks && s < count; ++ch) {
        uint32_t off = be32(co + 4 * ch);   // co + 4 + 4 * (ch - 1)
        for(uint32_t j = 0; j < per && s < count; ++j) { r.offsets[s] = off; off += r.sizes[s]; ++s; }
      }
    }
    ok = ok && s == count;
    // times
    const uint32_t entries = tsN >= 4 ? be32(ts) : 0;
    ok = ok && entries && 4 + 8ull * entries <= tsN;
    uint64_t t = 0; s = 0;
    for(uint32_t k = 0; ok && k < entries && s < count; ++k) {
      const uint32_t n = be32(ts + 4 + 8 * k), d = be32(ts + 8 + 8 * k);
      for(uint32_t j = 0; j < n && s < count; ++j) { r.timesMs[s++] = uint32_t(t * 1000 / timescale); t += d; }
    }
    while(ok && s < count) { r.timesMs[s] = s ? r.timesMs[s-1] + 66 : 0; ++s; }
    ok = ok && t * 1000 / timescale <= 10u * 60 * 1000;   // our clips are 30 s: a damaged table must not "play" for hours
    r.durationMs = uint32_t(t * 1000 / timescale);
    for(uint32_t i = 0; ok && i < count; ++i) ok = r.offsets[i] <= io.size && r.sizes[i] <= io.size - r.offsets[i];
  }
  for(uint8_t* t : {sz, co, sc, ts}) if(t) release(t);
  if(!ok) { mp4Close(r, release); return false; }
  r.count = count;
  return true;
}

void mp4Close(Mp4Reader& r, void (*release)(void*)) {
  if(r.offsets) release(r.offsets);
  if(r.sizes) release(r.sizes);
  if(r.timesMs) release(r.timesMs);
  r.offsets = r.sizes = r.timesMs = nullptr; r.count = 0;
}
