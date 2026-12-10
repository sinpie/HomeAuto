#pragma once
#include <stddef.h>
#include <stdint.h>

// Lobby call recordings on the microSD card (user 2026-12-09): for each lobby call, the first CLIP_MS of the
// station's picture (H.264, the P4's hardware encoder) and the caller's voice when it comes (G.723.1 -> AAC-LC 8 kHz;
// the panel has no microphone) as one MP4, plus the first picture as a JPEG screenshot:
//   /calls/c<epoch ms>.mp4, /calls/c<epoch ms>.jpg
// Card full (less than CLIP_RESERVE free): the oldest clips go first and their screenshots stay; with no clip left,
// the oldest screenshots go, as many bytes as CLIP_FREE_BATCH clips.
// The video task feeds pictures and voice (clipPicture/clipVoice, core 0); the "clip" task (core 0) writes the files,
// keeps the card tidy, and decodes a screenshot or a clip for the viewer (clipView*). The UI reads snapshots only.

class H263Decoder;

constexpr uint32_t CLIP_MS = 30000;

bool clipBegin();                          // mounts the card (formats it only if it has no FAT), starts the task

// ---- recording (video task) ----
void clipArm(uint64_t id);                 // UI: a lobby call rings; id = its epoch ms (0: clock not set, no clip)
void clipPicture(const H263Decoder& d);    // a decoded picture of the armed call
void clipVoice(const uint8_t* g723, size_t n);   // an 'A' record's payload (one or more G.723.1 frames)
void clipSessionEnd();                     // the video session ended: the clip ends here (if not at CLIP_MS)
bool clipRecording();                      // a clip is being recorded (the video link should stay up until it ends)

// ---- the card's recordings ----
struct ClipEntry { uint64_t id; uint32_t videoBytes, photoBytes; };   // 0 bytes: that file is gone
struct ClipStatus {
  bool card;                 // mounted
  uint32_t totalKb, freeKb;
  uint16_t clips, photos;
  uint32_t serial;           // changes whenever the list changes
  bool recording, writing;
  uint32_t written, failed, removedClips, removedPhotos;
  char last[40];             // last result: "ok", "novoice", "nopicture", "write failed", ...
};
ClipStatus clipStatus();
int clipList(ClipEntry* out, int max, int skip);   // newest first

// ---- viewer (one at a time) ----
enum ClipView : uint8_t { VIEW_NONE, VIEW_LOADING, VIEW_PHOTO, VIEW_PLAYING, VIEW_PAUSED_END, VIEW_FAILED };
void clipShowPhoto(uint64_t id);
void clipPlay(uint64_t id);
void clipViewClose();
ClipView clipViewState(uint32_t& seq, uint32_t& positionMs, uint32_t& durationMs);
// The picture to show (RGB565, stride w), held until clipViewRelease(). nullptr if none.
const uint16_t* clipViewAcquire(int& w, int& h);
void clipViewRelease();

void clipDiagnose();
// Test (serial CLIP TEST <s>): records a synthetic picture and voice for s seconds (not during a call).
bool clipSelfTest(int seconds);
// Test (serial CLIP GET <id> mp4|jpg [offset bytes]): prints (that part of) the file in base64 (tools/clip_get.py).
void clipGet(uint64_t id, bool video, uint32_t offset, uint32_t bytes);
// Test (serial CLIP FILL <MB>): a filler file takes that much of the card (0 removes it).
void clipFill(uint32_t mb);
// Test (serial CLIP DELETE <id>): removes that recording's mp4 and jpg (e.g. the self-test's).
void clipDeleteTest(uint64_t id);                       // serial CLIP: status lines
