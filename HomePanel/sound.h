#pragma once
#include <stdint.h>
#include <stddef.h>

// The panel's speaker: ES8311 codec (I2C 0x18 on the touch bus, SDA 7 / SCL 8), I2S (MCLK 13, BCLK 12, WS 10,
// DOUT 9) and the speaker amplifier enable on GPIO11, as in the maker's guition-jc1060p470 board config.
// Only the lobby call's ring sound is played (assets: RING_PCM). The codec, I2S and amplifier are on only while it
// rings; a small task on core 0 feeds the samples, so the UI loop never waits for audio.

bool soundBegin();          // after touchBegin() (shares Wire): probes the codec, starts the task; false = no codec
void soundRing(bool on);    // the wanted state; cheap to call every loop. Off fades out in 20 ms (no click)

// Ringtones (user request 2026-12-11, the same five as the tab app): each is made on the panel from a note table
// (bell-like tones, one cycle in PSRAM, a few seconds of low-priority work on core 0 when one is chosen). The melody
// in the assets plays only when one cannot be made. volume: 10..100 %, the output level is its square.
constexpr int SOUND_TUNES = 5;
extern const char* const SOUND_TUNE_NAMES[SOUND_TUNES];
void soundSet(int tune, int volumePercent);   // takes effect at once (a ring in progress starts again with it)
uint32_t soundCycleMs();                      // one cycle of the chosen ringtone
bool soundReady();                            // the chosen ringtone is made (a ring starts at once)

// A recording's voices (LANcap recordings, wallpad_link.cpp): 8 kHz samples from the video task, the caller's and the
// home side's mixed, at the ring volume, about 150 ms behind (jitter). A ring always comes first.
void soundVoice(bool on);                                  // a recording plays / stopped
void soundVoicePush(int side, const int16_t* pcm, int n);  // side 0 the caller (A), 1 the home side (B)

struct SoundStatus {
  bool codec;          // ES8311 answered at boot
  bool playing;        // codec, I2S and amplifier on
  uint32_t starts, loops;
  const char* error;   // "" or the last start failure
  int tune, volume;    // as set
  uint32_t madeMs;     // how long the last made ringtone took
  bool voice;          // a recording's voices are playing
  uint32_t voiceSamples, voiceDropped;   // 8 kHz samples played / dropped (buffer full)
};
SoundStatus soundStatus();
// Debug: per side (a caller, b home) pushed|dropped|dropped before the speaker was on|fullest|ran dry, since boot.
void soundVoiceDebug(char* out, size_t n);
