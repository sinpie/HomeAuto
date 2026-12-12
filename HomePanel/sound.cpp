#include "sound.h"
#include "assets.h"
#include <Arduino.h>
#include <Wire.h>
#include <ESP_I2S.h>
#include <algorithm>
#include <math.h>
#include <esp_heap_caps.h>

// Register values follow Espressif's esp_codec_dev ES8311 driver (es8311.c: open, set_fs, start, suspend) for
// slave mode, MCLK from the pin (256 x fs), 16-bit I2S, DAC only, 48 kHz from 12.288 MHz.
namespace {
constexpr uint8_t CODEC = 0x18;   // ES8311_CODEC_DEFAULT_ADDR 0x30 is the 8-bit form
constexpr int PIN_MCLK = 13, PIN_BCLK = 12, PIN_WS = 10, PIN_DOUT = 9, PIN_PA = 11;
constexpr uint32_t RATE = 48000;  // the only rate set up below (tools/assets_pack.py RING_RATE)
constexpr uint8_t VOLUME = 0xBF;  // DAC volume: 0 dB (0.5 dB steps, 0x00 = -95.5 dB); the ring itself peaks at -6 dBFS
constexpr int FRAMES = 256;       // per I2S write (5.3 ms)
constexpr int FADE = 960;         // 20 ms fade when it stops mid-ring

I2SClass i2s;
TaskHandle_t task = nullptr;
volatile bool want = false, playing = false, codecOk = false;
volatile uint32_t starts = 0, loops = 0;
const char* volatile error = "";

bool wr(uint8_t reg, uint8_t v) {
  Wire.beginTransmission(CODEC); Wire.write(reg); Wire.write(v);
  return Wire.endTransmission() == 0;
}
int rd(uint8_t reg) {
  Wire.beginTransmission(CODEC); Wire.write(reg);
  if(Wire.endTransmission(false) != 0) return -1;
  if(Wire.requestFrom(CODEC, uint8_t(1)) != 1) return -1;
  return Wire.read();
}
// Read-modify-write: keep (old & keep) | set. A failed read fails the whole start.
bool rmw(uint8_t reg, uint8_t keep, uint8_t set) {
  const int v = rd(reg);
  return v >= 0 && wr(reg, uint8_t((v & keep) | set));
}

bool codecStart() {
  bool ok = true;
  auto w = [&](uint8_t r, uint8_t v) { ok = wr(r, v) && ok; };
  auto m = [&](uint8_t r, uint8_t keep, uint8_t set) { ok = rmw(r, keep, set) && ok; };
  // open
  w(0x0D, 0xFA);
  w(0x44, 0x08); w(0x44, 0x08);           // I2C noise immunity (written twice: the first write may fail)
  w(0x01, 0x30); w(0x02, 0x00); w(0x03, 0x10); w(0x16, 0x24); w(0x04, 0x10); w(0x05, 0x00);
  w(0x0B, 0x00); w(0x0C, 0x00); w(0x10, 0x1F); w(0x11, 0x7F);
  w(0x00, 0x80);                          // slave: the P4 drives BCLK and WS
  w(0x01, 0x3F);                          // MCLK from the MCLK pin, not inverted, all clocks on
  m(0x06, uint8_t(~0x20), 0x00);          // SCLK not inverted
  w(0x13, 0x10); w(0x1B, 0x0A); w(0x1C, 0x6A);
  w(0x44, 0x08);                          // no DAC reference into the ADC (no microphone use)
  // set_fs: 16-bit I2S, 48 kHz from 12.288 MHz (coefficients: pre_div 1, x1, adc/dac div 1, ss, lrck 0x00ff,
  // bclk div 4, osr 0x10)
  m(0x09, 0xFC, 0x0C); m(0x0A, 0xFC, 0x0C);
  m(0x02, 0x07, 0x00);
  w(0x05, 0x00);
  m(0x03, 0x80, 0x10);
  m(0x04, 0x80, 0x10);
  m(0x07, 0xC0, 0x00);
  w(0x08, 0xFF);
  m(0x06, 0xE0, 0x03);
  // start (DAC)
  w(0x00, 0x80); w(0x01, 0x3F);
  m(0x09, 0xBF, 0x00); m(0x0A, 0xBF, 0x00);
  w(0x17, 0xBF); w(0x0E, 0x02); w(0x12, 0x00); w(0x14, 0x1A);
  w(0x0D, 0x01); w(0x15, 0x40); w(0x37, 0x08); w(0x45, 0x00);
  w(0x32, VOLUME);
  m(0x31, 0x9F, 0x00);                    // unmute
  if(ok) digitalWrite(PIN_PA, HIGH);
  return ok;
}

void codecStop() {   // mute, amplifier off, then es8311_suspend
  rmw(0x31, 0x9F, 0x60);
  digitalWrite(PIN_PA, LOW);
  static const uint8_t seq[][2] = {
    {0x32, 0x00}, {0x17, 0x00}, {0x0E, 0xFF}, {0x12, 0x02}, {0x14, 0x00}, {0x0D, 0xFA}, {0x15, 0x00},
    {0x02, 0x10}, {0x00, 0x00}, {0x00, 0x1F}, {0x01, 0x30}, {0x01, 0x00}, {0x45, 0x00}, {0x0D, 0xFC},
    {0x02, 0x00}};
  for(const auto& r : seq) wr(r[0], r[1]);
}

void waitOff() { while(want) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500)); }

// ---------- made ringtones ----------
// An instrument: partials (frequency ratio, level, decay relative to the note's), detune of its two voices, attack
// in seconds, depth of a 5.2 Hz tremolo on the first partial, stiffness (partials run sharp). Tables as in the tab
// app (android Chime.kt); no room effect here.
struct Partial { float ratio, level, decay; };
struct Inst { const Partial* p; int n; float detune, attack, tremolo, stiff; };
struct Note { float at; uint8_t key; float decay, gain; };
struct Tune { float cycle; const Inst* inst; const Note* notes; int n; };
const Partial P_VIBES[] = {{1, 1, 1}, {4, 0.20f, 0.30f}, {10, 0.04f, 0.08f}};
const Partial P_PIANO[] = {{1, 1, 1}, {2, 0.52f, 0.72f}, {3, 0.30f, 0.55f}, {4, 0.18f, 0.44f}, {5, 0.11f, 0.36f}, {6, 0.07f, 0.30f}, {7, 0.04f, 0.25f}};
const Partial P_MARIMBA[] = {{1, 1, 1}, {3.9f, 0.26f, 0.18f}, {9.2f, 0.07f, 0.06f}};
const Partial P_MUSICBOX[] = {{1, 1, 1}, {2.76f, 0.30f, 0.45f}, {5.40f, 0.13f, 0.22f}, {8.93f, 0.05f, 0.10f}};
const Partial P_HARP[] = {{1, 1, 1}, {2, 0.42f, 0.60f}, {3, 0.20f, 0.42f}, {4, 0.10f, 0.30f}, {5, 0.05f, 0.22f}, {6, 0.03f, 0.18f}};
const Inst VIBES = {P_VIBES, 3, 0.0012f, 0.006f, 0.16f, 0}, PIANO = {P_PIANO, 7, 0.0007f, 0.004f, 0, 0.00035f},
           MARIMBA = {P_MARIMBA, 3, 0, 0.003f, 0, 0}, MUSICBOX = {P_MUSICBOX, 4, 0.0010f, 0.002f, 0, 0},
           HARP = {P_HARP, 6, 0.0005f, 0.002f, 0, 0};
// Each tune: a chord progression that leads back into its own start, broken chords under the melody, one cycle
// exactly as long as its bars (generated from the tab app's tables, user request 2026-12-11).
const Note N_BASIC[] = {{0.0f, 50, 1.4f, 0.13f}, {0.0f, 74, 1.1f, 0.3f}, {0.22f, 78, 1.1f, 0.3f}, {0.44f, 57, 1.4f, 0.13f}, {0.44f, 81, 1.1f, 0.3f}, {0.66f, 86, 1.1f, 0.3f}, {0.88f, 62, 1.4f, 0.13f}, {1.1f, 83, 1.1f, 0.3f}, {1.32f, 57, 1.4f, 0.13f}, {1.32f, 81, 1.1f, 0.3f}, {1.54f, 78, 1.1f, 0.3f}, {1.76f, 47, 1.4f, 0.13f}, {1.76f, 74, 1.1f, 0.3f}, {2.2f, 54, 1.4f, 0.13f}, {2.64f, 59, 1.4f, 0.13f}, {2.64f, 78, 1.1f, 0.3f}, {2.86f, 81, 1.1f, 0.3f}, {3.08f, 54, 1.4f, 0.13f}, {3.08f, 83, 1.1f, 0.3f}, {3.52f, 43, 1.4f, 0.13f}, {3.52f, 86, 1.1f, 0.3f}, {3.74f, 83, 1.1f, 0.3f}, {3.96f, 50, 1.4f, 0.13f}, {3.96f, 79, 1.1f, 0.3f}, {4.18f, 83, 1.1f, 0.3f}, {4.4f, 55, 1.4f, 0.13f}, {4.62f, 86, 1.1f, 0.3f}, {4.84f, 50, 1.4f, 0.13f}, {4.84f, 88, 1.1f, 0.3f}, {5.06f, 86, 1.1f, 0.3f}, {5.28f, 45, 1.4f, 0.13f}, {5.28f, 85, 1.1f, 0.3f}, {5.5f, 81, 1.1f, 0.3f}, {5.72f, 52, 1.4f, 0.13f}, {5.72f, 76, 1.1f, 0.3f}, {6.16f, 57, 1.4f, 0.13f}, {6.16f, 81, 1.1f, 0.3f}, {6.6f, 52, 1.4f, 0.13f}, {6.6f, 83, 1.1f, 0.3f}, {6.82f, 81, 1.1f, 0.3f}};
const Note N_MARIMBA[] = {{0.0f, 48, 0.9f, 0.24f}, {0.0f, 72, 0.4f, 0.3f}, {0.225f, 76, 0.4f, 0.3f}, {0.45f, 55, 0.9f, 0.24f}, {0.45f, 79, 0.4f, 0.3f}, {0.6f, 60, 0.9f, 0.24f}, {0.6f, 84, 0.4f, 0.3f}, {0.825f, 79, 0.4f, 0.3f}, {0.9f, 55, 0.9f, 0.24f}, {1.05f, 76, 0.4f, 0.3f}, {1.2f, 45, 0.9f, 0.24f}, {1.2f, 69, 0.4f, 0.3f}, {1.425f, 72, 0.4f, 0.3f}, {1.65f, 52, 0.9f, 0.24f}, {1.65f, 76, 0.4f, 0.3f}, {1.8f, 57, 0.9f, 0.24f}, {1.8f, 81, 0.4f, 0.3f}, {2.025f, 76, 0.4f, 0.3f}, {2.1f, 52, 0.9f, 0.24f}, {2.25f, 72, 0.4f, 0.3f}, {2.4f, 41, 0.9f, 0.24f}, {2.4f, 65, 0.4f, 0.3f}, {2.625f, 69, 0.4f, 0.3f}, {2.85f, 48, 0.9f, 0.24f}, {2.85f, 72, 0.4f, 0.3f}, {3.0f, 53, 0.9f, 0.24f}, {3.0f, 77, 0.4f, 0.3f}, {3.225f, 81, 0.4f, 0.3f}, {3.3f, 48, 0.9f, 0.24f}, {3.45f, 84, 0.4f, 0.3f}, {3.6f, 43, 0.9f, 0.24f}, {3.6f, 67, 0.4f, 0.3f}, {3.825f, 71, 0.4f, 0.3f}, {4.05f, 50, 0.9f, 0.24f}, {4.05f, 74, 0.4f, 0.3f}, {4.2f, 55, 0.9f, 0.24f}, {4.2f, 79, 0.4f, 0.3f}, {4.425f, 83, 0.4f, 0.3f}, {4.5f, 47, 0.9f, 0.24f}, {4.65f, 74, 0.4f, 0.3f}};
const Note N_WALK[] = {{0.0f, 43, 0.8f, 0.13f}, {0.0f, 74, 0.8f, 0.32f}, {0.125f, 50, 0.8f, 0.13f}, {0.25f, 55, 0.8f, 0.13f}, {0.25f, 79, 0.8f, 0.32f}, {0.375f, 59, 0.8f, 0.13f}, {0.375f, 81, 0.8f, 0.32f}, {0.5f, 62, 0.8f, 0.13f}, {0.5f, 83, 0.8f, 0.32f}, {0.625f, 59, 0.8f, 0.13f}, {0.75f, 55, 0.8f, 0.13f}, {0.75f, 86, 0.8f, 0.32f}, {0.875f, 50, 0.8f, 0.13f}, {1.0f, 40, 0.8f, 0.13f}, {1.0f, 83, 0.8f, 0.32f}, {1.125f, 47, 0.8f, 0.13f}, {1.125f, 81, 0.8f, 0.32f}, {1.25f, 52, 0.8f, 0.13f}, {1.25f, 79, 0.8f, 0.32f}, {1.375f, 55, 0.8f, 0.13f}, {1.5f, 59, 0.8f, 0.13f}, {1.5f, 76, 0.8f, 0.32f}, {1.625f, 55, 0.8f, 0.13f}, {1.75f, 52, 0.8f, 0.13f}, {1.75f, 79, 0.8f, 0.32f}, {1.875f, 47, 0.8f, 0.13f}, {2.0f, 36, 0.8f, 0.13f}, {2.0f, 81, 0.8f, 0.32f}, {2.125f, 43, 0.8f, 0.13f}, {2.25f, 48, 0.8f, 0.13f}, {2.25f, 83, 0.8f, 0.32f}, {2.375f, 52, 0.8f, 0.13f}, {2.375f, 84, 0.8f, 0.32f}, {2.5f, 55, 0.8f, 0.13f}, {2.5f, 86, 0.8f, 0.32f}, {2.625f, 52, 0.8f, 0.13f}, {2.75f, 48, 0.8f, 0.13f}, {2.75f, 88, 0.8f, 0.32f}, {2.875f, 43, 0.8f, 0.13f}, {3.0f, 38, 0.8f, 0.13f}, {3.0f, 86, 0.8f, 0.32f}, {3.125f, 45, 0.8f, 0.13f}, {3.25f, 50, 0.8f, 0.13f}, {3.25f, 83, 0.8f, 0.32f}, {3.375f, 54, 0.8f, 0.13f}, {3.375f, 81, 0.8f, 0.32f}, {3.5f, 57, 0.8f, 0.13f}, {3.5f, 78, 0.8f, 0.32f}, {3.625f, 54, 0.8f, 0.13f}, {3.75f, 50, 0.8f, 0.13f}, {3.75f, 76, 0.8f, 0.32f}, {3.875f, 45, 0.8f, 0.13f}};
const Note N_MUSICBOX[] = {{0.0f, 53, 1.0f, 0.14f}, {0.0f, 81, 0.9f, 0.3f}, {0.26f, 60, 1.0f, 0.14f}, {0.52f, 65, 1.0f, 0.14f}, {0.52f, 84, 0.9f, 0.3f}, {0.78f, 50, 1.0f, 0.14f}, {0.78f, 89, 0.9f, 0.3f}, {1.04f, 57, 1.0f, 0.14f}, {1.04f, 88, 0.9f, 0.3f}, {1.3f, 62, 1.0f, 0.14f}, {1.3f, 86, 0.9f, 0.3f}, {1.56f, 46, 1.0f, 0.14f}, {1.56f, 86, 0.9f, 0.3f}, {1.82f, 53, 1.0f, 0.14f}, {2.08f, 58, 1.0f, 0.14f}, {2.08f, 82, 0.9f, 0.3f}, {2.34f, 48, 1.0f, 0.14f}, {2.34f, 84, 0.9f, 0.3f}, {2.6f, 55, 1.0f, 0.14f}, {2.6f, 82, 0.9f, 0.3f}, {2.86f, 60, 1.0f, 0.14f}, {2.86f, 79, 0.9f, 0.3f}, {3.12f, 53, 1.0f, 0.14f}, {3.12f, 81, 0.9f, 0.3f}, {3.38f, 60, 1.0f, 0.14f}, {3.64f, 65, 1.0f, 0.14f}, {3.64f, 84, 0.9f, 0.3f}, {3.9f, 50, 1.0f, 0.14f}, {3.9f, 89, 0.9f, 0.3f}, {4.16f, 57, 1.0f, 0.14f}, {4.16f, 88, 0.9f, 0.3f}, {4.42f, 62, 1.0f, 0.14f}, {4.42f, 86, 0.9f, 0.3f}, {4.68f, 46, 1.0f, 0.14f}, {4.68f, 86, 0.9f, 0.3f}, {4.94f, 53, 1.0f, 0.14f}, {4.94f, 89, 0.9f, 0.3f}, {5.2f, 58, 1.0f, 0.14f}, {5.2f, 91, 0.9f, 0.3f}, {5.46f, 48, 1.0f, 0.14f}, {5.46f, 88, 0.9f, 0.3f}, {5.72f, 55, 1.0f, 0.14f}, {5.72f, 86, 0.9f, 0.3f}, {5.98f, 58, 1.0f, 0.14f}, {5.98f, 82, 0.9f, 0.3f}};
const Note N_HARP[] = {{0.0f, 50, 1.1f, 0.2f}, {0.2f, 57, 1.1f, 0.2f}, {0.4f, 62, 1.1f, 0.2f}, {0.6f, 66, 1.1f, 0.2f}, {0.8f, 69, 1.1f, 0.2f}, {1.0f, 78, 1.2f, 0.32f}, {1.2f, 81, 1.2f, 0.32f}, {1.4f, 86, 1.2f, 0.32f}, {1.6f, 47, 1.1f, 0.2f}, {1.8f, 54, 1.1f, 0.2f}, {2.0f, 59, 1.1f, 0.2f}, {2.2f, 62, 1.1f, 0.2f}, {2.4f, 66, 1.1f, 0.2f}, {2.6f, 78, 1.2f, 0.32f}, {2.8f, 83, 1.2f, 0.32f}, {3.0f, 81, 1.2f, 0.32f}, {3.2f, 43, 1.1f, 0.2f}, {3.4f, 50, 1.1f, 0.2f}, {3.6f, 55, 1.1f, 0.2f}, {3.8f, 59, 1.1f, 0.2f}, {4.0f, 62, 1.1f, 0.2f}, {4.2f, 79, 1.2f, 0.32f}, {4.4f, 83, 1.2f, 0.32f}, {4.6f, 88, 1.2f, 0.32f}, {4.8f, 45, 1.1f, 0.2f}, {5.0f, 52, 1.1f, 0.2f}, {5.2f, 57, 1.1f, 0.2f}, {5.4f, 61, 1.1f, 0.2f}, {5.6f, 64, 1.1f, 0.2f}, {5.8f, 85, 1.2f, 0.32f}, {6.0f, 83, 1.2f, 0.32f}, {6.2f, 81, 1.2f, 0.32f}};
const Tune TUNES[SOUND_TUNES] = {{7.04f, &VIBES, N_BASIC, 40},
                                 {4.8f, &MARIMBA, N_MARIMBA, 40},
                                 {4.0f, &PIANO, N_WALK, 52},
                                 {6.24f, &MUSICBOX, N_MUSICBOX, 45},
                                 {6.4f, &HARP, N_HARP, 32}};

volatile int tuneWanted = 0, volumeWanted = 100;
int16_t* made = nullptr;          // the made ringtone in PSRAM (one at a time)
uint32_t madeSamples = 0;
volatile int madeTune = -1;       // which one `made` holds (-1: none)
volatile uint32_t madeMs = 0;

// One cycle of TUNES[tune] into `made`; notes still sounding at its end run on into its start (no gap in the loop). Runs in the sound task at a low priority (the links come first).
bool makeTune(int tune) {
  if(madeTune == tune && made) return true;
  const Tune& tn = TUNES[tune];
  const uint32_t n = uint32_t(RATE * tn.cycle);
  float* dry = static_cast<float*>(heap_caps_calloc(n, sizeof(float), MALLOC_CAP_SPIRAM));
  if(!dry) return false;
  const uint32_t t0 = millis();
  const UBaseType_t prio = uxTaskPriorityGet(nullptr);
  vTaskPrioritySet(nullptr, 1);
  const Inst& in = *tn.inst;
  const int voices = in.detune > 0 ? 2 : 1;
  for(int ni = 0; ni < tn.n; ++ni) {
    const Note& nt = tn.notes[ni];
    const uint32_t s0 = uint32_t(nt.at * RATE);
    if(s0 >= n) continue;
    const float f0 = 440.0f * powf(2.0f, (nt.key - 69) / 12.0f), gain = nt.gain / voices;
    for(int pi = 0; pi < in.n; ++pi) {
      const float tau = nt.decay * in.p[pi].decay;
      const uint32_t len = std::min(2 * n, uint32_t(tau * 5.5f * RATE));   // to -48 dB
      const float stretch = in.stiff > 0 ? sqrtf(1 + in.stiff * (pi + 1) * (pi + 1)) : 1.0f;
      const float decay = expf(-1.0f / (tau * RATE)), attackStep = 1.0f / (in.attack * RATE);
      const bool trem = in.tremolo > 0 && pi == 0;
      const float tw = 2 * float(M_PI) * 5.2f / RATE, tc = cosf(tw), ts = sinf(tw);
      for(int v = 0; v < voices; ++v) {
        const float f = f0 * in.p[pi].ratio * stretch * (voices == 1 ? 1.0f : v == 0 ? 1 - in.detune : 1 + in.detune);
        if(f > RATE * 0.45f) continue;
        const float w = 2 * float(M_PI) * f / RATE, c = cosf(w), s = sinf(w), a = gain * in.p[pi].level;
        float x = 1, y = 0;       // (cos, sin) of the tone, turned by w each sample
        float tx = 1, ty = 0;     // the tremolo's
        float env = 1;
        uint32_t at = s0;
        for(uint32_t i = 0; i < len; ++i) {
          float e = env;
          const float att = float(i) * attackStep;
          if(att < 1) e *= att;
          if(trem) {
            e *= 1 - in.tremolo * 0.5f * (1 - tx);
            const float nx = tx * tc - ty * ts; ty = tx * ts + ty * tc; tx = nx;
          }
          dry[at] += a * e * y;
          if(++at == n) at = 0;
          const float nx = x * c - y * s; y = x * s + y * c; x = nx;
          env *= decay;
        }
        vTaskDelay(1);
      }
    }
  }
  float peak = 1e-6f;
  for(uint32_t i = 0; i < n; ++i) peak = std::max(peak, fabsf(dry[i]));
  heap_caps_free(made); made = nullptr; madeTune = -1;
  made = static_cast<int16_t*>(heap_caps_malloc(n * sizeof(int16_t), MALLOC_CAP_SPIRAM));
  if(made) {
    const float k = 0.5f * 32767 / peak;   // every tune as loud as the melody in the assets (-6 dBFS)
    for(uint32_t i = 0; i < n; ++i) made[i] = int16_t(dry[i] * k);
    madeSamples = n; madeTune = tune;
  }
  heap_caps_free(dry);
  vTaskPrioritySet(nullptr, prio);
  madeMs = millis() - t0;
  return made != nullptr;
}

int failed = -1;   // a ringtone there was no memory for: not tried over and over

// A recording's voices: one ring buffer per side (8 kHz), written by the video task, read here.
// ~2 s a side (power of two, PSRAM): LANcap paces a playback by its recorded times, but a busy LANcap (another pad's CCTV,
// 2026-12-12) can hold records back and then send them together; 1 s was measured to overflow (a third of a call dropped).
constexpr uint32_t VOICE_CAP = 16384;
constexpr uint32_t VOICE_PRIME = 1200;            // 150 ms in a side's buffer before it is heard (and after a gap)
int16_t* voiceBuf[2] = {};
uint32_t voiceW[2] = {}, voiceR[2] = {};          // positions (wrap freely; the index is & (VOICE_CAP - 1))
volatile bool voiceWant = false, voiceOn = false;
volatile uint32_t voiceSerial = 0;                // every soundVoice(true): what is buffered from before is dropped
volatile uint32_t voiceSamples = 0, voiceDropped = 0;
// Debug (serial SOUND): per side since boot: pushed, dropped, dropped while the speaker was not on yet, the fullest the
// buffer got, how often it ran dry (waits for VOICE_PRIME again); voice loops started.
volatile uint32_t vPushed[2], vDropped[2], vDroppedIdle[2], vMaxFill[2], vDry[2], vLoops;
// Next 48 kHz sample of one side: 8 kHz linearly stretched six times. primed: heard since enough was buffered.
int32_t voiceNext(int side, bool& primed, int& phase) {
  const uint32_t w = __atomic_load_n(&voiceW[side], __ATOMIC_ACQUIRE), r = voiceR[side];
  const uint32_t have = w - r;
  if(!primed) { if(have < VOICE_PRIME) return 0; primed = true; phase = 0; }
  if(have < 2) { primed = false; ++vDry[side]; return 0; }   // ran dry: wait for the next 150 ms
  const int16_t* b = voiceBuf[side];
  const int32_t a = b[r & (VOICE_CAP - 1)], c = b[(r + 1) & (VOICE_CAP - 1)];
  const int32_t v = a + (c - a) * phase / 6;
  if(++phase == 6) { phase = 0; __atomic_store_n(&voiceR[side], r + 1, __ATOMIC_RELEASE); if(side == 0) ++voiceSamples; }
  return v;
}
void voiceLoop(int16_t* buf) {   // while a recording plays and nothing rings
  if(!voiceBuf[0] || !voiceBuf[1]) { while(voiceWant && !want) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100)); return; }
  for(int i = 0; i < 2; ++i) voiceR[i] = __atomic_load_n(&voiceW[i], __ATOMIC_ACQUIRE);   // only what comes from now
  i2s.setPins(PIN_BCLK, PIN_WS, PIN_DOUT, -1, PIN_MCLK);
  if(!i2s.begin(I2S_MODE_STD, RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO)) {
    error = "i2s start failed"; while(voiceWant && !want) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100)); return;
  }
  if(!codecStart()) {
    error = "codec write failed"; codecStop(); i2s.end();
    while(voiceWant && !want) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
    return;
  }
  error = ""; playing = true; voiceOn = true; ++vLoops;
  bool primed[2] = {false, false}; int phase[2] = {0, 0}; int stalls = 0; bool broke = false;
  uint32_t seen = voiceSerial;
  while(voiceWant && !want) {
    if(seen != voiceSerial) {   // a new start (a seek) without a pause long enough to be seen: from the new position
      seen = voiceSerial;
      for(int i = 0; i < 2; ++i) { voiceR[i] = __atomic_load_n(&voiceW[i], __ATOMIC_ACQUIRE); primed[i] = false; }
    }
    const int vol = volumeWanted;
    const int32_t gain = vol * vol * 32768 / 10000;   // Q15, like the ring
    for(int i = 0; i < FRAMES; ++i) {
      int32_t v = (voiceNext(0, primed[0], phase[0]) + voiceNext(1, primed[1], phase[1])) * gain >> 15;
      v = std::max<int32_t>(-32768, std::min<int32_t>(32767, v));
      buf[2*i] = buf[2*i + 1] = int16_t(v);
    }
    if(i2s.write(reinterpret_cast<const uint8_t*>(buf), FRAMES * 4) != size_t(FRAMES * 4)) {
      vTaskDelay(pdMS_TO_TICKS(5));
      if(++stalls > 40) { error = "i2s write stalled"; broke = true; break; }
    } else stalls = 0;
  }
  memset(buf, 0, FRAMES * 4);
  for(int k = 0; k < 8; ++k) i2s.write(reinterpret_cast<const uint8_t*>(buf), FRAMES * 4);   // DMA plays out
  codecStop();
  i2s.end();
  playing = false; voiceOn = false;
  // After a failure: not again for this playback. (After a normal stop the next one may already be wanted: on at once.)
  if(broke) while(voiceWant && !want) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
}
void playTask(void*) {
  static int16_t buf[2 * FRAMES];   // stereo: the same sample on both slots (the codec's DAC takes the left one)
  for(;;) {
    while(!want && !voiceWant) {   // idle: a newly chosen ringtone is made now, so the next ring starts at once
      const int t = tuneWanted;
      if(madeTune != t && failed != t) { if(!makeTune(t)) failed = t; continue; }
      ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
    if(!want) { voiceLoop(buf); continue; }   // a recording's voices (a ring ends them)
    const int tune = tuneWanted;
    const int16_t* pcm = RING_PCM; uint32_t samples = RING_SAMPLES;
    // Not made yet (a ring within seconds of the start or of choosing it) or no memory: the melody in the assets, now.
    if(madeTune == tune && made) { pcm = made; samples = madeSamples; }
    else if(!RING_PCM || RING_RATE != RATE) { error = "no ring sound in assets"; waitOff(); continue; }
    i2s.setPins(PIN_BCLK, PIN_WS, PIN_DOUT, -1, PIN_MCLK);
    if(!i2s.begin(I2S_MODE_STD, RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO)) {
      error = "i2s start failed"; waitOff(); continue;
    }
    if(!codecStart()) { error = "codec write failed"; codecStop(); i2s.end(); waitOff(); continue; }
    error = ""; playing = true; ++starts;
    uint32_t pos = 0;
    int fade = -1, stalls = 0;
    while(fade != 0) {
      if((!want || tuneWanted != tune) && fade < 0) fade = FADE;   // another ringtone chosen: this one ends, the next starts
      const int vol = volumeWanted;
      const int32_t gain = vol * vol * 32768 / 10000;   // Q15
      for(int i = 0; i < FRAMES; ++i) {
        int32_t v = pcm[pos] * gain >> 15;
        if(fade >= 0) { v = v * fade / FADE; if(fade > 0) --fade; }
        buf[2*i] = buf[2*i + 1] = int16_t(v);
        if(++pos >= samples) { pos = 0; ++loops; }
      }
      // A write that takes nothing (driver error) must not spin this task (priority 5) on core 0.
      if(i2s.write(reinterpret_cast<const uint8_t*>(buf), sizeof(buf)) != sizeof(buf)) {
        vTaskDelay(pdMS_TO_TICKS(5));
        if(++stalls > 40) { error = "i2s write stalled"; break; }
      } else stalls = 0;
    }
    memset(buf, 0, sizeof(buf));
    for(int k = 0; k < 8; ++k) i2s.write(reinterpret_cast<const uint8_t*>(buf), sizeof(buf));   // DMA plays out
    codecStop();
    i2s.end();
    playing = false;
  }
}
}  // namespace

void soundVoice(bool on) {
  if(on) ++voiceSerial;
  if(on == voiceWant) return;
  voiceWant = on;
  if(task) xTaskNotifyGive(task);
}
void soundVoicePush(int side, const int16_t* pcm, int n) {
  if(!voiceWant || side < 0 || side > 1 || !voiceBuf[side] || n <= 0) return;
  const uint32_t w = voiceW[side], r = __atomic_load_n(&voiceR[side], __ATOMIC_ACQUIRE);
  vPushed[side] += uint32_t(n);
  if(w - r + uint32_t(n) > VOICE_CAP) {   // the speaker is behind: dropped
    voiceDropped += uint32_t(n); vDropped[side] += uint32_t(n); if(!voiceOn) vDroppedIdle[side] += uint32_t(n);
    return;
  }
  if(w - r + uint32_t(n) > vMaxFill[side]) vMaxFill[side] = w - r + uint32_t(n);
  for(int i = 0; i < n; ++i) voiceBuf[side][(w + uint32_t(i)) & (VOICE_CAP - 1)] = pcm[i];
  __atomic_store_n(&voiceW[side], w + uint32_t(n), __ATOMIC_RELEASE);
}
void soundVoiceDebug(char* out, size_t n) {
  snprintf(out, n, "SOUND|voice_sides|loops|%lu|a|%lu|%lu|%lu|%lu|%lu|b|%lu|%lu|%lu|%lu|%lu", (unsigned long)vLoops,
           (unsigned long)vPushed[0], (unsigned long)vDropped[0], (unsigned long)vDroppedIdle[0], (unsigned long)vMaxFill[0],
           (unsigned long)vDry[0], (unsigned long)vPushed[1], (unsigned long)vDropped[1], (unsigned long)vDroppedIdle[1],
           (unsigned long)vMaxFill[1], (unsigned long)vDry[1]);
}
bool soundBegin() {
  pinMode(PIN_PA, OUTPUT);
  digitalWrite(PIN_PA, LOW);   // amplifier off unless it rings
  codecOk = rd(0xFD) == 0x83 && rd(0xFE) == 0x11;   // chip ID ES8311
  if(!codecOk) { error = "no codec"; return false; }
  codecStop();   // low power until the first ring
  for(int i = 0; i < 2; ++i) voiceBuf[i] = static_cast<int16_t*>(heap_caps_malloc(VOICE_CAP * 2, MALLOC_CAP_SPIRAM));
  xTaskCreatePinnedToCore(playTask, "sound", 4096, nullptr, 5, &task, 0);
  return task != nullptr;
}

void soundRing(bool on) {
  if(on == want || !task) return;
  want = on;
  xTaskNotifyGive(task);
}

const char* const SOUND_TUNE_NAMES[SOUND_TUNES] = {"기본 멜로디", "마림바", "산책", "오르골", "아침 햇살"};
void soundSet(int tune, int volumePercent) {
  tuneWanted = std::min(SOUND_TUNES - 1, std::max(0, tune));
  volumeWanted = std::min(100, std::max(10, volumePercent));
  if(task) xTaskNotifyGive(task);
}
bool soundReady() { return madeTune == tuneWanted; }
uint32_t soundCycleMs() {
  const int t = tuneWanted;
  return uint32_t(TUNES[t].cycle * 1000);
}

SoundStatus soundStatus() {
  return {codecOk, playing, starts, loops, error, tuneWanted, volumeWanted, madeMs, voiceOn, voiceSamples, voiceDropped};
}
