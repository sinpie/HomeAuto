// Updates through LANcap: see ota.h. The video task runs the download and the apply; the UI only says when it is idle.
#include "ota.h"
#include <Arduino.h>
#include <Preferences.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <algorithm>
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include <mbedtls/sha256.h>
#include <mbedtls/ecdsa.h>
#include "ota_key.h"
#include "app_version.h"

// The build mark: tools/ota_pack.py reads the same text out of the .bin, so the package and the firmware agree on the
// build without a generated header. build.ps1 touches this file so the mark is new on every build.
extern "C" { __attribute__((used)) const char OTA_BUILD_MARK[] = "HPBUILD:" __DATE__ " " __TIME__; }
// The shared version (VERSION at the repo root, through app_version.h); tools/ota_pack.py checks it is in the .bin.
extern "C" { __attribute__((used)) const char OTA_VERSION_MARK[] = "HPVERSION:" APP_VERSION; }

// The core keeps a new app "pending" when this says so; otaTick() marks it good after 60 s (a crash before: rollback).
extern "C" bool verifyRollbackLater() { return true; }

namespace {
constexpr uint32_t HEAD_SIZE = 256, PIECE = 32768, ANSWER_MS = 30000, BACKOFF_MS = 10UL * 60 * 1000, GOOD_AFTER_MS = 60000;
constexpr uint32_t PACKAGE_MAX = 16UL << 20;
constexpr int OUTSTANDING = 2;

enum Phase : uint8_t { P_IDLE, P_HEAD, P_APP, P_ASSETS, P_READY, P_APPLY, P_FAILED };
const char* const PHASE_NAMES[] = {"idle", "head", "app", "assets", "ready", "apply", "failed"};

portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
// Under lock (UI and video task).
uint64_t annBuild = 0; uint32_t annSize = 0;   // LANcap's announcement
char annName[16] = ""; bool annSeen = false;
volatile uint8_t progress = 0;                  // percent of what is fetched (the app and the assets together)
uint32_t installedAt = 0; bool justApplied = false, stampPending = false;
volatile Phase phase = P_IDLE;
volatile bool applyWanted = false, uiParked = false, checkAgain = false;
char why[20] = "-";

// Video task only.
uint64_t own = 0, badBuild = 0, doneBuild = 0;   // doneBuild: looked at and nothing to do
uint64_t pkgBuild = 0;
uint32_t appSize = 0, assetsSize = 0, failedAt = 0;
uint8_t appSha[32], assetsSha[32];
bool needApp = false, needAssets = false;
const esp_partition_t* appPart = nullptr;
esp_ota_handle_t appHandle = 0;
bool appOpen = false;
uint8_t* assetsBuf = nullptr;
mbedtls_sha256_context sha;
bool shaOn = false;
uint32_t wantFrom = 0, wantTo = 0;   // the package range of the current phase
uint32_t nextAsk = 0, nextGot = 0;   // next offset to ask for, next offset expected
uint32_t asked[OUTSTANDING]; int askedCount = 0;
uint32_t lastAnswerAt = 0, pauseUntil = 0;
volatile bool dropWanted = false;
uint32_t dbgStartAt = 0, dbgTookMs = 0, dbgY = 0;
uint32_t dbgSent = 0, dbgUpFail = 0, dbgPieces = 0, dbgWriteUsMax = 0, dbgWriteMs = 0, dbgGapMsMax = 0, dbgLastPieceAt = 0;
constexpr uint32_t PAUSE_MS = 30000;
uint8_t head[HEAD_SIZE];
uint32_t headGot = 0;
// Pieces wait here (PSRAM) and are written 4 KB at a time while the socket waits (otaStep): a 32 KB flash write takes
// ~0.44 s, and a socket left unread that long closes LANcap's TCP window (zero window, then probes seconds apart:
// measured 1 piece per ~10 s, 2026-12-13).
constexpr uint32_t FIFO_SIZE = 3 * PIECE, WRITE_STEP = 4096;
uint8_t* fifo = nullptr;
uint32_t fifoHead = 0, fifoLen = 0;
uint32_t written = 0;                // package offset taken from the queue (hashed and written)

uint64_t parseMark(const char* d, const char* t) {   // "Dec 12 2026" "22:30:15" -> 20261212223015
  static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
  char mon[4] = {d[0], d[1], d[2], 0};
  const char* p = strstr(months, mon);
  const int m = p ? int(p - months) / 3 + 1 : 0;
  const int day = atoi(d + 4), year = atoi(d + 7);
  const int hh = atoi(t), mm = atoi(t + 3), ss = atoi(t + 6);
  return ((((uint64_t(year) * 100 + m) * 100 + day) * 100 + hh) * 100 + mm) * 100 + ss;
}

void setWhy(const char* w) { portENTER_CRITICAL(&lock); snprintf(why, sizeof(why), "%s", w); portEXIT_CRITICAL(&lock); }
void setPhase(Phase p) { portENTER_CRITICAL(&lock); phase = p; portEXIT_CRITICAL(&lock); }

uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint64_t le64(const uint8_t* p) { return uint64_t(le32(p)) | uint64_t(le32(p + 4)) << 32; }

void freeFifo() { if(fifo) { heap_caps_free(fifo); fifo = nullptr; } fifoHead = fifoLen = 0; }
void dropWork() {
  freeFifo();
  if(appOpen) { esp_ota_abort(appHandle); appOpen = false; }
  if(shaOn) { mbedtls_sha256_free(&sha); shaOn = false; }
  if(assetsBuf) { heap_caps_free(assetsBuf); assetsBuf = nullptr; }
  askedCount = 0;
}
void fail(const char* w) {   // give up this package; again after the backoff or a new announcement
  dropWork();
  setWhy(w);
  failedAt = millis(); if(!failedAt) failedAt = 1;
  setPhase(P_FAILED);
  Serial.printf("OTA|failed|%s\n", w);
}

bool signatureOk(const uint8_t hash[32], const uint8_t sig[64]) {
  mbedtls_ecp_group grp; mbedtls_ecp_point q; mbedtls_mpi r, s;
  mbedtls_ecp_group_init(&grp); mbedtls_ecp_point_init(&q); mbedtls_mpi_init(&r); mbedtls_mpi_init(&s);
  const bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
                  mbedtls_ecp_point_read_binary(&grp, &q, OTA_PUBLIC_KEY, sizeof(OTA_PUBLIC_KEY)) == 0 &&
                  mbedtls_mpi_read_binary(&r, sig, 32) == 0 && mbedtls_mpi_read_binary(&s, sig + 32, 32) == 0 &&
                  mbedtls_ecdsa_verify(&grp, hash, 32, &q, &r, &s) == 0;
  mbedtls_mpi_free(&r); mbedtls_mpi_free(&s); mbedtls_ecp_point_free(&q); mbedtls_ecp_group_free(&grp);
  return ok;
}

// SHA-256 of the first n bytes of a partition (what is installed now), read in pieces with a pause for the other tasks.
bool partitionSha(const esp_partition_t* part, uint32_t n, uint8_t out[32]) {
  if(!part || n > part->size) return false;
  uint8_t* buf = static_cast<uint8_t*>(heap_caps_malloc(4096, MALLOC_CAP_INTERNAL));
  if(!buf) return false;
  mbedtls_sha256_context c; mbedtls_sha256_init(&c);
  bool ok = mbedtls_sha256_starts(&c, 0) == 0;
  for(uint32_t off = 0; ok && off < n; off += 4096) {
    const uint32_t k = n - off < 4096 ? n - off : 4096;
    ok = esp_partition_read(part, off, buf, k) == ESP_OK && mbedtls_sha256_update(&c, buf, k) == 0;
    if((off & 0xFFFF) == 0) vTaskDelay(1);
  }
  ok = ok && mbedtls_sha256_finish(&c, out) == 0;
  mbedtls_sha256_free(&c); heap_caps_free(buf);
  return ok;
}
const esp_partition_t* assetsPartition() {
  return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, nullptr);
}

bool startRange(uint32_t from, uint32_t to) {
  wantFrom = from; wantTo = to; nextAsk = from; nextGot = from; written = from; askedCount = 0; fifoHead = fifoLen = 0;
  if(!fifo) fifo = static_cast<uint8_t*>(heap_caps_malloc(FIFO_SIZE, MALLOC_CAP_SPIRAM));
  if(!fifo) return false;
  mbedtls_sha256_init(&sha); shaOn = true;
  return mbedtls_sha256_starts(&sha, 0) == 0;
}
bool startApp() {
  appPart = esp_ota_get_next_update_partition(nullptr);
  if(!appPart || appSize > appPart->size) { fail("no slot"); return false; }
  // Sequential writes: each sector is erased just before it is written (no long erase up front).
  if(esp_ota_begin(appPart, OTA_WITH_SEQUENTIAL_WRITES, &appHandle) != ESP_OK) { fail("ota begin"); return false; }
  appOpen = true;
  setPhase(P_APP);
  if(!startRange(HEAD_SIZE, HEAD_SIZE + appSize)) { fail("sha"); return false; }
  return true;
}
bool startAssets() {
  assetsBuf = static_cast<uint8_t*>(heap_caps_malloc(assetsSize, MALLOC_CAP_SPIRAM));
  if(!assetsBuf) { fail("no memory"); return false; }
  setPhase(P_ASSETS);
  if(!startRange(HEAD_SIZE + appSize, HEAD_SIZE + appSize + assetsSize)) { fail("sha"); return false; }
  return true;
}
void nextPart() {   // after the header or the app: the assets, or ready
  if(needAssets && phase != P_ASSETS) { startAssets(); return; }
  if(!needApp && !needAssets) { doneBuild = pkgBuild; setWhy("up to date"); setPhase(P_IDLE); return; }
  freeFifo();
  setWhy("-");
  setPhase(P_READY);
  dbgTookMs = millis() - dbgStartAt;
  Serial.printf("OTA|ready|build|%llu|app|%d|assets|%d\n", (unsigned long long)pkgBuild, needApp, needAssets);
}

void headerDone() {   // the 256-byte header: signature, sizes, what differs from what is installed
  uint8_t hash[32];
  if(mbedtls_sha256(head, 192, hash, 0) != 0) { fail("sha"); return; }
  if(memcmp(head, "HPOTA1\0\0", 8) || strncmp(reinterpret_cast<const char*>(head + 8), "p4", 8)) { fail("not p4"); return; }
  if(!signatureOk(hash, head + 192)) { fail("signature"); return; }
  if(le64(head + 16) != pkgBuild) { fail("build differs"); return; }
  appSize = le32(head + 24); assetsSize = le32(head + 28);
  memcpy(appSha, head + 32, 32); memcpy(assetsSha, head + 64, 32);
  if(uint64_t(HEAD_SIZE) + appSize + assetsSize != annSize || appSize < 1024) { fail("sizes"); return; }
  uint8_t now[32];
  // The app: a newer build is always another binary; the same build is this one (only the assets can differ).
  needApp = pkgBuild > own && !(partitionSha(esp_ota_get_running_partition(), appSize, now) && !memcmp(now, appSha, 32));
  const esp_partition_t* fat = assetsPartition();
  if(assetsSize && (!fat || assetsSize > fat->size)) { fail("assets too big"); return; }
  needAssets = assetsSize && !(partitionSha(fat, assetsSize, now) && !memcmp(now, assetsSha, 32));
  Serial.printf("OTA|header|build|%llu|app|%lu|%d|assets|%lu|%d\n", (unsigned long long)pkgBuild, (unsigned long)appSize,
                needApp, (unsigned long)assetsSize, needAssets);
  if(needApp) startApp(); else nextPart();
}

void rangeDone() {
  uint8_t got[32];
  const bool shaOk = shaOn && mbedtls_sha256_finish(&sha, got) == 0;
  if(shaOn) { mbedtls_sha256_free(&sha); shaOn = false; }
  if(phase == P_APP) {
    if(!shaOk || memcmp(got, appSha, 32)) { fail("app sha"); return; }
    appOpen = false;
    if(esp_ota_end(appHandle) != ESP_OK) { fail("app image"); return; }   // the image's own checks
  } else if(phase == P_ASSETS) {
    if(!shaOk || memcmp(got, assetsSha, 32)) { fail("assets sha"); return; }
    if(assetsSize < 16 || memcmp(assetsBuf, "HPA1", 4) || le32(assetsBuf + 8) != assetsSize) { fail("assets blob"); return; }
  }
  nextPart();
}
}  // namespace

uint64_t otaOwnBuild() {
  if(!own) own = parseMark(OTA_BUILD_MARK + 8, OTA_BUILD_MARK + 8 + 12);
  return own;
}

void otaBootCheck() {
  otaOwnBuild();
  Preferences p;
  if(!p.begin("ota", false)) return;
  const uint64_t tried = p.getULong64("try", 0);
  badBuild = p.getULong64("bad", 0);
  installedAt = p.getULong("at", 0);
  if(tried) {
    if(own >= tried) {
      Serial.printf("OTA|applied|%llu\n", (unsigned long long)tried);
      justApplied = true; stampPending = true;   // the time is stored once the clock is set (otaTick)
    }
    else { badBuild = tried; p.putULong64("bad", tried); Serial.printf("OTA|rolled_back|%llu\n", (unsigned long long)tried); }
    p.remove("try");
  }
  p.end();
}

void otaTick() {
  if(stampPending && time(nullptr) > 1700000000) {   // the clock is set: when this update went in
    stampPending = false; installedAt = uint32_t(time(nullptr));
    Preferences p; if(p.begin("ota", false)) { p.putULong("at", installedAt); p.end(); }
  }
  static bool done = false;
  if(done || millis() < GOOD_AFTER_MS) return;
  done = true;
  esp_ota_img_states_t st;
  const esp_partition_t* run = esp_ota_get_running_partition();
  if(run && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
    esp_ota_mark_app_valid_cancel_rollback();
    Serial.println("OTA|app|marked_good");
  }
}

void otaAnnounce(const char* rest) {
  char target[8] = ""; unsigned long long b = 0; unsigned long size = 0;
  if(sscanf(rest, "S|%7[^|]|%llu|%lu", target, &b, &size) != 3 || strcmp(target, "p4")) return;
  // The name after the size (LANcap cuts it to fit the line): the version, printable ASCII only.
  char name[16] = "";
  const char* p = rest;
  for(int bars = 0; *p && bars < 5; ++p) if(*p == '|') ++bars;
  if(*p && strcmp(p, "-")) {
    size_t k = 0;
    for(; p[k] && k < sizeof(name) - 1; ++k) name[k] = p[k] >= 0x20 && p[k] < 0x7f ? p[k] : '?';
    name[k] = 0;
  }
  portENTER_CRITICAL(&lock);
  annBuild = b; annSize = size <= PACKAGE_MAX ? uint32_t(size) : 0; annSeen = true;
  memcpy(annName, name, sizeof(annName));
  portEXIT_CRITICAL(&lock);
}
void otaLinkDown() { portENTER_CRITICAL(&lock); annBuild = 0; annSize = 0; annSeen = false; annName[0] = 0; portEXIT_CRITICAL(&lock); }

bool otaWantsLink() {
  const Phase p = phase;
  if(p == P_HEAD || p == P_APP || p == P_ASSETS) return true;
  if(p == P_READY || p == P_APPLY) return false;
  // Idle or failed: something new to look at?
  portENTER_CRITICAL(&lock);
  const uint64_t b = annBuild; const uint32_t size = annSize; const bool again = checkAgain;
  portEXIT_CRITICAL(&lock);
  if(!b || !size || b < otaOwnBuild() || b == badBuild || (b == doneBuild && !again)) return false;
  if(p == P_FAILED && b == pkgBuild && !again && millis() - failedAt < BACKOFF_MS) return false;
  return true;
}

void otaPump(bool busy, bool (*up)(const char*)) {
  if(phase == P_IDLE || phase == P_FAILED) {
    if(!otaWantsLink()) return;
    portENTER_CRITICAL(&lock);
    pkgBuild = annBuild; checkAgain = false;
    portEXIT_CRITICAL(&lock);
    dropWork();
    headGot = 0; needApp = needAssets = false;
    setWhy("-");
    setPhase(P_HEAD);
    dbgStartAt = millis(); dbgTookMs = 0; dbgPieces = dbgSent = dbgUpFail = 0; dbgGapMsMax = 0; dbgLastPieceAt = 0;
    dbgY = 0; dbgWriteMs = 0; dbgWriteUsMax = 0;
    wantFrom = 0; wantTo = HEAD_SIZE; nextAsk = 0; nextGot = 0; askedCount = 0; pauseUntil = 0;
    lastAnswerAt = millis();
  }
  if(phase != P_HEAD && phase != P_APP && phase != P_ASSETS) return;
  if(askedCount && millis() - lastAnswerAt > ANSWER_MS) { fail("noanswer"); return; }
  if(busy) { lastAnswerAt = millis(); return; }   // a call, a playback or the CCTV first; the clock waits too
  if(pauseUntil) {   // LANcap said busy / call
    if(int32_t(millis() - pauseUntil) < 0) { lastAnswerAt = millis(); return; }
    pauseUntil = 0; setWhy("-");
  }
  // Ask only while the queue has room for every piece out (they are not written as they come).
  while(askedCount < OUTSTANDING && nextAsk < wantTo &&
        (phase == P_HEAD || FIFO_SIZE - fifoLen >= uint32_t(askedCount + 1) * PIECE)) {
    const uint32_t len = wantTo - nextAsk < PIECE ? wantTo - nextAsk : PIECE;
    char t[48];
    snprintf(t, sizeof(t), "Op4|%llu|%lu|%lu", (unsigned long long)pkgBuild, (unsigned long)nextAsk, (unsigned long)len);
    if(!up(t)) { ++dbgUpFail; return; }
    ++dbgSent;
    if(!askedCount) lastAnswerAt = millis();
    asked[askedCount++] = nextAsk;
    nextAsk += len;
  }
}

bool otaRecord(char type, const uint8_t* rec, size_t n) {
  // A lone "K" is LANcap's 10-second keepalive (7.5); a piece always has a build after it.
  if((type != 'K' && type != 'Y') || n < 2) return false;
  const size_t k = n - 1 < 40 ? n - 1 : 40;
  char h[41]; memcpy(h, rec + 1, k); h[k] = 0;
  if(type == 'Y') {   // Y<build>|<why>
    ++dbgY;
    unsigned long long b = 0; char w[12] = "";
    if(sscanf(h, "%llu|%11s", &b, w) >= 1 && b == pkgBuild && (phase == P_HEAD || phase == P_APP || phase == P_ASSETS)) {
      if(!strcmp(w, "busy") || !strcmp(w, "call")) {   // LANcap is full or a call goes first: the same piece in 30 s
        nextAsk = nextGot; askedCount = 0; pauseUntil = millis() + PAUSE_MS; if(!pauseUntil) pauseUntil = 1;
        setWhy(w);
      } else { char r[20]; snprintf(r, sizeof(r), "lancap %s", w); fail(r); }
    }
    return true;
  }
  // K<build>|<offset>|<data>
  const char* bar1 = static_cast<const char*>(memchr(h, '|', k));
  const char* bar2 = bar1 ? static_cast<const char*>(memchr(bar1 + 1, '|', k - (bar1 + 1 - h))) : nullptr;
  if(!bar2) return true;
  const uint64_t b = strtoull(h, nullptr, 10);
  const uint32_t off = strtoul(bar1 + 1, nullptr, 10);
  const uint8_t* data = rec + 1 + (bar2 + 1 - h);
  const size_t len = n - (data - rec);
  if(b != pkgBuild || (phase != P_HEAD && phase != P_APP && phase != P_ASSETS)) return true;   // an old answer
  if(!askedCount || off != asked[0] || off != nextGot || !len || len > wantTo - off) { fail("out of order"); return true; }
  ++dbgPieces;
  if(dbgLastPieceAt && millis() - dbgLastPieceAt > dbgGapMsMax) dbgGapMsMax = millis() - dbgLastPieceAt;
  dbgLastPieceAt = millis();
  for(int i = 1; i < askedCount; ++i) asked[i - 1] = asked[i];
  --askedCount;
  lastAnswerAt = millis();
  nextGot = off + len;
  if(phase == P_HEAD) {
    memcpy(head + off, data, len); headGot = off + len;
    if(nextGot == wantTo) headerDone();
    return true;
  }
  if(!fifo || len > FIFO_SIZE - fifoLen) { fail("queue full"); return true; }   // never: asked only with room
  const uint32_t at = (fifoHead + fifoLen) % FIFO_SIZE, first = len < FIFO_SIZE - at ? len : FIFO_SIZE - at;
  memcpy(fifo + at, data, first);
  if(first < len) memcpy(fifo, data + first, len - first);
  fifoLen += len;
  return true;
}

void otaLinkLost() {   // pieces still out are asked again on the next link (the writes are sequential)
  if(askedCount) { nextAsk = nextGot; askedCount = 0; }
}

bool otaReady() { return phase == P_READY; }
void otaRequestApply() {
  portENTER_CRITICAL(&lock);
  if(phase == P_READY) { phase = P_APPLY; applyWanted = true; uiParked = false; }
  portEXIT_CRITICAL(&lock);
}
bool otaApplying() { return phase == P_APPLY; }
void otaUiParked() { uiParked = true; }
void otaDrop() { dropWanted = true; }
void otaCheckNow() { portENTER_CRITICAL(&lock); checkAgain = true; portEXIT_CRITICAL(&lock); failedAt = 0; }

// One step of the queue: hash and write (or copy) up to 4 KB, then back to the socket.
void drainStep() {
  if((phase != P_APP && phase != P_ASSETS) || !fifo || !fifoLen) return;
  const uint32_t k = std::min(std::min(fifoLen, WRITE_STEP), FIFO_SIZE - fifoHead);
  const uint8_t* d = fifo + fifoHead;
  if(mbedtls_sha256_update(&sha, d, k) != 0) { fail("sha"); return; }
  if(phase == P_APP) {
    const uint32_t t0 = micros();
    if(esp_ota_write(appHandle, d, k) != ESP_OK) { fail("app write"); return; }
    const uint32_t us = micros() - t0;
    if(us > dbgWriteUsMax) dbgWriteUsMax = us;
    dbgWriteMs += us / 1000;
  } else memcpy(assetsBuf + (written - wantFrom), d, k);
  fifoHead = (fifoHead + k) % FIFO_SIZE; fifoLen -= k; written += k;
  const uint64_t all = uint64_t(needApp ? appSize : 0) + (needAssets ? assetsSize : 0);
  const uint64_t done = (phase == P_ASSETS && needApp ? appSize : 0) + (written - wantFrom);
  progress = all ? uint8_t(done * 100 / all) : 0;
  if(written == wantTo) rangeDone();
}

void otaStep() {
  if(dropWanted && phase != P_APPLY) {   // test: back to idle, the same offer is fetched again
    dropWanted = false;
    dropWork(); doneBuild = 0;
    setWhy("dropped"); setPhase(P_IDLE);
  }
  drainStep();
  if(phase != P_APPLY || !applyWanted || !uiParked) return;
  applyWanted = false;
  Serial.printf("OTA|apply|build|%llu|app|%d|assets|%d\n", (unsigned long long)pkgBuild, needApp, needAssets);
  {
    Preferences p;
    if(p.begin("ota", false)) { p.putULong64("try", pkgBuild); p.end(); }
  }
  if(needApp && esp_ota_set_boot_partition(appPart) != ESP_OK) {
    Preferences p; if(p.begin("ota", false)) { p.remove("try"); p.end(); }
    fail("set boot"); uiParked = false; return;
  }
  if(needAssets) {
    // In place (no room for two blobs): all but the first sector, then the first sector with the header last, so a cut
    // leaves no valid header and the next start fetches the blob again.
    const esp_partition_t* fat = assetsPartition();
    const uint32_t total = (assetsSize + 4095) & ~4095u;
    bool ok = fat && esp_partition_erase_range(fat, 0, total) == ESP_OK;
    for(uint32_t off = 4096; ok && off < assetsSize; off += 65536) {
      const uint32_t k = assetsSize - off < 65536 ? assetsSize - off : 65536;
      ok = esp_partition_write(fat, off, assetsBuf + off, k) == ESP_OK;
      vTaskDelay(1);
    }
    ok = ok && esp_partition_write(fat, 0, assetsBuf, assetsSize < 4096 ? assetsSize : 4096) == ESP_OK;
    Serial.printf("OTA|assets|%s\n", ok ? "written" : "write failed");
  }
  Serial.println("OTA|restart");
  Serial.flush();
  delay(200);
  esp_restart();
}

const char* otaVersion() { return OTA_VERSION_MARK + 10; }   // read from the mark, so the linker keeps it
bool otaJustApplied() { const bool j = justApplied; justApplied = false; return j; }
void otaBuildText(uint64_t b, char* out, size_t n) {
  snprintf(out, n, "%04u.%02u.%02u %02u:%02u", unsigned(b / 10000000000ULL), unsigned(b / 100000000ULL % 100),
           unsigned(b / 1000000ULL % 100), unsigned(b / 10000ULL % 100), unsigned(b / 100ULL % 100));
}
void otaView(OtaView& v) {
  portENTER_CRITICAL(&lock);
  v.offer = annBuild; v.seen = annSeen; memcpy(v.offerName, annName, sizeof(v.offerName));
  v.phase = phase; memcpy(v.why, why, sizeof(v.why));
  portEXIT_CRITICAL(&lock);
  v.own = otaOwnBuild();
  v.percent = progress;
  v.installedAt = installedAt;
  v.rolledBack = v.offer && v.offer == badBuild;
  v.waiting = (v.phase == P_IDLE) && v.offer > v.own && !v.rolledBack && v.offer != doneBuild;
}

void otaStatus(char* out, size_t n) {
  portENTER_CRITICAL(&lock);
  const uint64_t b = annBuild; const uint32_t size = annSize; const Phase p = phase;
  char w[20]; memcpy(w, why, sizeof(w));
  portEXIT_CRITICAL(&lock);
  const esp_partition_t* run = esp_ota_get_running_partition();
  esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
  if(run) esp_ota_get_state_partition(run, &st);
  const uint32_t done = p == P_APP || p == P_ASSETS ? nextGot - wantFrom : 0, all = p == P_APP || p == P_ASSETS ? wantTo - wantFrom : 0;
  snprintf(out, n, "OTA|own|%llu|slot|%s|state|%d|offer|%llu|%lu|phase|%s|got|%lu|%lu|app|%d|assets|%d|why|%s|bad|%llu",
           (unsigned long long)otaOwnBuild(), run ? run->label : "-", int(st), (unsigned long long)b, (unsigned long)size,
           PHASE_NAMES[p], (unsigned long)done, (unsigned long)all, needApp, needAssets, w, (unsigned long long)badBuild);
  const size_t used = strlen(out);
  snprintf(out + used, n > used ? n - used : 0, "|version|%s|percent|%u|installed_at|%lu|sent|%lu|up_fail|%lu|pieces|%lu"
           "|write_ms|%lu|write_max_us|%lu|gap_max_ms|%lu|asked|%d|y|%lu|took_ms|%lu", APP_VERSION, unsigned(progress), (unsigned long)installedAt,
           (unsigned long)dbgSent, (unsigned long)dbgUpFail, (unsigned long)dbgPieces, (unsigned long)dbgWriteMs,
           (unsigned long)dbgWriteUsMax, (unsigned long)dbgGapMsMax, askedCount,
           (unsigned long)dbgY, (unsigned long)dbgTookMs);
}
