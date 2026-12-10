// PC test of HomePanel/mp4.cpp (run by tools/mp4_ref.py): Annex B H.264 (one access unit per AUD) + ADTS AAC ->
// mp4Write -> file; then mp4Open reads the file back and every video sample is compared with what was written.
//   mp4_test in.h264 in.aac out.mp4 frame_ms
#include "../HomePanel/mp4.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static std::vector<uint8_t> load(const char* p) {
  std::vector<uint8_t> v; FILE* f = fopen(p, "rb"); if(!f) { perror(p); exit(2); }
  uint8_t b[65536]; size_t n; while((n = fread(b, 1, sizeof b, f)) > 0) v.insert(v.end(), b, b + n); fclose(f); return v;
}
struct Ctx { FILE* f; };
static bool wr(void* c, const void* p, size_t n) { return fwrite(p, 1, n, static_cast<Ctx*>(c)->f) == n; }
static bool rd(void* c, uint32_t at, void* p, size_t n) {
  FILE* f = static_cast<Ctx*>(c)->f; return fseek(f, at, SEEK_SET) == 0 && fread(p, 1, n, f) == n;
}

int main(int argc, char** argv) {
  if(argc < 5) { fprintf(stderr, "usage: mp4_test in.h264 in.aac out.mp4 frame_ms\n"); return 2; }
  const std::vector<uint8_t> h = load(argv[1]), a = load(argv[2]);
  const uint32_t frameMs = uint32_t(atoi(argv[4]));
  // access units: split before each AUD (00 00 00 01 09 / 00 00 01 09)
  std::vector<size_t> starts;
  for(size_t i = 0; i + 4 < h.size(); ++i)
    if(h[i] == 0 && h[i+1] == 0 && h[i+2] == 1 && (h[i+3] & 0x1f) == 9) starts.push_back(i > 0 && h[i-1] == 0 ? i - 1 : i);
  starts.push_back(h.size());
  std::vector<uint8_t> store(8 << 20);
  std::vector<Mp4VideoSample> samples;
  uint8_t sps[128], pps[128]; size_t spsLen = 0, ppsLen = 0; size_t used = 0;
  for(size_t k = 0; k + 1 < starts.size(); ++k) {
    const uint8_t* au = h.data() + starts[k]; const size_t n = starts[k+1] - starts[k];
    bool idr = false;
    for(size_t i = 0; i + 3 < n; ++i) if(au[i] == 0 && au[i+1] == 0 && au[i+2] == 1 && (au[i+3] & 0x1f) == 5) idr = true;
    const long m = mp4AnnexBToAvcc(au, n, store.data() + used, store.size() - used, sps, spsLen, pps, ppsLen, sizeof sps);
    if(m < 0) { fprintf(stderr, "store full\n"); return 1; }
    if(!m) continue;
    samples.push_back({uint32_t(used), uint32_t(m), uint32_t(samples.size()) * frameMs, idr});
    used += size_t(m);
  }
  // ADTS -> raw frames + AudioSpecificConfig
  std::vector<uint8_t> aac; std::vector<uint32_t> sizes; uint8_t asc[2] = {0, 0}; uint32_t rate = 0;
  static const uint32_t RATES[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
  for(size_t i = 0; i + 7 <= a.size();) {
    if(a[i] != 0xff || (a[i+1] & 0xf0) != 0xf0) { fprintf(stderr, "bad adts\n"); return 1; }
    const int prot = !(a[i+1] & 1), profile = (a[i+2] >> 6) + 1, sfi = (a[i+2] >> 2) & 15;
    const int ch = ((a[i+2] & 1) << 2) | (a[i+3] >> 6);
    const size_t len = size_t(a[i+3] & 3) << 11 | size_t(a[i+4]) << 3 | (a[i+5] >> 5);
    const size_t head = prot ? 9 : 7;
    if(len < head || i + len > a.size()) break;
    asc[0] = uint8_t(profile << 3 | sfi >> 1); asc[1] = uint8_t((sfi & 1) << 7 | ch << 3); rate = RATES[sfi];
    aac.insert(aac.end(), a.begin() + long(i + head), a.begin() + long(i + len)); sizes.push_back(uint32_t(len - head));
    i += len;
  }
  Mp4Clip c = {};
  c.width = 352; c.height = 288;
  c.sps = sps; c.spsLen = spsLen; c.pps = pps; c.ppsLen = ppsLen;
  c.videoData = store.data(); c.video = samples.data(); c.videoCount = uint32_t(samples.size());
  c.durationMs = uint32_t(samples.size()) * frameMs;
  c.audioRate = rate; c.asc = asc; c.ascLen = 2; c.audioData = aac.data(); c.audioSizes = sizes.data(); c.audioCount = uint32_t(sizes.size());
  Ctx out = {fopen(argv[3], "wb")};
  Mp4Io wio = {&out, wr, rd, 0};
  if(!out.f || !mp4Write(c, wio)) { fprintf(stderr, "write failed\n"); return 1; }
  fclose(out.f);
  // read back
  Ctx in = {fopen(argv[3], "rb")};
  fseek(in.f, 0, SEEK_END); const uint32_t size = uint32_t(ftell(in.f));
  Mp4Io rio = {&in, wr, rd, size};
  Mp4Reader r;
  if(!mp4Open(r, rio, malloc, free)) { fprintf(stderr, "mp4Open failed\n"); return 1; }
  int bad = 0;
  if(r.count != samples.size() || r.width != 352 || r.height != 288 || r.spsLen != spsLen || memcmp(r.sps, sps, spsLen) ||
     r.ppsLen != ppsLen || memcmp(r.pps, pps, ppsLen) || !r.hasAudio) ++bad;
  std::vector<uint8_t> buf;
  for(uint32_t i = 0; i < r.count && i < samples.size(); ++i) {
    buf.resize(r.sizes[i]);
    if(r.sizes[i] != samples[i].size || !rd(&in, r.offsets[i], buf.data(), buf.size()) ||
       memcmp(buf.data(), store.data() + samples[i].offset, buf.size()) || r.timesMs[i] != samples[i].timeMs) ++bad;
  }
  printf("video %zu samples (%zu key), audio %zu frames at %u Hz, file %u bytes, read back %u samples, %d mismatches, "
         "duration %u ms\n", samples.size(), size_t(std::count_if(samples.begin(), samples.end(), [](const Mp4VideoSample& s) { return s.key; })),
         sizes.size(), rate, size, r.count, bad, r.durationMs);
  mp4Close(r, free); fclose(in.f);
  return bad ? 1 : 0;
}
