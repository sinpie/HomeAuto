#include "sound.h"
#include "assets.h"
#include <Arduino.h>
#include <Wire.h>
#include <ESP_I2S.h>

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

void playTask(void*) {
  static int16_t buf[2 * FRAMES];   // stereo: the same sample on both slots (the codec's DAC takes the left one)
  for(;;) {
    while(!want) ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    if(!RING_PCM || RING_RATE != RATE) { error = "no ring sound in assets"; waitOff(); continue; }
    i2s.setPins(PIN_BCLK, PIN_WS, PIN_DOUT, -1, PIN_MCLK);
    if(!i2s.begin(I2S_MODE_STD, RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO)) {
      error = "i2s start failed"; waitOff(); continue;
    }
    if(!codecStart()) { error = "codec write failed"; codecStop(); i2s.end(); waitOff(); continue; }
    error = ""; playing = true; ++starts;
    uint32_t pos = 0;
    int fade = -1;
    while(fade != 0) {
      if(!want && fade < 0) fade = FADE;
      for(int i = 0; i < FRAMES; ++i) {
        int32_t v = RING_PCM[pos];
        if(fade >= 0) { v = v * fade / FADE; if(fade > 0) --fade; }
        buf[2*i] = buf[2*i + 1] = int16_t(v);
        if(++pos >= RING_SAMPLES) { pos = 0; ++loops; }
      }
      i2s.write(reinterpret_cast<const uint8_t*>(buf), sizeof(buf));
    }
    memset(buf, 0, sizeof(buf));
    for(int k = 0; k < 8; ++k) i2s.write(reinterpret_cast<const uint8_t*>(buf), sizeof(buf));   // DMA plays out
    codecStop();
    i2s.end();
    playing = false;
  }
}
}  // namespace

bool soundBegin() {
  pinMode(PIN_PA, OUTPUT);
  digitalWrite(PIN_PA, LOW);   // amplifier off unless it rings
  codecOk = rd(0xFD) == 0x83 && rd(0xFE) == 0x11;   // chip ID ES8311
  if(!codecOk) { error = "no codec"; return false; }
  codecStop();   // low power until the first ring
  xTaskCreatePinnedToCore(playTask, "sound", 3072, nullptr, 5, &task, 0);
  return task != nullptr;
}

void soundRing(bool on) {
  if(on == want || !task) return;
  want = on;
  xTaskNotifyGive(task);
}

SoundStatus soundStatus() { return {codecOk, playing, starts, loops, error}; }
