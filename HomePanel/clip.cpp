#include "clip.h"
#include "h263.h"
#include "mp4.h"
#include <Arduino.h>
#include <FS.h>
#include <SD_MMC.h>
#include <esp_heap_caps.h>
#include <sys/time.h>
#include <algorithm>
#include "esp_h264_enc_single_hw.h"
#include "esp_h264_dec_sw.h"
extern "C" {
#include "esp_h264_alloc.h"   // has no extern "C" of its own
}
#include "esp_aac_enc.h"
#include "driver/jpeg_encode.h"
#include "driver/jpeg_decode.h"
#include "src/g723/g723_pcm.h"

namespace {
// ---- limits ----
constexpr const char* DIR_CALLS = "/calls";
constexpr uint32_t STORE_MAX = 2u << 20;          // encoded pictures of one clip (300 kbit/s x 30 s = 1.1 MB)
constexpr uint32_t SAMPLES_MAX = 1200;            // pictures of one clip (the station sends about 7.5 a second)
constexpr uint32_t VOICE_RATE = 8000;
constexpr uint32_t MIX_SAMPLES = VOICE_RATE * CLIP_MS / 1000;
constexpr int MAX_W = 704, MAX_H = 576;           // 4CIF, the largest H.263 picture the decoder takes
constexpr uint64_t CLIP_RESERVE = 3ull << 20;     // keep this much free for the next clip and its screenshot
constexpr uint32_t CLIP_FREE_BATCH = 5;           // no clip left: free this many clips' worth of screenshots
constexpr uint32_t CLIP_TYPICAL = 1u << 20;       // a clip's size before any has been written
constexpr int ENTRIES_MAX = 4096;
constexpr int VIEW_W = 704, VIEW_H = 576;         // the viewer's picture (CIF twice as large)

void* psram(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
void psramFree(void* p) { heap_caps_free(p); }

// ---- shared state ----
portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;   // status, arm, viewer handoff
SemaphoreHandle_t listLock = nullptr;              // entries (the task changes them, the UI copies pages)
TaskHandle_t task = nullptr;
bool mounted = false;
volatile bool testRunning = false;   // CLIP TEST records: a call's pictures and voice stay out of the recorder meanwhile
TaskHandle_t testHandle = nullptr;
bool testOwns() { return testRunning && xTaskGetCurrentTaskHandle() != testHandle; }   // true for any task but the test's
bool cardPins = false;          // the slot's pins and power channel were accepted
uint8_t cardTrouble = 0;        // a write failed: the card is looked at on the next idle check
uint32_t cardCheckAt = 0;
uint8_t cardMounts = 0;         // mount tries after boot (capped: see cardCheck)
ClipEntry* entries = nullptr; int entryCount = 0;
ClipStatus st = {};
volatile uint64_t armedId = 0;
volatile uint32_t armedAt = 0;                    // millis() of clipArm: an arm without a picture expires
uint32_t avgClip = CLIP_TYPICAL;

// ---- recording (video task while active; the clip task while writing) ----
enum RecState : uint8_t { REC_IDLE, REC_ACTIVE, REC_WRITING };
volatile RecState recState = REC_IDLE;
struct Rec {
  uint64_t id;
  uint32_t t0;                     // millis() of the first picture
  uint16_t w, h;
  esp_h264_enc_handle_t enc;
  uint8_t* yuv; uint32_t yuvLen;   // O_UYY_E_VYY input
  uint8_t* out; uint32_t outLen;   // Annex B output
  uint8_t* store; uint32_t storeUsed;
  Mp4VideoSample* samples; uint32_t count;
  uint8_t sps[64], pps[64]; size_t spsLen, ppsLen;
  uint16_t* photo;                 // first picture, RGB565 w x h
  int16_t* mix; int32_t nextVoice; bool voiced;
  void* g723;                      // G.723.1 decoder context (g723_pcm_size bytes)
  int16_t pcm[G723_PCM_SAMPLES];
  uint32_t endMs;
} rec = {};

bool recMemory() {
  if(rec.store) return true;
  rec.store = static_cast<uint8_t*>(psram(STORE_MAX));
  rec.samples = static_cast<Mp4VideoSample*>(psram(sizeof(Mp4VideoSample) * SAMPLES_MAX));
  rec.mix = static_cast<int16_t*>(psram(MIX_SAMPLES * 2));
  rec.photo = static_cast<uint16_t*>(psram(MAX_W * MAX_H * 2));
  rec.g723 = psram(g723_pcm_size());
  uint32_t a = 0;
  const uint32_t frame = MAX_W * MAX_H * 3 / 2;
  rec.yuv = static_cast<uint8_t*>(esp_h264_aligned_calloc(16, 1, frame, &a, ESP_H264_MEM_SPIRAM)); rec.yuvLen = a;
  rec.out = static_cast<uint8_t*>(esp_h264_aligned_calloc(16, 1, frame, &a, ESP_H264_MEM_SPIRAM)); rec.outLen = a;
  if(rec.store && rec.samples && rec.mix && rec.photo && rec.g723 && rec.yuv && rec.out) return true;
  psramFree(rec.store); psramFree(rec.samples); psramFree(rec.mix); psramFree(rec.photo); psramFree(rec.g723);
  if(rec.yuv) esp_h264_free(rec.yuv);
  if(rec.out) esp_h264_free(rec.out);
  rec.store = nullptr; rec.samples = nullptr; rec.mix = nullptr; rec.photo = nullptr; rec.g723 = nullptr;
  rec.yuv = rec.out = nullptr;
  return false;
}

// The recording buffers (about 4.5 MB of PSRAM) are held only from a clip's first picture until it is written:
// calls are rare, the memory is the map's and the video's the rest of the time. Only while recState is not REC_ACTIVE
// and before it goes back to REC_IDLE (then the video task may start the next clip and allocate again).
void recRelease() {
  psramFree(rec.store); psramFree(rec.samples); psramFree(rec.mix); psramFree(rec.photo); psramFree(rec.g723);
  if(rec.yuv) esp_h264_free(rec.yuv);
  if(rec.out) esp_h264_free(rec.out);
  rec.store = nullptr; rec.samples = nullptr; rec.mix = nullptr; rec.photo = nullptr; rec.g723 = nullptr;
  rec.yuv = rec.out = nullptr;
}

// Internal RAM at each step of a clip (CLIP prints it): the codecs' own allocations are not ours to size.
uint32_t memAt[6] = {};   // 0 before encoder, 1 encoder open, 2 jpeg, 3 aac, 4 mp4 written, 5 lowest ever
void memMark(int i) {
  memAt[i] = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  memAt[5] = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
}
void setLast(const char* s) {
  portENTER_CRITICAL(&mux); snprintf(st.last, sizeof(st.last), "%s", s); portEXIT_CRITICAL(&mux);
}

struct Pic { int w, h; const uint8_t *Y, *U, *V; int ys, us, vs; };   // 4:2:0 planes
inline uint16_t rgb565(int y, int u, int v);

// 4:2:0 planes -> the encoder's O_UYY_E_VYY: even lines "u y y", odd lines "v y y" (one chroma sample per 2 Y).
void toOuev(const Pic& d, uint8_t* dst, int w, int h) {
  const uint8_t *Y = d.Y, *U = d.U, *V = d.V; const int ys = d.ys, us = d.us, vs = d.vs;
  for(int r = 0; r < h; ++r) {
    const uint8_t* yl = Y + r * ys;
    const uint8_t* cl = (r & 1) ? V + (r >> 1) * vs : U + (r >> 1) * us;
    uint8_t* o = dst + size_t(r) * w * 3 / 2;
    for(int x = 0; x < w; x += 2) { *o++ = cl[x >> 1]; *o++ = yl[x]; *o++ = yl[x + 1]; }
  }
}

void finishRecording();   // video task: hand the clip to the clip task

bool startRecording(const Pic& d, uint64_t id) {
  const int w = d.w, h = d.h;
  if(w < 80 || h < 80 || w > MAX_W || h > MAX_H || (w & 15) || (h & 15)) { setLast("picture size"); return false; }
  if(!recMemory()) { setLast("no memory"); return false; }
  esp_h264_enc_cfg_hw_t cfg = {};
  cfg.pic_type = ESP_H264_RAW_FMT_O_UYY_E_VYY;
  cfg.gop = 30; cfg.fps = 15;
  cfg.res.width = uint16_t(w); cfg.res.height = uint16_t(h);
  cfg.rc.bitrate = 300000; cfg.rc.qp_min = 24; cfg.rc.qp_max = 40;
  rec.enc = nullptr;
  memMark(0);
  if(esp_h264_enc_hw_new(&cfg, &rec.enc) != ESP_H264_ERR_OK || esp_h264_enc_open(rec.enc) != ESP_H264_ERR_OK) {
    if(rec.enc) esp_h264_enc_del(rec.enc);
    rec.enc = nullptr; setLast("encoder failed"); recRelease(); return false;
  }
  memMark(1);
  rec.id = id; rec.t0 = millis(); rec.w = uint16_t(w); rec.h = uint16_t(h);
  rec.storeUsed = 0; rec.count = 0; rec.spsLen = rec.ppsLen = 0; rec.endMs = 0;
  memset(rec.mix, 0, MIX_SAMPLES * 2); rec.nextVoice = -1; rec.voiced = false;
  g723_pcm_init(rec.g723);
  for(int r = 0; r < h; ++r)   // the screenshot: the first picture (same conversion as playback)
    for(int x = 0; x < w; ++x)
      rec.photo[r * w + x] = rgb565(d.Y[r * d.ys + x], d.U[(r >> 1) * d.us + (x >> 1)], d.V[(r >> 1) * d.vs + (x >> 1)]);
  recState = REC_ACTIVE;
  portENTER_CRITICAL(&mux); st.recording = true; portEXIT_CRITICAL(&mux);
  return true;
}

// ---- the card ----
uint64_t idOf(const char* name, bool& video) {   // "c<digits>.mp4" / ".jpg"
  if(name[0] == '/') { const char* s = strrchr(name, '/'); name = s ? s + 1 : name; }
  if(name[0] != 'c') return 0;
  char* end = nullptr;
  const uint64_t id = strtoull(name + 1, &end, 10);
  if(!end || !id) return 0;
  if(!strcmp(end, ".mp4")) video = true; else if(!strcmp(end, ".jpg")) video = false; else return 0;
  return id;
}
void pathOf(char* out, size_t n, uint64_t id, const char* ext) {
  snprintf(out, n, "%s/c%llu.%s", DIR_CALLS, (unsigned long long)id, ext);
}
int findEntry(uint64_t id) {   // entries are sorted by id (oldest first); call with listLock held
  int lo = 0, hi = entryCount - 1;
  while(lo <= hi) { const int m = (lo + hi) / 2; if(entries[m].id == id) return m; if(entries[m].id < id) lo = m + 1; else hi = m - 1; }
  return -lo - 1;
}
void entrySet(uint64_t id, bool video, uint32_t bytes) {   // bytes 0: that file is gone
  xSemaphoreTake(listLock, portMAX_DELAY);
  int i = findEntry(id);
  if(i < 0) {
    if(!bytes || entryCount >= ENTRIES_MAX) { xSemaphoreGive(listLock); return; }
    i = -i - 1;
    memmove(entries + i + 1, entries + i, sizeof(ClipEntry) * (entryCount - i));
    entries[i] = {id, 0, 0}; ++entryCount;
  }
  (video ? entries[i].videoBytes : entries[i].photoBytes) = bytes;
  if(!entries[i].videoBytes && !entries[i].photoBytes) {
    memmove(entries + i, entries + i + 1, sizeof(ClipEntry) * (entryCount - i - 1)); --entryCount;
  }
  int clips = 0, photos = 0;
  for(int k = 0; k < entryCount; ++k) { clips += entries[k].videoBytes > 0; photos += entries[k].photoBytes > 0; }
  xSemaphoreGive(listLock);
  portENTER_CRITICAL(&mux); st.clips = uint16_t(clips); st.photos = uint16_t(photos); ++st.serial; portEXIT_CRITICAL(&mux);
}
void updateSpace() {
  const uint64_t total = SD_MMC.totalBytes(), used = SD_MMC.usedBytes();
  portENTER_CRITICAL(&mux);
  st.totalKb = uint32_t(total >> 10); st.freeKb = uint32_t((total > used ? total - used : 0) >> 10);
  portEXIT_CRITICAL(&mux);
}
uint64_t freeBytes() { const uint64_t t = SD_MMC.totalBytes(), u = SD_MMC.usedBytes(); return t > u ? t - u : 0; }

bool removeFile(uint64_t id, bool video) {
  char p[48]; pathOf(p, sizeof(p), id, video ? "mp4" : "jpg");
  const bool ok = SD_MMC.remove(p);
  if(ok) {
    entrySet(id, video, 0);
    portENTER_CRITICAL(&mux); ++(video ? st.removedClips : st.removedPhotos); portEXIT_CRITICAL(&mux);
  }
  return ok;
}
// The oldest entry with that file (0: none). keep: never this one (the clip being written).
uint64_t oldest(bool video, uint64_t keep) {
  uint64_t id = 0;
  xSemaphoreTake(listLock, portMAX_DELAY);
  for(int i = 0; i < entryCount; ++i)
    if(entries[i].id != keep && (video ? entries[i].videoBytes : entries[i].photoBytes)) { id = entries[i].id; break; }
  xSemaphoreGive(listLock);
  return id;
}
// The user's rule: card short of space -> the oldest clips go (their screenshots stay); no clip left -> the oldest
// screenshots go, CLIP_FREE_BATCH clips' worth at once. Runs before a clip is written, for the reserve plus that
// clip (a check after writing would find the card short again and take screenshots that the next clip's own room
// making would not have needed: seen on the panel, all 5 screenshots went for a 150 KB clip).
void makeRoom(uint64_t keep, uint64_t need = 0) {
  for(int guard = 0; guard < ENTRIES_MAX * 2 && freeBytes() < CLIP_RESERVE + need; ++guard) {
    const uint64_t v = oldest(true, keep);
    if(v) {
      if(removeFile(v, true)) continue;
      cardTrouble = 1; break;   // cannot go: see cardCheck()
    }
    uint64_t freed = 0;
    const uint64_t want = uint64_t(CLIP_FREE_BATCH) * avgClip;
    while(freed < want) {
      const uint64_t p = oldest(false, keep);
      if(!p) break;
      uint32_t bytes = 0;
      xSemaphoreTake(listLock, portMAX_DELAY);
      const int i = findEntry(p); if(i >= 0) bytes = entries[i].photoBytes;
      xSemaphoreGive(listLock);
      if(!removeFile(p, false)) { cardTrouble = 1; break; }
      freed += bytes;
    }
    if(!freed) break;   // nothing more to remove
  }
  updateSpace();
}

void scanCard() {
  File dir = SD_MMC.open(DIR_CALLS);
  if(!dir || !dir.isDirectory()) { SD_MMC.mkdir(DIR_CALLS); dir = SD_MMC.open(DIR_CALLS); }
  uint64_t sum = 0; uint32_t n = 0;
  for(File f = dir.openNextFile(); f; f = dir.openNextFile()) {
    const String name = f.name();
    const uint32_t size = uint32_t(f.size());
    f.close();
    bool video = false;
    const uint64_t id = idOf(name.c_str(), video);
    if(name.endsWith(".tmp")) { String p = String(DIR_CALLS) + "/" + name; if(name.startsWith("/")) p = name; SD_MMC.remove(p); continue; }
    if(id && size) { entrySet(id, video, size); if(video) { sum += size; ++n; } }
  }
  if(n) avgClip = uint32_t(sum / n);
}

// ---- writing a finished clip (clip task) ----
struct FileIo { File f; uint32_t written = 0; };
bool ioWrite(void* c, const void* p, size_t n) {
  FileIo* io = static_cast<FileIo*>(c);
  if(io->f.write(static_cast<const uint8_t*>(p), n) != n) return false;
  io->written += uint32_t(n);
  return true;
}
bool ioRead(void* c, uint32_t at, void* p, size_t n) {
  File& f = static_cast<FileIo*>(c)->f;
  return f.seek(at) && f.read(static_cast<uint8_t*>(p), n) == n;
}

bool writeJpeg(const char* path, const uint16_t* px, int w, int h, uint32_t& bytes) {
  jpeg_encoder_handle_t eng = nullptr;
  jpeg_encode_engine_cfg_t ec = {}; ec.timeout_ms = 200;
  if(jpeg_new_encoder_engine(&ec, &eng) != ESP_OK) return false;
  size_t inCap = 0, outCap = 0;
  jpeg_encode_memory_alloc_cfg_t mi = {JPEG_ENC_ALLOC_INPUT_BUFFER}, mo = {JPEG_ENC_ALLOC_OUTPUT_BUFFER};
  uint8_t* in = static_cast<uint8_t*>(jpeg_alloc_encoder_mem(size_t(w) * h * 2, &mi, &inCap));
  uint8_t* out = static_cast<uint8_t*>(jpeg_alloc_encoder_mem(size_t(w) * h, &mo, &outCap));
  bool ok = in && out;
  uint32_t n = 0;
  if(ok) {
    memcpy(in, px, size_t(w) * h * 2);
    jpeg_encode_cfg_t cfg = {};
    cfg.width = uint32_t(w); cfg.height = uint32_t(h);
    cfg.src_type = JPEG_ENCODE_IN_FORMAT_RGB565; cfg.sub_sample = JPEG_DOWN_SAMPLING_YUV420; cfg.image_quality = 85;
    ok = jpeg_encoder_process(eng, &cfg, in, uint32_t(w) * h * 2, out, uint32_t(outCap), &n) == ESP_OK && n > 0;
  }
  if(ok) {
    File f = SD_MMC.open(path, FILE_WRITE);
    ok = f && f.write(out, n) == n;
    if(f) f.close();
    if(!ok) SD_MMC.remove(path);
  }
  if(in) heap_caps_free(in);
  if(out) heap_caps_free(out);
  jpeg_del_encoder_engine(eng);
  bytes = n;
  return ok;
}

// The caller's voice (mix[0 .. ms]) -> raw AAC-LC frames. false: no voice or the encoder failed.
char voiceError[24] = "";
bool encodeVoice(uint32_t ms, uint8_t*& data, uint32_t*& sizes, uint32_t& frames, uint8_t* asc, size_t& ascLen) {
  esp_aac_enc_config_t cfg = ESP_AAC_ENC_CONFIG_DEFAULT();
  cfg.sample_rate = VOICE_RATE; cfg.channel = 1; cfg.bits_per_sample = 16; cfg.bitrate = 16000; cfg.adts_used = false;
  void* enc = nullptr;
  int e = esp_aac_enc_open(&cfg, sizeof(cfg), &enc);
  if(e != ESP_AUDIO_ERR_OK) { snprintf(voiceError, sizeof(voiceError), "open %d", e); return false; }
  int inSize = 0, outSize = 0;
  e = esp_aac_enc_get_frame_size(enc, &inSize, &outSize);
  bool ok = e == ESP_AUDIO_ERR_OK && inSize == 2048 && outSize > 0;
  if(!ok) snprintf(voiceError, sizeof(voiceError), "size %d %d %d", e, inSize, outSize);
  const uint32_t samples = std::min<uint32_t>(MIX_SAMPLES, ms * VOICE_RATE / 1000);
  const uint32_t maxFrames = samples / 1024 + 1;
  data = ok ? static_cast<uint8_t*>(psram(size_t(maxFrames) * outSize)) : nullptr;
  sizes = ok ? static_cast<uint32_t*>(psram(4 * maxFrames)) : nullptr;
  uint8_t* frame = ok ? static_cast<uint8_t*>(psram(2048)) : nullptr;
  ok = ok && data && sizes && frame;
  frames = 0;
  uint32_t used = 0;
  for(uint32_t at = 0; ok && at < samples; at += 1024) {
    memset(frame, 0, 2048);
    memcpy(frame, rec.mix + at, 2 * std::min<uint32_t>(1024, samples - at));
    esp_audio_enc_in_frame_t in = {frame, 2048};
    esp_audio_enc_out_frame_t out = {data + used, uint32_t(outSize), 0, 0};
    e = esp_aac_enc_process(enc, &in, &out);
    ok = e == ESP_AUDIO_ERR_OK;
    if(!ok) snprintf(voiceError, sizeof(voiceError), "process %d", e);
    if(ok && out.encoded_bytes) { sizes[frames++] = out.encoded_bytes; used += out.encoded_bytes; }
  }
  esp_audio_enc_info_t info = {};
  static_assert(VOICE_RATE == 8000, "the AudioSpecificConfig below is for 8 kHz");
  if(ok && !frames) { ok = false; snprintf(voiceError, sizeof(voiceError), "no frames"); }
  if(ok) {
    // AudioSpecificConfig: the encoder (2.7.0, raw output) reports none, so it is written here: AAC-LC (2),
    // sampling index 11 (8000 Hz), 1 channel -> 0x15 0x88 (ISO 14496-3 1.6.2.1).
    e = esp_aac_enc_get_info(enc, &info);
    if(e == ESP_AUDIO_ERR_OK && info.codec_spec_info && info.spec_info_len >= 2 && info.spec_info_len <= 16) {
      memcpy(asc, info.codec_spec_info, info.spec_info_len); ascLen = info.spec_info_len;
    } else { asc[0] = 0x15; asc[1] = 0x88; ascLen = 2; }
  }
  esp_aac_enc_close(enc);
  psramFree(frame);
  if(!ok) { psramFree(data); psramFree(sizes); data = nullptr; sizes = nullptr; frames = 0; }
  return ok;
}

void stopPlayback();
void viewFail();
bool playing();
void writeClip() {
  portENTER_CRITICAL(&mux); st.writing = true; portEXIT_CRITICAL(&mux);
  const char* result = "ok";
  char path[48], tmp[48];
  if(!mounted) result = "no card";
  else if(!rec.count || !rec.spsLen || !rec.ppsLen) result = "nopicture";
  else {
    // room for the reserve plus this clip: pictures, voice (16 kbit/s), screenshot, MP4 index
    const uint64_t need = uint64_t(rec.storeUsed) + rec.endMs * 2 + 64 * 1024 + uint64_t(rec.count) * 32;
    // Making room may delete the recording being played (its clusters would be reused under the player): stop it
    // first, but only then (a card with room leaves the viewer alone).
    if(playing() && freeBytes() < CLIP_RESERVE + need) { stopPlayback(); viewFail(); }
    makeRoom(0, need);
    // screenshot first: it is the part that stays
    pathOf(path, sizeof(path), rec.id, "jpg");
    uint32_t jb = 0;
    if(writeJpeg(path, rec.photo, rec.w, rec.h, jb)) entrySet(rec.id, false, jb); else result = "photo failed";
    memMark(2);
    uint8_t* aac = nullptr; uint32_t* aacSizes = nullptr; uint32_t aacFrames = 0;
    uint8_t asc[16]; size_t ascLen = 0;
    const bool voice = rec.voiced && encodeVoice(rec.endMs, aac, aacSizes, aacFrames, asc, ascLen);
    memMark(3);
    Mp4Clip c = {};
    c.width = rec.w; c.height = rec.h;
    c.sps = rec.sps; c.spsLen = rec.spsLen; c.pps = rec.pps; c.ppsLen = rec.ppsLen;
    c.videoData = rec.store; c.video = rec.samples; c.videoCount = rec.count; c.durationMs = rec.endMs;
    if(voice) { c.audioRate = VOICE_RATE; c.asc = asc; c.ascLen = ascLen; c.audioData = aac; c.audioSizes = aacSizes; c.audioCount = aacFrames; }
    pathOf(path, sizeof(path), rec.id, "mp4");
    pathOf(tmp, sizeof(tmp), rec.id, "tmp");
    FileIo fio; fio.f = SD_MMC.open(tmp, FILE_WRITE);
    Mp4Io io = {&fio, ioWrite, ioRead, 0};
    bool ok = fio.f && mp4Write(c, io);
    const uint32_t size = fio.written;
    if(fio.f) fio.f.close();
    ok = ok && SD_MMC.rename(tmp, path);
    if(!ok) { SD_MMC.remove(tmp); result = "write failed"; cardTrouble = 1; }
    else {
      entrySet(rec.id, true, size);
      avgClip = (avgClip * 3 + size) / 4;
      static char failed[40];
      snprintf(failed, sizeof(failed), "voice failed: %s", voiceError);
      if(!voice && strcmp(result, "ok") == 0) result = rec.voiced ? failed : "novoice";
    }
    psramFree(aac); psramFree(aacSizes);
    memMark(4);
    updateSpace();
  }
  portENTER_CRITICAL(&mux);
  st.writing = false; st.recording = false;
  if(!strcmp(result, "ok") || !strcmp(result, "novoice")) ++st.written; else ++st.failed;
  snprintf(st.last, sizeof(st.last), "%s", result);
  portEXIT_CRITICAL(&mux);
  recRelease();
  recState = REC_IDLE;
}

// ---- viewer (clip task) ----
uint16_t* viewBuf[2] = {};
int viewShown = -1, viewHeld = -1;
uint16_t viewW = 0, viewH = 0;
volatile ClipView viewState = VIEW_NONE;
uint32_t viewSeq = 0, viewPos = 0, viewDur = 0;
enum ViewReq : uint8_t { REQ_NONE, REQ_PHOTO, REQ_PLAY, REQ_CLOSE, REQ_GET_MP4, REQ_GET_JPG, REQ_FILL, REQ_DELETE };
volatile ViewReq req = REQ_NONE; volatile uint64_t reqId = 0;
volatile uint32_t reqOffset = 0, reqBytes = 0;   // CLIP GET: the part of the file asked for
// playback
FileIo playFile; Mp4Reader player; esp_h264_dec_handle_t dec = nullptr;
uint8_t* sampleBuf = nullptr; uint32_t sampleCap = 0;
uint32_t playIndex = 0, playStart = 0;

bool viewMemory() {
  if(viewBuf[0]) return true;
  for(int i = 0; i < 2; ++i) viewBuf[i] = static_cast<uint16_t*>(psram(VIEW_W * VIEW_H * 2));
  if(viewBuf[0] && viewBuf[1]) return true;
  psramFree(viewBuf[0]); psramFree(viewBuf[1]); viewBuf[0] = viewBuf[1] = nullptr;
  return false;
}
int freeView() {
  int t = -1;
  portENTER_CRITICAL(&mux);
  for(int i = 0; i < 2; ++i) if(i != viewShown && i != viewHeld) { t = i; break; }
  portEXIT_CRITICAL(&mux);
  return t;
}
void publish(int t, int w, int h, ClipView state, uint32_t pos) {
  portENTER_CRITICAL(&mux);
  viewShown = t; viewW = uint16_t(w); viewH = uint16_t(h); viewState = state; viewPos = pos;
  if(++viewSeq == 0) viewSeq = 1;
  portEXIT_CRITICAL(&mux);
}
void viewFail() { portENTER_CRITICAL(&mux); viewState = VIEW_FAILED; if(++viewSeq == 0) viewSeq = 1; portEXIT_CRITICAL(&mux); }
int scaleFor(int w, int h) { return std::max(1, std::min(VIEW_W / std::max(w, 1), VIEW_H / std::max(h, 1))); }

inline uint16_t rgb565(int y, int u, int v) {   // BT.601 limited range
  const int c = (y - 16) * 298, d = u - 128, e = v - 128;
  const int r = std::min(255, std::max(0, (c + 409 * e + 128) >> 8));
  const int g = std::min(255, std::max(0, (c - 100 * d - 208 * e + 128) >> 8));
  const int b = std::min(255, std::max(0, (c + 516 * d + 128) >> 8));
  return uint16_t((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
}
void i420ToView(const uint8_t* yuv, int w, int h, uint16_t* dst, int s) {
  const uint8_t* Y = yuv; const uint8_t* U = yuv + w * h; const uint8_t* V = U + (w / 2) * (h / 2);
  const int dw = w * s;
  for(int r = 0; r < h; ++r) {
    uint16_t* row = dst + size_t(r) * s * dw;
    for(int x = 0; x < w; ++x) {
      const uint16_t p = rgb565(Y[r * w + x], U[(r / 2) * (w / 2) + x / 2], V[(r / 2) * (w / 2) + x / 2]);
      for(int k = 0; k < s; ++k) row[x * s + k] = p;
    }
    for(int k = 1; k < s; ++k) memcpy(row + size_t(k) * dw, row, dw * 2);
  }
}
void scaleView(const uint16_t* src, int w, int h, uint16_t* dst, int s) {
  const int dw = w * s;
  for(int r = 0; r < h; ++r) {
    uint16_t* row = dst + size_t(r) * s * dw;
    for(int x = 0; x < w; ++x) for(int k = 0; k < s; ++k) row[x * s + k] = src[r * w + x];
    for(int k = 1; k < s; ++k) memcpy(row + size_t(k) * dw, row, dw * 2);
  }
}

bool playing() { return bool(playFile.f); }
void stopPlayback() {
  if(dec) { esp_h264_dec_close(dec); esp_h264_dec_del(dec); dec = nullptr; }
  mp4Close(player, psramFree);
  if(playFile.f) playFile.f.close();
}

void showPhoto(uint64_t id) {
  stopPlayback();
  char path[48]; pathOf(path, sizeof(path), id, "jpg");
  File f = SD_MMC.open(path);
  const uint32_t n = f ? uint32_t(f.size()) : 0;
  if(!f || !n || n > (1u << 20) || !viewMemory()) { if(f) f.close(); viewFail(); return; }
  size_t inCap = 0, outCap = 0;
  jpeg_decode_memory_alloc_cfg_t mi = {JPEG_DEC_ALLOC_INPUT_BUFFER}, mo = {JPEG_DEC_ALLOC_OUTPUT_BUFFER};
  uint8_t* in = static_cast<uint8_t*>(jpeg_alloc_decoder_mem(n, &mi, &inCap));
  bool ok = in && f.read(in, n) == n;
  f.close();
  jpeg_decode_picture_info_t info = {};
  ok = ok && jpeg_decoder_get_info(in, n, &info) == ESP_OK && info.width && info.height &&
       info.width <= MAX_W && info.height <= MAX_H;
  uint8_t* out = ok ? static_cast<uint8_t*>(jpeg_alloc_decoder_mem(size_t(info.width + 15) / 16 * 16 * ((info.height + 15) / 16 * 16) * 3, &mo, &outCap)) : nullptr;
  jpeg_decoder_handle_t eng = nullptr;
  jpeg_decode_engine_cfg_t ec = {}; ec.timeout_ms = 200;
  ok = ok && out && jpeg_new_decoder_engine(&ec, &eng) == ESP_OK;
  uint32_t got = 0;
  if(ok) {
    jpeg_decode_cfg_t cfg = {};
    cfg.output_format = JPEG_DECODE_OUT_FORMAT_RGB888; cfg.rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR;
    cfg.conv_std = JPEG_YUV_RGB_CONV_STD_BT601;
    ok = jpeg_decoder_process(eng, &cfg, in, n, out, uint32_t(outCap), &got) == ESP_OK;
  }
  if(eng) jpeg_del_decoder_engine(eng);
  const int t = ok ? freeView() : -1;
  if(t >= 0) {
    // The decoder expands Y'CbCr as if limited range (measured: 236 -> 255, 29 -> 12) while a JFIF file is full range:
    // each channel is taken back by c * 219 / 255 + 16, then packed to RGB565 (in place: 3 bytes -> 2 per pixel).
    const int w = int(info.width), h = int(info.height), s = scaleFor(w, h);
    uint8_t back[256];
    for(int c = 0; c < 256; ++c) back[c] = uint8_t((c * 219 + 127) / 255 + 16);
    uint16_t* px = reinterpret_cast<uint16_t*>(out);
    const uint8_t* rgb = out;
    for(int i = 0; i < w * h; ++i, rgb += 3) {
      const uint8_t r = back[rgb[2]], g = back[rgb[1]], b = back[rgb[0]];   // BGR order: blue first
      px[i] = uint16_t((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
    }
    scaleView(px, w, h, viewBuf[t], s);
    viewDur = 0;
    publish(t, w * s, h * s, VIEW_PHOTO, 0);
  } else viewFail();
  if(in) heap_caps_free(in);
  if(out) heap_caps_free(out);
}

void startPlayback(uint64_t id) {
  stopPlayback();
  char path[48]; pathOf(path, sizeof(path), id, "mp4");
  playFile.f = SD_MMC.open(path);
  Mp4Io io = {&playFile, ioWrite, ioRead, playFile.f ? uint32_t(playFile.f.size()) : 0};
  if(!playFile.f || !viewMemory() || !mp4Open(player, io, psram, psramFree) ||
     player.width > MAX_W || player.height > MAX_H) { stopPlayback(); viewFail(); return; }
  esp_h264_dec_cfg_sw_t cfg = {ESP_H264_RAW_FMT_I420};
  if(esp_h264_dec_sw_new(&cfg, &dec) != ESP_H264_ERR_OK || esp_h264_dec_open(dec) != ESP_H264_ERR_OK) {
    if(dec) esp_h264_dec_del(dec);
    dec = nullptr; stopPlayback(); viewFail(); return;
  }
  playIndex = 0; playStart = millis(); viewDur = player.durationMs;
  portENTER_CRITICAL(&mux); viewState = VIEW_PLAYING; viewPos = 0; portEXIT_CRITICAL(&mux);
}

// One picture when it is due. Returns how long to wait before the next call (ms).
uint32_t playStep() {
  if(!dec || viewState != VIEW_PLAYING) return 1000;
  if(playIndex >= player.count) {
    stopPlayback();
    portENTER_CRITICAL(&mux); viewState = VIEW_PAUSED_END; viewPos = viewDur; if(++viewSeq == 0) viewSeq = 1; portEXIT_CRITICAL(&mux);
    return 1000;
  }
  const uint32_t due = player.timesMs[playIndex], now = millis() - playStart;
  if(int32_t(due - now) > 2) return std::min<uint32_t>(due - now, 50);
  const uint32_t n = player.sizes[playIndex];
  const uint32_t need = n + player.spsLen + player.ppsLen + 8;
  if(need > sampleCap) {
    psramFree(sampleBuf); sampleCap = need + 16384; sampleBuf = static_cast<uint8_t*>(psram(sampleCap));
    if(!sampleBuf) { sampleCap = 0; stopPlayback(); viewFail(); return 1000; }
  }
  // Annex B for the decoder: SPS and PPS before the first picture, each 4-byte length -> a start code
  uint32_t at = 0;
  static const uint8_t SC[4] = {0, 0, 0, 1};
  if(playIndex == 0) {
    memcpy(sampleBuf, SC, 4); memcpy(sampleBuf + 4, player.sps, player.spsLen); at = 4 + player.spsLen;
    memcpy(sampleBuf + at, SC, 4); memcpy(sampleBuf + at + 4, player.pps, player.ppsLen); at += 4 + player.ppsLen;
  }
  if(!ioRead(&playFile, player.offsets[playIndex], sampleBuf + at, n)) { stopPlayback(); viewFail(); return 1000; }
  for(uint32_t p = at; p + 4 <= at + n;) {
    const uint32_t l = uint32_t(sampleBuf[p]) << 24 | sampleBuf[p+1] << 16 | sampleBuf[p+2] << 8 | sampleBuf[p+3];
    memcpy(sampleBuf + p, SC, 4);
    if(l > at + n - p - 4) break;   // a damaged length: never past the sample
    p += 4 + l;
  }
  esp_h264_dec_in_frame_t in = {};
  in.raw_data.buffer = sampleBuf; in.raw_data.len = at + n;
  esp_h264_dec_out_frame_t out = {};
  while(in.raw_data.len) {
    if(esp_h264_dec_process(dec, &in, &out) != ESP_H264_ERR_OK) break;
    in.raw_data.buffer += in.consume; in.raw_data.len -= in.consume;
    if(out.out_size >= uint32_t(player.width) * player.height * 3 / 2) {
      const int t = freeView();
      if(t >= 0) {
        const int s = scaleFor(player.width, player.height);
        i420ToView(out.outbuf, player.width, player.height, viewBuf[t], s);
        publish(t, player.width * s, player.height * s, VIEW_PLAYING, due);
      }
    }
    if(!in.consume) break;
  }
  ++playIndex;
  return 0;
}

// Test: "CLIP|get|<bytes>", then base64 lines of 48 bytes ("CLIP|b|..."), then "CLIP|get|end" (or "CLIP|get|none").
// Serial.write may take only part of a buffer (the USB transmit buffer is full): what it left is sent again.
void sendAll(const char* p, size_t n) {
  uint32_t progressAt = millis();
  while(n) {
    const size_t k = Serial.write(reinterpret_cast<const uint8_t*>(p), n);
    if(k) { p += k; n -= k; progressAt = millis(); continue; }
    if(millis() - progressAt > 5000) return;   // nobody reading
    vTaskDelay(1);
  }
}
// Lines carry their file offset ("CLIP|b|<offset>|<base64 of up to 48 bytes>"): the USB link has been seen to drop
// bytes, so tools/clip_get.py checks every line and asks again for a part that came damaged.
void dumpFile(uint64_t id, bool video, uint32_t offset, uint32_t bytes) {
  char path[48]; pathOf(path, sizeof(path), id, video ? "mp4" : "jpg");
  File f = SD_MMC.open(path);
  if(!f) { Serial.println("CLIP|get|none"); return; }
  const uint32_t size = uint32_t(f.size());
  Serial.printf("CLIP|get|%u\n", unsigned(size));
  Serial.flush();
  if(offset > size || !f.seek(offset)) offset = size;
  const uint32_t end = std::min<uint64_t>(size, uint64_t(offset) + bytes);
  static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  uint8_t b[48]; char line[96];
  for(uint32_t at = offset; at < end;) {
    const int n = f.read(b, std::min<uint32_t>(sizeof(b), end - at));
    if(n <= 0) break;
    int o = snprintf(line, sizeof(line), "CLIP|b|%u|", unsigned(at));
    at += uint32_t(n);
    for(int i = 0; i < n; i += 3) {
      const uint32_t v = uint32_t(b[i]) << 16 | (i + 1 < n ? b[i + 1] << 8 : 0) | (i + 2 < n ? b[i + 2] : 0);
      line[o++] = B64[v >> 18 & 63]; line[o++] = B64[v >> 12 & 63];
      line[o++] = i + 1 < n ? B64[v >> 6 & 63] : '='; line[o++] = i + 2 < n ? B64[v & 63] : '=';
    }
    line[o++] = '\n';
    sendAll(line, size_t(o));
    Serial.flush();
    vTaskDelay(1);   // paced: sent back to back, whole USB packets went missing
  }
  f.close();
  Serial.flush();
  Serial.println("CLIP|get|end");
}

// Test (CLIP FILL <MB>): /fill.bin of that size takes the card's space so the clean-up rule can be seen working;
// CLIP FILL 0 removes it. Not a recording: the rule never deletes it.
void fillCard(uint32_t mb) {
  SD_MMC.remove("/fill.bin");
  uint32_t done = 0;
  if(mb) {
    File f = SD_MMC.open("/fill.bin", FILE_WRITE);
    uint8_t* b = static_cast<uint8_t*>(psram(65536));
    if(f && b) {
      memset(b, 0, 65536);
      for(uint32_t i = 0; i < mb * 16; ++i) { if(f.write(b, 65536) != 65536) break; done += 65536; }
    }
    if(f) f.close();
    psramFree(b);
  }
  updateSpace();
  Serial.printf("CLIP|fill|%u|free_kb|%u\n", unsigned(done >> 10), unsigned(freeBytes() >> 10));
}

bool cardMount() {
  // A card without a FAT is formatted (user 2026-12-09: the card may be formatted).
  if(!cardPins || !SD_MMC.begin("/sdcard", false, true, SDMMC_FREQ_DEFAULT, 5)) return false;
  mounted = true;
  scanCard(); makeRoom(0);
  portENTER_CRITICAL(&mux); st.card = true; ++st.serial; portEXIT_CRITICAL(&mux);
  return true;
}
// The card was pulled (or died): the list goes, recording stops being tried; cardCheck() mounts it again.
void cardLost() {
  xSemaphoreTake(listLock, portMAX_DELAY); entryCount = 0; xSemaphoreGive(listLock);
  SD_MMC.end();
  mounted = false;
  portENTER_CRITICAL(&mux);
  st.card = false; st.clips = st.photos = 0; st.totalKb = st.freeKb = 0; ++st.serial;
  snprintf(st.last, sizeof(st.last), "no card");
  portEXIT_CRITICAL(&mux);
}
// Every 10 s while nothing is recorded, written or played: no card -> try to mount one (put in after boot);
// after a failed write -> does it still answer? (A healthy card is never probed: nothing here can lose its list.)
void cardCheck() {
  // without a card: every 10 s for the first 5 minutes of trying, then every 10 minutes (each try may keep a little
  // memory: the core does not give the card's power handle back after a failed mount)
  if(millis() - cardCheckAt < (!mounted && cardMounts >= 30 ? 600000u : 10000u)) return;
  cardCheckAt = millis();
  if(!mounted) { if(cardMounts < 255) ++cardMounts; if(cardMount()) cardMounts = 0; return; }
  if(!cardTrouble) return;
  File dir = SD_MMC.open(DIR_CALLS);
  const bool answers = dir && dir.isDirectory() && SD_MMC.totalBytes() > 0;
  if(dir) dir.close();
  if(answers) { cardTrouble = 0; updateSpace(); }
  else if(++cardTrouble > 2) { cardTrouble = 0; cardLost(); }
}

void clipTask(void*) {
  // Slot 0 (IO MUX pins: CLK 43, CMD 44, D0..D3 39..42), card power from the chip's LDO channel 4 (maker's BSP).
  cardPins = SD_MMC.setPins(43, 44, 39, 40, 41, 42);
#ifdef SOC_SDMMC_IO_POWER_EXTERNAL
  cardPins = cardPins && SD_MMC.setPowerChannel(4);
#endif
  if(!cardMount()) { portENTER_CRITICAL(&mux); st.card = false; snprintf(st.last, sizeof(st.last), "no card"); portEXIT_CRITICAL(&mux); }
  cardCheckAt = millis();
  uint32_t wait = 1000;
  for(;;) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait));
    if(recState == REC_WRITING) writeClip();
    else if(recState == REC_IDLE && !playing()) cardCheck();
    portENTER_CRITICAL(&mux);
    const ViewReq r = req; const uint64_t id = reqId; req = REQ_NONE;
    portEXIT_CRITICAL(&mux);
    if(r == REQ_CLOSE) {
      stopPlayback();
      portENTER_CRITICAL(&mux); viewState = VIEW_NONE; viewShown = -1; const bool held = viewHeld >= 0; portEXIT_CRITICAL(&mux);
      if(!held) { psramFree(viewBuf[0]); psramFree(viewBuf[1]); viewBuf[0] = viewBuf[1] = nullptr; }
      psramFree(sampleBuf); sampleBuf = nullptr; sampleCap = 0;
    }
    else if(r == REQ_NONE && viewState == VIEW_NONE && viewBuf[0]) {
      // closed while the UI still held a picture: the buffers (1.6 MB) go once it let go (nothing is shown now,
      // so it cannot take one again)
      portENTER_CRITICAL(&mux); const bool held = viewHeld >= 0; portEXIT_CRITICAL(&mux);
      if(!held) { psramFree(viewBuf[0]); psramFree(viewBuf[1]); viewBuf[0] = viewBuf[1] = nullptr; }
    }
    else if((r == REQ_GET_MP4 || r == REQ_GET_JPG) && mounted) dumpFile(id, r == REQ_GET_MP4, reqOffset, reqBytes);
    else if(r == REQ_FILL && mounted) fillCard(uint32_t(id));
    else if(r == REQ_DELETE && mounted) {   // test: both files of a recording (not counted as clean-up removals)
      char path[48]; bool any = false;
      for(const bool video : {true, false}) {
        pathOf(path, sizeof(path), id, video ? "mp4" : "jpg");
        if(SD_MMC.remove(path)) { entrySet(id, video, 0); any = true; }
      }
      updateSpace();
      Serial.printf("CLIP|delete|%llu|%s\n", (unsigned long long)id, any ? "ok" : "none");
    }
    else if(r == REQ_PHOTO && mounted) showPhoto(id);
    else if(r == REQ_PLAY && mounted) startPlayback(id);
    else if(r != REQ_NONE) viewFail();
    wait = viewState == VIEW_PLAYING ? playStep() : 1000;
    if(wait == 0) { vTaskDelay(1); wait = 1; }
  }
}
}  // namespace

// ---- video task side ----
namespace {
void finishRecording() {
  if(recState != REC_ACTIVE) return;
  if(rec.enc) { esp_h264_enc_close(rec.enc); esp_h264_enc_del(rec.enc); rec.enc = nullptr; }
  rec.endMs = rec.count ? std::min<uint32_t>(CLIP_MS, millis() - rec.t0) : 0;
  if(rec.count && rec.endMs <= rec.samples[rec.count - 1].timeMs) rec.endMs = rec.samples[rec.count - 1].timeMs + 66;
  recState = REC_WRITING;
  if(task) xTaskNotifyGive(task);
}
}  // namespace

bool clipBegin() {
  listLock = xSemaphoreCreateMutex();
  entries = static_cast<ClipEntry*>(psram(sizeof(ClipEntry) * ENTRIES_MAX));
  if(!listLock || !entries) return false;
  return xTaskCreatePinnedToCore(clipTask, "clip", 8192, nullptr, 1, &task, 0) == pdPASS;
}

void clipArm(uint64_t id) {
  portENTER_CRITICAL(&mux); armedId = id; armedAt = millis(); portEXIT_CRITICAL(&mux);
}

namespace {
void recordPicture(const Pic& d) {
  if(recState == REC_IDLE) {
    portENTER_CRITICAL(&mux);
    const uint64_t id = millis() - armedAt < 60000 ? armedId : 0; armedId = 0;
    portEXIT_CRITICAL(&mux);
    if(!id || !mounted || !startRecording(d, id)) return;
  }
  if(recState != REC_ACTIVE) return;
  const uint32_t t = millis() - rec.t0;
  if(t >= CLIP_MS || d.w != rec.w || d.h != rec.h || rec.count >= SAMPLES_MAX) { finishRecording(); return; }
  toOuev(d, rec.yuv, rec.w, rec.h);
  esp_h264_enc_in_frame_t in = {};
  in.raw_data.buffer = rec.yuv; in.raw_data.len = uint32_t(rec.w) * rec.h * 3 / 2; in.pts = t;
  esp_h264_enc_out_frame_t out = {};
  out.raw_data.buffer = rec.out; out.raw_data.len = rec.outLen;
  if(esp_h264_enc_process(rec.enc, &in, &out) != ESP_H264_ERR_OK) { setLast("encode failed"); finishRecording(); return; }
  const long n = mp4AnnexBToAvcc(rec.out, out.length, rec.store + rec.storeUsed, STORE_MAX - rec.storeUsed,
                                 rec.sps, rec.spsLen, rec.pps, rec.ppsLen, sizeof(rec.pps));
  if(n < 0) { finishRecording(); return; }   // the store is full: the clip ends here
  if(n == 0) return;
  rec.samples[rec.count++] = {rec.storeUsed, uint32_t(n), t,
                              out.frame_type == ESP_H264_FRAME_TYPE_IDR || out.frame_type == ESP_H264_FRAME_TYPE_I};
  rec.storeUsed += uint32_t(n);
}
}  // namespace

void clipPicture(const H263Decoder& d) {
  if(testOwns()) return;   // the test task owns the recorder (a call during a test is not recorded)
  Pic p = {d.width(), d.height(), nullptr, nullptr, nullptr, 0, 0, 0};
  p.Y = d.plane(0, p.ys); p.U = d.plane(1, p.us); p.V = d.plane(2, p.vs);
  recordPicture(p);
}

// ---- self-test (serial CLIP TEST): a moving 352x288 pattern at 7.5 pictures/s and G.723.1 6.3k frames (random
// payload: noise) for `seconds`, through the same path as a call: encoder, MP4, SD card. Not while a call's video runs.
namespace {
void testTask(void* arg) {
  const int seconds = int(reinterpret_cast<intptr_t>(arg));
  constexpr int W = 352, H = 288;
  uint8_t* y = static_cast<uint8_t*>(psram(W * H));
  uint8_t* u = static_cast<uint8_t*>(psram(W * H / 4));
  uint8_t* v = static_cast<uint8_t*>(psram(W * H / 4));
  if(y && u && v) {
    struct timeval tv; gettimeofday(&tv, nullptr);
    testHandle = xTaskGetCurrentTaskHandle();
    clipArm(uint64_t(tv.tv_sec) * 1000 + uint64_t(tv.tv_usec / 1000));
    const uint32_t t0 = millis();
    uint32_t seed = 12345; int frame = 0, voice = 0;
    while(millis() - t0 < uint32_t(seconds) * 1000) {
      const int sh = frame * 4;
      for(int r = 0; r < H; ++r) for(int x = 0; x < W; ++x)
        y[r * W + x] = uint8_t(16 + (((x + sh) >> 5) + (r >> 5) & 1) * 180 + (x * 40 / W));
      for(int r = 0; r < H / 2; ++r) for(int x = 0; x < W / 2; ++x) {
        u[r * W / 2 + x] = uint8_t(128 + ((x + frame) % 64) - 32); v[r * W / 2 + x] = uint8_t(128 + (r % 64) - 32);
      }
      Pic p = {W, H, y, u, v, W, W / 2, W / 2};
      recordPicture(p);
      ++frame;
      // 30 ms voice frames up to now
      while(voice * 30 < int(millis() - t0)) {
        uint8_t f[24];
        for(uint8_t& b : f) { seed = seed * 1103515245u + 12345u; b = uint8_t(seed >> 16); }
        f[0] &= 0xfc;   // 6.3 kbit/s frame
        clipVoice(f, sizeof(f));
        ++voice;
      }
      const uint32_t next = t0 + uint32_t(frame) * 133;
      const int32_t wait = int32_t(next - millis());
      vTaskDelay(pdMS_TO_TICKS(wait > 0 ? wait : 1));
    }
    clipSessionEnd();
  }
  psramFree(y); psramFree(u); psramFree(v);
  testRunning = false;
  vTaskDelete(nullptr);
}
}  // namespace

bool clipSelfTest(int seconds) {
  if(testRunning || recState != REC_IDLE || !mounted) return false;
  testRunning = true;
  if(xTaskCreatePinnedToCore(testTask, "cliptest", 4096, reinterpret_cast<void*>(intptr_t(seconds)), 2, nullptr, 0) != pdPASS) {
    testRunning = false; return false;
  }
  return true;
}

void clipVoice(const uint8_t* p, size_t n) {
  if(recState != REC_ACTIVE || testOwns()) return;
  const uint32_t t = millis() - rec.t0;
  if(t >= CLIP_MS) return;
  const int32_t now = int32_t(t * (VOICE_RATE / 1000));
  while(n > 0) {
    const int used = g723_pcm_decode(rec.g723, p, int(n), rec.pcm);
    if(used <= 0) break;
    p += used; n -= size_t(used);
    // placed by when it came: right after the last frame, unless that is over 0.3 s behind or 0.5 s ahead
    int32_t at = rec.nextVoice < now - int32_t(VOICE_RATE * 3 / 10) ? now : rec.nextVoice;
    if(at > now + int32_t(VOICE_RATE / 2)) continue;
    for(int k = 0; k < G723_PCM_SAMPLES; ++k) {
      const int32_t i = at + k;
      if(i < 0) continue;
      if(i >= int32_t(MIX_SAMPLES)) break;
      rec.mix[i] = int16_t(std::max(-32768, std::min(32767, rec.mix[i] + rec.pcm[k])));
    }
    rec.nextVoice = at + G723_PCM_SAMPLES;
    rec.voiced = true;
  }
}

void clipSessionEnd() { if(!testOwns()) finishRecording(); }   // an arm made for the next call (already) stays

bool clipRecording() { return recState == REC_ACTIVE && millis() - rec.t0 < CLIP_MS; }

ClipStatus clipStatus() {
  portENTER_CRITICAL(&mux); ClipStatus s = st; portEXIT_CRITICAL(&mux);
  s.recording = recState == REC_ACTIVE; s.writing = recState == REC_WRITING;
  return s;
}

int clipList(ClipEntry* out, int max, int skip) {
  if(!listLock) return 0;
  xSemaphoreTake(listLock, portMAX_DELAY);
  int n = 0;
  for(int i = entryCount - 1 - skip; i >= 0 && n < max; --i) out[n++] = entries[i];
  xSemaphoreGive(listLock);
  return n;
}

void clipShowPhoto(uint64_t id) {
  portENTER_CRITICAL(&mux); req = REQ_PHOTO; reqId = id; viewState = VIEW_LOADING; portEXIT_CRITICAL(&mux);
  if(task) xTaskNotifyGive(task);
}
void clipPlay(uint64_t id) {
  portENTER_CRITICAL(&mux); req = REQ_PLAY; reqId = id; viewState = VIEW_LOADING; portEXIT_CRITICAL(&mux);
  if(task) xTaskNotifyGive(task);
}
void clipDeleteTest(uint64_t id) {
  portENTER_CRITICAL(&mux); req = REQ_DELETE; reqId = id; portEXIT_CRITICAL(&mux);
  if(task) xTaskNotifyGive(task);
}
void clipFill(uint32_t mb) {
  portENTER_CRITICAL(&mux); req = REQ_FILL; reqId = mb; portEXIT_CRITICAL(&mux);
  if(task) xTaskNotifyGive(task);
}
void clipGet(uint64_t id, bool video, uint32_t offset, uint32_t bytes) {
  portENTER_CRITICAL(&mux); req = video ? REQ_GET_MP4 : REQ_GET_JPG; reqId = id; reqOffset = offset; reqBytes = bytes; portEXIT_CRITICAL(&mux);
  if(task) xTaskNotifyGive(task);
}
void clipViewClose() {
  portENTER_CRITICAL(&mux); req = REQ_CLOSE; viewState = VIEW_NONE; viewShown = -1; portEXIT_CRITICAL(&mux);
  if(task) xTaskNotifyGive(task);
}
ClipView clipViewState(uint32_t& seq, uint32_t& positionMs, uint32_t& durationMs) {
  portENTER_CRITICAL(&mux);
  const ClipView v = viewState; seq = viewSeq; positionMs = viewPos; durationMs = viewDur;
  portEXIT_CRITICAL(&mux);
  return v;
}
const uint16_t* clipViewAcquire(int& w, int& h) {
  portENTER_CRITICAL(&mux);
  const int i = viewShown;
  if(i >= 0) { viewHeld = i; w = viewW; h = viewH; }
  portEXIT_CRITICAL(&mux);
  return i >= 0 ? viewBuf[i] : nullptr;
}
void clipViewRelease() { portENTER_CRITICAL(&mux); viewHeld = -1; portEXIT_CRITICAL(&mux); }

void clipDiagnose() {
  const ClipStatus s = clipStatus();
  Serial.printf("CLIP|card|%d|total_kb|%u|free_kb|%u|clips|%u|photos|%u|recording|%d|writing|%d|written|%u|failed|%u"
                "|removed_clips|%u|removed_photos|%u|avg_clip|%u|last|%s\n",
                s.card, unsigned(s.totalKb), unsigned(s.freeKb), s.clips, s.photos, s.recording, s.writing,
                unsigned(s.written), unsigned(s.failed), unsigned(s.removedClips), unsigned(s.removedPhotos),
                unsigned(avgClip), s.last);
  Serial.printf("CLIP|internal_free|start|%u|encoder|%u|jpeg|%u|aac|%u|mp4|%u|lowest|%u\n",
                unsigned(memAt[0]), unsigned(memAt[1]), unsigned(memAt[2]), unsigned(memAt[3]), unsigned(memAt[4]), unsigned(memAt[5]));
  ClipEntry e[3];
  const int n = clipList(e, 3, 0);
  for(int i = 0; i < n; ++i)
    Serial.printf("CLIP|entry|%llu|mp4|%u|jpg|%u\n", (unsigned long long)e[i].id, unsigned(e[i].videoBytes), unsigned(e[i].photoBytes));
  uint32_t seq, pos, dur;
  const ClipView v = clipViewState(seq, pos, dur);
  Serial.printf("CLIP|view|%d|seq|%u|pos_ms|%u|dur_ms|%u\n", int(v), unsigned(seq), unsigned(pos), unsigned(dur));
}
