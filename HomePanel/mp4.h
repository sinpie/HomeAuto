#pragma once
#include <stddef.h>
#include <stdint.h>

// A minimal MP4 (ISO BMFF) writer and reader for the lobby call clips (clip.cpp): one H.264 video track and, when the
// caller spoke, one AAC-LC audio track. Plain C++ (no Arduino): file I/O goes through the callbacks.
//
// Writer layout: ftyp, mdat (all video samples, then all audio samples), moov. Video samples are AVCC (4-byte
// lengths); SPS/PPS go to avcC. The reader reads back the video track of files this writer made (or any file whose
// first video track is avc1 with stsz/stco/stsc/stts), for playback on the panel.

struct Mp4Io {
  void* ctx;
  bool (*write)(void* ctx, const void* p, size_t n);   // sequential
  bool (*read)(void* ctx, uint32_t at, void* p, size_t n);
  uint32_t size;                                         // reader: the file size
};

struct Mp4VideoSample { uint32_t offset, size, timeMs; bool key; };   // offset into the sample store

struct Mp4Clip {
  // video
  uint16_t width, height;
  const uint8_t* sps; size_t spsLen;
  const uint8_t* pps; size_t ppsLen;
  const uint8_t* videoData;                // AVCC samples back to back
  const Mp4VideoSample* video; uint32_t videoCount;
  uint32_t durationMs;                     // of the video track (last sample time + one frame)
  // audio (audioCount 0: no audio track)
  uint32_t audioRate;                      // e.g. 8000
  const uint8_t* asc; size_t ascLen;       // AudioSpecificConfig (AAC encoder info)
  const uint8_t* audioData;                // raw AAC frames back to back
  const uint32_t* audioSizes; uint32_t audioCount;   // each frame 1024 samples
};

// Annex B H.264 (start codes) -> AVCC samples: appends the frame's slice NALs to out (4-byte length each), keeps
// the first SPS/PPS seen in sps/pps. Returns the bytes appended (0: no slice NAL), or -1 if out has no room.
long mp4AnnexBToAvcc(const uint8_t* in, size_t n, uint8_t* out, size_t room,
                     uint8_t* sps, size_t& spsLen, uint8_t* pps, size_t& ppsLen, size_t paramCap);

bool mp4Write(const Mp4Clip& clip, Mp4Io& io);

// Reader: the first avc1 video track. Tables are allocated with alloc (freed with mp4Close).
struct Mp4Reader {
  uint16_t width = 0, height = 0;
  uint8_t sps[128]; size_t spsLen = 0;
  uint8_t pps[64]; size_t ppsLen = 0;
  uint32_t count = 0;
  uint32_t* offsets = nullptr;    // file offset of each sample
  uint32_t* sizes = nullptr;
  uint32_t* timesMs = nullptr;
  uint32_t durationMs = 0;
  bool hasAudio = false;
};
bool mp4Open(Mp4Reader& r, Mp4Io& io, void* (*alloc)(size_t), void (*release)(void*));
void mp4Close(Mp4Reader& r, void (*release)(void*));
