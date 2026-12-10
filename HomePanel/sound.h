#pragma once
#include <stdint.h>

// The panel's speaker: ES8311 codec (I2C 0x18 on the touch bus, SDA 7 / SCL 8), I2S (MCLK 13, BCLK 12, WS 10,
// DOUT 9) and the speaker amplifier enable on GPIO11, as in the maker's guition-jc1060p470 board config.
// Only the lobby call's ring sound is played (assets: RING_PCM). The codec, I2S and amplifier are on only while it
// rings; a small task on core 0 feeds the samples, so the UI loop never waits for audio.

bool soundBegin();          // after touchBegin() (shares Wire): probes the codec, starts the task; false = no codec
void soundRing(bool on);    // the wanted state; cheap to call every loop. Off fades out in 20 ms (no click)

struct SoundStatus {
  bool codec;          // ES8311 answered at boot
  bool playing;        // codec, I2S and amplifier on
  uint32_t starts, loops;
  const char* error;   // "" or the last start failure
};
SoundStatus soundStatus();
