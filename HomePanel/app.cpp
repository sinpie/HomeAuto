#include <Arduino.h>
#include <algorithm>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_system.h"
#include <Preferences.h>
#include <sys/time.h>
#include <SD_MMC.h>
#include "ota.h"
#include "board_config.h"
#include "panel.h"
#include "gfx.h"
#include "wallpad_link.h"
#include "weather.h"
#include "astro.h"
#include "geo_map.h"
#include "sound.h"
#include "clip.h"
#include "energy.h"

// Wall panel UI: boiler, management office call, elevator call, one-way door calls.
// Boiler state is read directly from the wallpad RS485 bus via the EW11 (read-only).
// Elevator / office / door calls still come from the USB bridge (tools/ha_bridge.py).
// Unknown values are shown as unknown; no command is assumed to succeed.

// The loop task draws every page: PERF showed 2.1 KB of the default 8 KB left. (File scope: the core calls it.)
SET_LOOP_TASK_STACK_SIZE(16 * 1024);
namespace {
uint16_t* frame;
uint16_t* background;  // PSRAM copy of BG_IMAGE (faster than reading flash every frame)


constexpr uint32_t REPLY_TIMEOUT_MS = 6000, NOTICE_MS = 4000, RING_SHOW_MS = 60000;
constexpr int DEMO_HOME_FLOOR = 12;

// CCTV_PAGE is a sidebar entry only: it opens the full-screen CCTV viewer (page never takes that value).
enum Page { HOME, WEATHER, BOILER, CONTROL, CALLS, ENERGY, CCTV_PAGE, SETTINGS, PAGE_COUNT };
const char* pageNames[] = {"홈", "날씨", "보일러", "제어", "방문 호출", "에너지", "CCTV", "설정"};
const IconId pageIcons[] = {ICON_HOME, ICON_CLOUD_SUN, ICON_FLAME, ICON_POWER, ICON_BELL, ICON_WX_BOLT, ICON_CCTV, ICON_GEAR};
// Visit log kinds: 0..2 the doors of RING|<n> (shown on the home card; LANcap's classes 1f / b1 are 1 / 2), 3 a lobby
// call whose place is not known (yet), 4/5 car alerts from LANcap (CAR|in / CAR|?: logged only, no popup), 6/7 calls
// LANcap classes as the management office / any other video call (HIST|V, REC|L class field).
enum { DOOR_HOME, DOOR_LOBBY, DOOR_PARKING, DOOR_LOBBY_OTHER, LOG_CAR_IN, LOG_CAR, DOOR_OFFICE, DOOR_CALL_OTHER, LOG_KINDS };
const char* doorNames[LOG_KINDS] = {"현관", "1층 현관", "지하주차장", "공동현관", "차량 입차", "차량 알림", "관리소", "기타 영상통화"};
const IconId doorIcons[LOG_KINDS] = {ICON_DOOR, ICON_BUILDING, ICON_PARKING, ICON_BUILDING, ICON_PARKING, ICON_PARKING,
                                     ICON_HEADSET, ICON_HEADSET};
const char* WEEKDAYS[7] = {"일", "월", "화", "수", "목", "금", "토"};

struct Elevator { int floor=0, dir=0, callDir=0; bool calling=false, pending=false;   // callDir: direction of the call pressed (1 up, -1 down)
                  uint32_t requestedAt=0, arrivedAt=0, failedAt=0, busCallAt=0;
                  bool snapshot=false; uint32_t floorAt=0; uint64_t changedAt=0; } elev;   // snapshot: floor seen by LANcap at floorAt; changedAt: when floor/direction last changed
constexpr uint32_t SNAPSHOT_FRESH_MS = 30000;
bool elevStale() { return elev.snapshot && millis() - elev.floorAt > SNAPSHOT_FRESH_MS; }
// Heating rooms = wallpad heating groups 1..ROOM_COUNT (confirmed on this home's bus:
// group 1 living room by a set-temperature sweep; groups 2-4 named by the owner).
constexpr int ROOM_COUNT = 4;
const char* roomNames[ROOM_COUNT] = {"거실", "안방", "컴퓨터방", "아이방"};
constexpr uint32_t ZONE_STALE_MS = 15000;
struct RoomView { bool known, on; int set, current; };
RoomView rooms[ROOM_COUNT];
WallpadSnapshot wallpad = {};
WeatherData weather = {};          // copy of the latest forecast (weather.cpp)
// Location for the sky (sun, moon, planets, eclipses) and the place label: owned by the weather
// task (saved, configured or IP), known before and without a forecast.
float skyLat = 0, skyLon = 0;
char skyPlace[48] = "";
bool skyReady() { return clockReady() && (skyLat != 0 || skyLon != 0); }
uint32_t weatherSignature = 0;
RoomView* demoRoomsPtr = nullptr;  // demo-mode rooms (editable by the demo controls)
uint32_t roomSignature = 0, lastWallpadPoll = 0;
bool wallpadLive();
const char* wallpadStatusText();
const WallpadSnapshot& devices();
bool inside(int x,int y,int bx,int by,int w,int h);
int navPages(int* out);
void playerClose();
bool controlVisible();
bool energyVisible();
bool cctvVisible();
void cctvClose();
bool cctvViewerOpen();   // the CCTV viewer covers the screen (no thumbnails for the rows under it)
bool energyHomeText(char* out, size_t n);
bool homeEnergyLine = false;   // the home page's bottom line is the energy line (a tap opens the summary)
uint32_t deviceSignature();
struct Office { bool calling=false, pending=false; uint32_t requestedAt=0, startedAt=0, failedAt=0; } office;
// The visit log (calls page, home card), newest first: lobby calls, the bus's door bells, car entries. One list for every
// source (user 2026-12-11: where a recording is kept does not matter to the user): what this panel saw, LANcap's
// history (HIST), LANcap's recordings (REC) and this panel's own recordings on the SD card. The same call from several
// sources is one entry: LANcap's call id, else a lobby entry of the same station within 90 s.
// at: on nowMs()'s time base (ms since boot); an entry from before the boot holds a negative value (compare as int64_t).
struct Ring {
  uint8_t door; uint64_t at; char note[40];
  uint64_t clip;          // this panel's recording on the SD card (its epoch ms, 0: none); clipHas: 1 video, 2 photo
  uint32_t call;          // LANcap's call id (epoch s it rang = HIST|V epoch = the recording's id), 0: not known
  uint32_t rec;           // LANcap's recording of it (0: none)
  uint16_t recSec; uint8_t recFlags, clipHas;
  char station[12];
  bool recOnly;           // made only from LANcap's recording list (no call seen, no HIST|V): goes when it is deleted
};
enum : uint8_t { RF_VIDEO = 1, RF_CALLER = 2, RF_HOME = 4, RF_PAD = 8, RF_WALLPAD = 16, RF_OPEN = 32, RF_RUN = 64 };
//   // UTF-8 (Hangul 3 bytes), longest "다른 기기에서 문 열림" = 30. e.g. "1234 · 18:32", "월패드에서 받음"
constexpr int RING_MAX = 100;
Ring* rings = nullptr;           // RING_MAX entries in PSRAM (setup)
int ringCount = 0, activeRing = -1;
uint32_t logSerial = 0;          // bumped on every change of the log (the calls page redraws)
uint64_t lastLogAt = 0;          // the time of the newest entry addLog() made
// LANcap's recordings (WALLPAD_PROXY.md 7.5) as its REC lines say.
struct RecLink {
  char state = 0;                // REC|S: 'o' ok (LANcap records the calls), 'f' off, 'e' err; 0: not said on this link
  uint16_t count = 0; uint32_t usedMb = 0, totalMb = 0;
  bool asking = false, more = true;   // a REC|LIST is out / older ones not listed yet
  uint32_t oldest = 0;           // the oldest recording listed (the next page starts before it)
  int pages = 0;
  uint32_t delAsked = 0;         // our REC|DEL waiting for its REC|D
} recl;
bool histWanted = false;         // ask HIST once this LANcap session is up and the clock is set
uint32_t histNewest = 0;         // the newest HIST epoch known (the next HIST asks only for the ones after it)
// The player (one recording at a time, full screen): LANcap's over the video link, or this panel's from the SD card.
struct Player {
  bool open = false, lancap = false, paused = false, confirmDel = false;
  uint32_t rec = 0; uint64_t clip = 0; uint8_t clipHas = 0;
  uint64_t at = 0; uint8_t door = 0, flags = 0; uint16_t sec = 0; char note[40] = "";
  uint32_t pausedMs = 0, viewSeq = 0, sig = 0;
} pl;
bool activeFromLancap = false;   // the popup is a LANcap lobby call: it closes when the call is answered elsewhere or ends
bool activeRingLancap = false;   // the popup came from LANcap's RING|n (its DOOR|ring follows)
uint32_t totalRings = 0, seenRings = 0;   // all calls ever / calls the calls page has shown
uint64_t activeRingAt = 0, lastRingAt[3] = {};

int page = HOME, brightness = 80;
// Settings kept on the panel (NVS "panel"; the settings tab changes them).
struct PanelConfig {
  uint8_t dimPercent = 10;       // idle screen brightness
  uint8_t dimStep = 1;           // index of DIM_STEPS: idle time until the screen dims
  uint8_t offStep = 1;           // index of OFF_STEPS: until the backlight goes off (0: it stays dimmed)
  uint8_t tune = 0, ringVolume = 100;
  bool homeOnIdle = false, ringOn = true, record = true;
  uint16_t goal[4] = {0, 0, 0, 0};   // month goals: electricity kWh, gas / water / hot water m3 (0: none)
} cfg;
constexpr uint32_t DIM_STEPS[] = {30, 60, 120, 300, 600, 1800};   // seconds
constexpr uint32_t OFF_STEPS[] = {0, 300, 600, 1800, 3600};
void cfgLoad() {
  Preferences p;
  if(!p.begin("panel", true)) return;
  brightness = std::min(100, std::max(10, int(p.getUChar("bright", 80))));
  cfg.dimPercent = uint8_t(std::min(50, std::max(5, int(p.getUChar("dimp", 10)))));
  cfg.dimStep = uint8_t(std::min(int(sizeof(DIM_STEPS) / sizeof(DIM_STEPS[0])) - 1, int(p.getUChar("dims", 1))));
  cfg.offStep = uint8_t(std::min(int(sizeof(OFF_STEPS) / sizeof(OFF_STEPS[0])) - 1, int(p.getUChar("offs", 1))));
  cfg.tune = uint8_t(std::min(SOUND_TUNES - 1, int(p.getUChar("tune", 0))));
  cfg.ringVolume = uint8_t(std::min(100, std::max(10, int(p.getUChar("rvol", 100)))));
  cfg.homeOnIdle = p.getBool("homei", false); cfg.ringOn = p.getBool("ring", true); cfg.record = p.getBool("rec", true);
  static const char* const GOAL_KEYS[4] = {"goal0", "goal1", "goal2", "goal3"};
  for(int k = 0; k < 4; ++k) cfg.goal[k] = uint16_t(std::min(2000, int(p.getUShort(GOAL_KEYS[k], 0))));
  p.end();
}
void cfgSave() {
  Preferences p;
  if(!p.begin("panel", false)) return;
  p.putUChar("dimp", cfg.dimPercent); p.putUChar("dims", cfg.dimStep); p.putUChar("offs", cfg.offStep);
  p.putUChar("tune", cfg.tune); p.putUChar("rvol", cfg.ringVolume);
  p.putBool("homei", cfg.homeOnIdle); p.putBool("ring", cfg.ringOn); p.putBool("rec", cfg.record);
  static const char* const GOAL_KEYS[4] = {"goal0", "goal1", "goal2", "goal3"};
  for(int k = 0; k < 4; ++k) p.putUShort(GOAL_KEYS[k], cfg.goal[k]);
  p.end();
}
bool idleHomePending = false;   // the screen dimmed with "home when idle" on: the loop goes to the home page
bool soundPreviewPending = false;   // a ringtone was chosen: one cycle of it once it is made
// Idle screen (power): no touch for DIM_STEPS[cfg.dimStep] -> dimmed, for OFF_STEPS[cfg.offStep] -> backlight off. A touch on a dimmed or
// dark screen only wakes it (no button is pressed by it); a visitor call wakes it and keeps it awake while it shows.
enum ScreenPower : uint8_t { SCREEN_AWAKE, SCREEN_DIM, SCREEN_OFF };
ScreenPower screenPower = SCREEN_AWAKE;
uint32_t lastActivity = 0;
bool backlightPending = false;   // woken from dark: the backlight comes on after the next render
// A touch or a call: the screen at its brightness again. true: it was dimmed or dark (the touch only woke it).
extern bool dirty;
bool screenWake() {
  lastActivity = millis();
  if(screenPower == SCREEN_AWAKE) return false;
  const bool wasDark = screenPower == SCREEN_OFF;
  screenPower = SCREEN_AWAKE;
  // Dark: nothing was drawn meanwhile (render() skips), so the light comes on after the next render (render() does
  // it), not over the old picture (an old time) for a frame.
  idleHomePending = false;
  if(wasDark) { dirty = true; backlightPending = true; }
  else panelBrightness(activeRing >= 0 ? 100 : brightness);
  return true;
}
void screenIdle() {
  if(activeRing >= 0) { lastActivity = millis(); return; }   // a call's popup stays lit
  const uint32_t idle = millis() - lastActivity;
  const uint32_t dimMs = DIM_STEPS[cfg.dimStep] * 1000, offMs = OFF_STEPS[cfg.offStep] * 1000;
  if(offMs && idle >= std::max(offMs, dimMs) && screenPower != SCREEN_OFF) {
    if(screenPower == SCREEN_AWAKE) idleHomePending = cfg.homeOnIdle;   // straight to dark (off no later than dim)
    screenPower = SCREEN_OFF; panelBrightness(0);
  }
  else if(idle >= dimMs && screenPower == SCREEN_AWAKE) {
    screenPower = SCREEN_DIM; panelBrightness(std::min(brightness, int(cfg.dimPercent)));
    idleHomePending = cfg.homeOnIdle;
  }
}
bool gasConfirm = false;           // "close the gas valve?" popup
uint32_t demoGasDoneAt = 0;
bool demo = false, bridge = false, touchOk = false, dirty = true;
bool pickerTouchReset = false;   // ignore the current touch in the map picker until release
uint32_t perfSection[6];   // debug (PERF): last render background, chrome, page, overlays, present, sun & moon card
uint32_t lastBridge = 0, lastPress = 0, lastDemoTick = 0, shownMinute = 0;
int flashX, flashY, flashW, flashH, flashR; uint32_t flashUntil = 0;
String incoming;

// ---------- state helpers ----------
bool lancapLive = false; uint32_t lastLancap = 0;   // LANcap pings every 10 s
char wallpadAddr[16] = "";                           // the wallpad's IP on the apartment network (from LANcap)
int lancapRssi = 0;                                   // LANcap's own Wi-Fi signal in dBm (WIFI|..), 0 = not known
bool usbBridge() { return bridge && millis()-lastBridge < 8000; }   // the only source that can send calls
bool online() { return usbBridge() || (lancapLive && millis()-lastLancap < 30000); }

// ---------- shared settings (LANcap SET lines; protocol: lancap-events top comment) ----------
// Settings that are not this panel's own (brightness is) are shared by all panels through LANcap: a change made here
// goes out as SET|key|value, LANcap keeps the newest one and passes it to the other panels (and to a panel when it
// connects). A value received is applied here and never sent back. Shared now: the weather location (loc: lat|lon;
// each panel looks the place name up itself). A change made without a LANcap link is kept and sent when it comes up
// (LANcap does not undo it with its older stored value: it skips keys a panel sends in its first 2 s).
// lancapSend only queues the line: it can still be dropped if the link breaks before it is written, or sit in a dead
// link's buffer. So a share stays in pendingShare until LANcap sends a line more than SHARE_SETTLE_MS after it was
// queued on the same link (it pings every 10 s); if the link drops first, it is sent again on the next link (LANcap
// passes an unchanged value on to no one, so a repeat costs nothing).
char pendingShare[64] = "";   // not confirmed sent yet
uint32_t shareQueuedAt = 0, shareLink = 0;   // when it was queued, and on which link (peer | 1), 0 = not queued
constexpr uint32_t SHARE_SETTLE_MS = 1000;
uint32_t lancapLinkSig() { const LancapStatus s = lancapStatus(); return s.connected ? (s.sessions << 1 | 1u) : 0; }
void shareTry() {   // queue the pending share on the current link
  if(!*pendingShare) return;
  const uint32_t link = lancapLinkSig();
  if(link && lancapSend(pendingShare)) { shareQueuedAt = millis(); shareLink = link; }
  else shareLink = 0;
}
void shareSetting(const char* key, const char* value) {
  snprintf(pendingShare, sizeof(pendingShare), "SET|%s|%s", key, value);
  shareTry();
}
void shareLocation(float la, float lo) {
  char v[40];
  snprintf(v, sizeof(v), "%.5f|%.5f", la, lo);
  shareSetting("loc", v);
}
// The month goals are the household's (shared): SET|egoal|<kWh>|<gas>|<water>|<hot water>|<heating>, 0 = none; this
// panel has no heating goal and sends 0 for it.
void shareGoals() {
  char v[48];
  snprintf(v, sizeof(v), "%u|%u|%u|%u|0", unsigned(cfg.goal[0]), unsigned(cfg.goal[1]), unsigned(cfg.goal[2]), unsigned(cfg.goal[3]));
  shareSetting("egoal", v);
}
void applySetting(const char* l) {
  double la, lo; char extra;
  unsigned long g[5];
  if(sscanf(l, "SET|egoal|%lu|%lu|%lu|%lu|%lu%c", &g[0], &g[1], &g[2], &g[3], &g[4], &extra) == 5) {
    if(!strncmp(pendingShare, "SET|egoal|", 10)) { pendingShare[0] = 0; shareLink = 0; }   // a newer value came
    bool changed = false;
    for(int k = 0; k < 4; ++k) {
      const uint16_t v = uint16_t(std::min(k == 0 ? 2000UL : 200UL, g[k]));
      if(cfg.goal[k] != v) { cfg.goal[k] = v; changed = true; }
    }
    if(changed) { cfgSave(); dirty = true; }
    return;
  }
  if(sscanf(l, "SET|loc|%lf|%lf%c", &la, &lo, &extra) != 2 || !(la >= -90 && la <= 90 && lo >= -180 && lo <= 180)) return;
  float cla, clo; char name[8];
  weatherLocation(cla, clo, name, sizeof(name));
  if(fabs(cla - la) < 1e-4 && fabs(clo - lo) < 1e-4) return;   // already here: nothing to do (weather is not fetched again)
  if(!strncmp(pendingShare, "SET|loc|", 8)) { pendingShare[0] = 0; shareLink = 0; }   // a newer value came from another panel
  weatherSetLocation(float(la), float(lo));   // saved like a pick, but not shared again
  dirty = true;
}
uint64_t nowMs() { return uint64_t(esp_timer_get_time() / 1000); }
int64_t epochNowMs() { struct timeval tv; gettimeofday(&tv, nullptr); return int64_t(tv.tv_sec) * 1000 + tv.tv_usec / 1000; }
uint64_t atOfEpochMs(int64_t e) { return uint64_t(int64_t(nowMs()) - (epochNowMs() - e)); }   // nowMs()'s time base
int64_t epochMsOfAt(uint64_t at) { return epochNowMs() - int64_t(nowMs() - at); }
bool recent(uint32_t at, uint32_t span) { return at && millis()-at < span; }
bool recentCall(uint64_t at, uint64_t span) { return at && nowMs()-at < span; }
uint32_t minuteStamp() { return clockReady() ? uint32_t(time(nullptr) / 60) : millis() / 60000; }
char noticeText[96] = ""; uint32_t noticeAt = 0, noticeMs = 3000;
void notice(const char* text, uint32_t ms = 3000) { snprintf(noticeText, sizeof(noticeText), "%s", text); noticeAt = millis(); noticeMs = ms; }
void commandBusy() { notice("월패드 명령을 보낼 수 없습니다 · 연결 끊김 또는 대기 명령이 많음"); }
void flash(int x,int y,int w,int h,int r=18) { flashX=x; flashY=y; flashW=w; flashH=h; flashR=r; flashUntil=millis()+160; }
void formatFloor(char* out,size_t n,int floor) {
  if(floor==0) snprintf(out, n, "--");
  else if(floor<0) snprintf(out, n, "B%d", -floor);
  else snprintf(out, n, "%d", floor);
}
void formatAgo(char* out,size_t n,uint64_t at) {
  if(!at) { snprintf(out, n, "기록 없음"); return; }
  const int64_t ago = int64_t(nowMs() - at);
  const uint64_t s = ago < 0 ? 0 : uint64_t(ago) / 1000;
  if(s<60) snprintf(out, n, "방금");
  else if(s<3600) snprintf(out, n, "%lu분 전", (unsigned long)(s/60));
  else if(s<86400 || !clockReady()) snprintf(out, n, "%lu시간 전", (unsigned long)(s/3600));
  else {   // a day or more (also an entry from LANcap's history): the date
    const time_t t = time_t(epochMsOfAt(at) / 1000);
    struct tm lt; localtime_r(&t, &lt);
    snprintf(out, n, "%d월 %d일", lt.tm_mon + 1, lt.tm_mday);
  }
}
void clearLiveState() { elev = Elevator(); office = Office(); }
void refreshRooms();
void setDemo(bool on) {
  // the call history while in demo is the demo's own: restored afterwards
  static Ring* savedRings = nullptr; static int savedCount = 0;   // PSRAM, the first time
  static uint64_t savedLast[3];
  static uint32_t savedTotal = 0, savedSeen = 0;
  if(on && !demo) {
    if(!savedRings) savedRings = static_cast<Ring*>(heap_caps_calloc(RING_MAX, sizeof(Ring), MALLOC_CAP_SPIRAM));
    if(savedRings) memcpy(savedRings, rings, sizeof(Ring) * RING_MAX);
    savedCount = savedRings ? ringCount : 0; memcpy(savedLast, lastRingAt, sizeof(lastRingAt));
    savedTotal = totalRings; savedSeen = seenRings;
  } else if(!on && demo) {
    if(savedRings) memcpy(rings, savedRings, sizeof(Ring) * RING_MAX);
    ringCount = savedCount; memcpy(lastRingAt, savedLast, sizeof(lastRingAt));
    totalRings = savedTotal; seenRings = savedSeen; activeRing = -1;
  }
  demo = on; bridge = lancapLive = false; clearLiveState();
  if(demo) elev.floor = 1;
  elev.snapshot = false;
  refreshRooms();
  Serial.println("SYNC");
  dirty = true;
}
bool lobbyKind(int k) { return k == DOOR_LOBBY || k == DOOR_PARKING || k == DOOR_LOBBY_OTHER || k == DOOR_OFFICE || k == DOOR_CALL_OTHER; }
int kindOfClass(const char* c, int fallback) {   // LANcap's class field (HIST|V, REC|L/N)
  if(!strcmp(c, "1f")) return DOOR_LOBBY;
  if(!strcmp(c, "b1")) return DOOR_PARKING;
  if(!strcmp(c, "office")) return DOOR_OFFICE;
  if(!strcmp(c, "other")) return DOOR_CALL_OTHER;
  return fallback;
}
// A new entry at its place by time (newest first). Full: the oldest goes, and one older than all is not kept (nullptr).
// Pointers into rings[] are good only until the next insert.
Ring* logInsert(int kind, uint64_t at) {
  int i = 0;
  while(i < ringCount && int64_t(rings[i].at) >= int64_t(at)) ++i;
  if(i >= RING_MAX) return nullptr;
  const int keep = std::min(ringCount, RING_MAX - 1);
  if(keep > i) std::move_backward(rings + i, rings + keep, rings + keep + 1);
  rings[i] = Ring{};
  rings[i].door = uint8_t(kind); rings[i].at = at;
  ringCount = std::min(ringCount + 1, RING_MAX);
  ++logSerial; dirty = true;
  return &rings[i];
}
// New visit log entry, now; the calls page marks it unseen.
void addLog(int kind, const char* note = "") {
  lastLogAt = nowMs();
  if(Ring* r = logInsert(kind, lastLogAt)) snprintf(r->note, sizeof(r->note), "%s", note);
  ++totalRings;
  dirty = true;
}
// Stage 2 (user 2026-12-08, no voice on the P4): this panel can take a LANcap lobby call (ANSWER|<station>), open the
// door (OPEN) and hang up (HANGUP). Results only from LANcap's RES|ANSWER|.. / RES|OPEN|.. lines; RES|OPEN|SENT means
// the door station's TCP took OPEN (whether the door opened is not known). 10 s after the last SENT the panel hangs up
// (user decision: ending the call after opening is the pad's job, not LANcap's).
enum DoorTalk : uint8_t { TALK_NONE, TALK_ANSWERING, TALK_ON };
DoorTalk doorTalk = TALK_NONE;
uint32_t doorTalkAt = 0;     // millis() of ANSWER (no result within DOOR_ANSWER_WAIT_MS: give up and hang up)
uint32_t doorOpenAt = 0;     // millis() of the OPEN waiting for its result (0 = none)
uint32_t doorHangupAt = 0;   // millis() of the last RES|OPEN|SENT (0 = none): HANGUP DOOR_HANGUP_MS later
char doorStatus[96] = "";    // the popup's status line: the last refusal or problem (Hangul is 3 bytes a character)
uint32_t doorLinkLostAt = 0; // millis() the LANcap link went away during the call (0 = link fine)
constexpr uint32_t DOOR_HANGUP_MS = 10000, DOOR_ANSWER_WAIT_MS = 30000, DOOR_OPEN_WAIT_MS = 6000, DOOR_RELINK_MS = 10000;
void doorTalkReset() { doorTalk = TALK_NONE; doorOpenAt = doorHangupAt = doorLinkLostAt = 0; doorStatus[0] = 0; }
uint32_t doorHangupLeftMs() {   // until the auto hang-up (0 = due); signed: doorHangupAt may be 1 ms ahead (| 1)
  const int32_t gone = int32_t(millis() - doorHangupAt);
  return gone <= 0 ? DOOR_HANGUP_MS : gone >= int32_t(DOOR_HANGUP_MS) ? 0 : DOOR_HANGUP_MS - uint32_t(gone);
}

uint32_t soundTestAt = 0;   // SOUND TEST: one ring

void addRing(int door) {   // a door call: logged, popup, screen woken
  addLog(door);
  playerClose();   // a call comes first (LANcap ends a playback for it; the call's video needs core 0)
  cctvClose();     // the same for the CCTV (LANcap stops it with Qcall)
  if(doorTalk != TALK_NONE) return;   // this panel is in a lobby call: logged only, the call's screen stays
  const uint64_t now = lastLogAt;
  if(door < 3) lastRingAt[door] = now;
  if(activeFromLancap) videoStop();   // the lobby call's popup is replaced by this one
  activeRing = door; activeRingAt = now; activeFromLancap = false; activeRingLancap = false;
  pickerTouchReset = true;
  screenPower = SCREEN_AWAKE; lastActivity = millis();
  panelBrightness(100);  // Wake the screen for a visitor call.
}
void dismissRing() {
  if(activeFromLancap) videoStop();
  doorTalkReset();
  activeRing = -1; activeFromLancap = false; panelBrightness(brightness); dirty = true; pickerTouchReset = true;
  screenPower = SCREEN_AWAKE; lastActivity = millis();   // the idle time counts from the call's end
}

// LANcap lobby door calls: DOOR|ring|<station>, DOOR|talk|<station>|<by>,
// DOOR|open|<station>|<by>, DOOR|end|<station>. A station LANcap knows also sends RING|<n> just before DOOR|ring:
// that popup is this call. Only the device that answers keeps the call, so the popup closes when it is answered
// elsewhere or ends; the log entry notes what happened.
char doorStation[12] = "";   // station of the LANcap door call in progress
uint32_t lancapSessionAt = 0;   // millis() of the LANcap session's start (its repeated DOOR|ring comes right after)
uint64_t doorCallAt = 0;     // its log entry (by time: newer entries may come in during the call)
Ring* doorCallEntry() {
  for(int i = 0; i < ringCount; ++i)
    if(rings[i].at == doorCallAt && (lobbyKind(rings[i].door) || rings[i].door == DOOR_HOME)) return &rings[i];
  return nullptr;
}
void lancapDoor(const char* s) {
  // DOOR|idle (proposed to LANcap for a (re)connect: no lobby call now): a LANcap call's popup left from before a
  // LANcap restart or a long link drop closes; nothing else happens. Older LANcap never sends it.
  if(!strcmp(s, "idle")) {
    doorStation[0] = 0;
    if(activeFromLancap && activeRing >= 0) dismissRing();
    return;
  }
  // DOOR|ring|<station>|<id>, DOOR|talk|<station>|<by>|<id>, ... (the id: WALLPAD_PROXY.md 7.5; older LANcap: none)
  char what[8] = "", st[12] = "", by[12] = "", last[16] = "";
  const int nf = sscanf(s, "%7[^|]|%11[^|]|%11[^|]|%15[^|]", what, st, by, last);
  if(nf < 2) return;
  auto digits = [](const char* d) { if(!*d) return false; for(; *d; ++d) if(*d < '0' || *d > '9') return false; return true; };
  uint32_t callId = 0;
  if(nf >= 4 && digits(last)) callId = uint32_t(strtoul(last, nullptr, 10));
  else if(nf == 3 && !strcmp(what, "ring") && digits(by)) { callId = uint32_t(strtoul(by, nullptr, 10)); by[0] = 0; }
  if(!strcmp(what, "ring")) {
    if(doorTalk != TALK_NONE) return;   // in a call here (LANcap leaves a second call to the wallpad anyway)
    // LANcap repeats the ringing call once after a (re)connect: the popup still shown is that call. Keep its log
    // entry and recording; only bring the camera back if the link drop took it.
    // (The video link is its own connection and retries by itself; restarting it would end the recording.)
    if(activeRing >= 0 && activeFromLancap && !strcmp(st, doorStation)) { if(!videoStatus().on) videoStart(); return; }
    // The same call after its popup was closed here (닫기, 60 s): it stays closed. LANcap ends an unanswered call
    // after 3 minutes (DOOR|end clears doorStation), so an entry older than that is another call.
    if(activeRing < 0 && *doorStation && !strcmp(st, doorStation) && doorCallEntry() && nowMs() - doorCallAt < 200000 &&
       millis() - lancapSessionAt < 10000) return;   // (a lost DOOR|end must not hide a new call for minutes)
    snprintf(doorStation, sizeof(doorStation), "%s", st);
    // The popup of the RING|n LANcap sent just before (or the bus's common-door bell) is this call; any other
    // popup (home door, ...) is a different visitor, so this one gets its own entry.
    const bool same = activeRing >= 0 && nowMs() - activeRingAt < 3000 && (activeRingLancap || activeRing == DOOR_LOBBY);
    if(!same) addRing(DOOR_LOBBY_OTHER);   // no RING index for it
    activeFromLancap = true; doorCallAt = activeRingAt;
    if(Ring* r = doorCallEntry()) { r->call = callId; snprintf(r->station, sizeof(r->station), "%s", st); ++logSerial; }
    videoStart();   // the door station's camera, while it rings
    // Its first 30 s go to the SD card (clip.cpp; the file name is the time it rang) only when LANcap does not record
    // the call itself (no REC|S|ok on this link when it rings; user decision 2026-12-11).
    if(clockReady() && cfg.record && recl.state != 'o') {
      struct timeval tv; gettimeofday(&tv, nullptr);
      const uint64_t id = uint64_t(tv.tv_sec) * 1000 + uint64_t(tv.tv_usec / 1000);
      clipArm(id);
      if(Ring* r = doorCallEntry()) r->clip = id;   // the calls page plays it from this entry
    }
    return;
  }
  if(strcmp(st, doorStation)) return;   // not the call shown
  Ring* entry = doorCallEntry();
  const bool wallpad = !strcmp(by, "wallpad");
  if(!strcmp(what, "talk") || !strcmp(what, "open")) {
    // Our own call goes on: DOOR|talk/open is for the other panels, and one repeated after a reconnect is not news
    // (RES|ANSWER|LOST would end it here).
    if(doorTalk == TALK_ON) return;
    if(entry) snprintf(entry->note, sizeof(entry->note), "%s에서 %s", wallpad ? "월패드" : "다른 기기",
                       what[0] == 't' ? "받음" : "문 열림");
  } else if(!strcmp(what, "end")) {
    if(entry && !entry->note[0]) snprintf(entry->note, sizeof(entry->note), "받지 않음");
    doorStation[0] = 0;
  } else return;
  if(activeFromLancap && activeRing >= 0) dismissRing();
  dirty = true;
}
// This panel's call ends (the user, the 10 s after opening, or no answer): HANGUP, then the popup closes at once
// (LANcap's DOOR|end follows; it also ends the call by itself if this panel's link is gone for 5 s).
void doorHangup() {
  if(!lancapSend("HANGUP")) notice("LANcap 연결이 없어 끊기를 보내지 못했습니다");
  dismissRing();
}
const char* doorReason(const char* why) {   // RES|..|FAIL / DENY reasons people can act on; others as LANcap names them
  if(!strcmp(why, "off")) return "LANcap 통화 중계가 꺼져 있음";
  if(!strcmp(why, "novideo")) return "영상 연결 없음";
  if(!strcmp(why, "notlearned") || !strcmp(why, "format")) return "아직 받는 방법을 배우지 못함";
  if(!strcmp(why, "busy")) return "월패드가 보내는 중, 다시 눌러 주세요";
  if(!strcmp(why, "timeout")) return "공동현관 응답 없음";
  if(!strcmp(why, "nocall") || !strcmp(why, "over") || !strcmp(why, "gone")) return "통화가 이미 끝남";
  if(!strcmp(why, "station")) return "이 현관은 문 열기 불가";
  return why;
}
// RES|ANSWER|OK, RES|ANSWER|LOST|<wallpad|panel>, RES|ANSWER|FAIL|<reason>, RES|OPEN|SENT, RES|OPEN|DENY|<reason>
void lancapRes(const char* s) {
  if(activeRing < 0 || !activeFromLancap || doorTalk == TALK_NONE) return;   // not for a call this panel is taking
  char what[8] = "", res[8] = "", why[16] = "";
  if(sscanf(s, "%7[^|]|%7[^|]|%15s", what, res, why) < 2) return;
  Ring* entry = doorCallEntry();
  if(!strcmp(what, "ANSWER")) {
    if(!strcmp(res, "OK")) {   // also again after this panel's link came back during the call
      if(doorTalk == TALK_ANSWERING) {
        doorTalk = TALK_ON; doorStatus[0] = 0;
        if(entry) snprintf(entry->note, sizeof(entry->note), "이 패널에서 받음");
      } else if(doorLinkLostAt) { doorLinkLostAt = 0; doorStatus[0] = 0; }   // the call survived the reconnect
    } else if(doorTalk == TALK_ANSWERING) {
      doorTalk = TALK_NONE;
      if(!strcmp(res, "LOST")) snprintf(doorStatus, sizeof(doorStatus), "%s에서 먼저 받았습니다",
                                        strcmp(why, "wallpad") ? "다른 패널" : "월패드");
      else snprintf(doorStatus, sizeof(doorStatus), "받을 수 없음: %s", doorReason(why));
      if(nowMs() - activeRingAt > RING_SHOW_MS - 5000) activeRingAt = nowMs() - (RING_SHOW_MS - 5000);   // 5 s more
    } else return;
  } else if(!strcmp(what, "OPEN") && doorTalk == TALK_ON) {
    doorOpenAt = 0;
    if(!strcmp(res, "SENT")) {   // the count starts again from the last SENT
      doorHangupAt = millis() | 1; doorStatus[0] = 0;
      if(entry) snprintf(entry->note, sizeof(entry->note), "이 패널에서 문 열기 보냄");
    } else if(!strcmp(why, "toosoon")) snprintf(doorStatus, sizeof(doorStatus), "3초 뒤 다시 눌러 주세요");
    else snprintf(doorStatus, sizeof(doorStatus), "문 열기 거절: %s", doorReason(why));
  } else return;
  dirty = true;
}
// LANcap car alerts: CAR|in|<hh:mm>|<4 digits> (entering) or CAR|?|.. (a kind not seen before). Logged only.
void lancapCar(const char* s) {
  char kind[4] = "", hm[6] = "", plate[6] = "", extra;
  if(sscanf(s, "%3[^|]|%5[^|]|%5[0-9]%c", kind, hm, plate, &extra) != 3 || strlen(plate) != 4 ||
     strlen(hm) != 5 || hm[2] != ':') return;
  char note[24]; snprintf(note, sizeof(note), "%s · %s", plate, hm);
  addLog(strcmp(kind, "in") ? LOG_CAR : LOG_CAR_IN, note);
}

// ELEVLAST|<epoch>|<floor>|<dir>: the elevator's last move LANcap saw (7.6; 0 = none since it started). The card shows
// the same floor and age on every panel; a fresher report of this panel's own (ELEV) wins.
void lancapElevLast(const char* s) {
  unsigned long e = 0; int fl = 0, dir = 0; char extra;
  if(sscanf(s, "%lu|%d|%d%c", &e, &fl, &dir, &extra) != 3 || !e || !fl || fl < -9 || fl > 199 || dir < -1 || dir > 1) return;
  if(!clockReady() || elev.pending || elev.calling) return;   // a call in progress shows its own state
  if(elev.snapshot && !elevStale() && elev.floor == fl && elev.dir == dir) return;
  const uint64_t at = atOfEpochMs(int64_t(e) * 1000);
  const int64_t age = std::max<int64_t>(0, int64_t(nowMs() - at));
  elev.floor = fl; elev.dir = dir; elev.changedAt = at; elev.snapshot = true;
  elev.floorAt = millis() - uint32_t(std::min<int64_t>(age, 3600000));
  dirty = true;
}

// ---------- LANcap's history and recordings in the visit log (WALLPAD_PROXY.md 7.2, 7.5, 7.6) ----------
int splitBar(char* s, char** f, int max) {   // "a|b||c" -> its fields in place (empty ones kept)
  int n = 0;
  while(n < max) { f[n++] = s; char* b = strchr(s, '|'); if(!b) break; *b = 0; s = b + 1; }
  return n;
}
// The lobby entry of this call: by LANcap's call id, else one of the same station (or one with none) within 90 s.
Ring* visitFor(uint32_t call, uint64_t at, const char* station) {
  if(call) for(int i = 0; i < ringCount; ++i) if(rings[i].call == call) return &rings[i];
  for(int i = 0; i < ringCount; ++i) {
    Ring& r = rings[i];
    if(!lobbyKind(r.door) || (call && r.call)) continue;
    const int64_t d = int64_t(r.at) - int64_t(at);
    if(d > 90000 || d < -90000) continue;
    if(*station && *r.station && strcmp(station, r.station)) continue;
    return &r;
  }
  return nullptr;
}
void visitNote(Ring& r, const char* result, const char* by) {   // HIST|V's result and who took it
  const char* who = !strcmp(by, "wallpad") ? "월패드에서 " : !strcmp(by, "panel") ? "패드에서 " : "";
  if(!strcmp(result, "miss")) snprintf(r.note, sizeof(r.note), "받지 않음");
  else if(!strcmp(result, "talk")) snprintf(r.note, sizeof(r.note), "%s받음", who);
  else if(!strcmp(result, "open")) snprintf(r.note, sizeof(r.note), "%s문 열림", who);
}
// HIST|V|<epoch>|<station>|<miss|talk|open>|<wallpad|panel|->|<caller|->[|<class>], HIST|C|<epoch>|<in|?>|<plate>,
// HIST|END|<n>. Entries LANcap kept while this panel was away (or before it started) join the log at their time.
void lancapHist(const char* line) {
  char b[64]; snprintf(b, sizeof(b), "%s", line);
  char* f[9]; const int n = splitBar(b, f, 9);
  if(!clockReady() || !strcmp(f[0], "END")) return;
  const uint32_t e = n >= 2 ? uint32_t(strtoul(f[1], nullptr, 10)) : 0;
  if(!e) return;   // LANcap's clock was not set then: no place in time
  histNewest = std::max(histNewest, e);
  const uint64_t at = atOfEpochMs(int64_t(e) * 1000);
  if(!strcmp(f[0], "V") && (n == 6 || n == 7)) {   // after "HIST|": V e station result by caller [class]
    const char* station = strcmp(f[2], "-") ? f[2] : "";
    const int kind = kindOfClass(n == 7 ? f[6] : "", DOOR_LOBBY_OTHER);
    Ring* r = visitFor(e, at, station);
    if(!r) { if(!(r = logInsert(kind, at))) return; }
    else if(lobbyKind(r->door) && kind != DOOR_LOBBY_OTHER) r->door = uint8_t(kind);
    r->call = e; r->recOnly = false;
    if(*station) snprintf(r->station, sizeof(r->station), "%s", station);
    // What this panel noted itself stays, unless the history knows more (answered after all, or the door opened).
    if(!r->note[0] || (strcmp(f[3], "miss") && !strcmp(r->note, "받지 않음")) || (!strcmp(f[3], "open") && !strstr(r->note, "문")))
      visitNote(*r, f[3], f[4]);
  } else if(!strcmp(f[0], "C") && n == 4) {
    const int kind = strcmp(f[2], "in") ? LOG_CAR : LOG_CAR_IN;
    for(int i = 0; i < ringCount; ++i) {   // the CAR line this panel got live is the same entry
      const int64_t d = int64_t(rings[i].at) - int64_t(at);
      if((rings[i].door == LOG_CAR_IN || rings[i].door == LOG_CAR) && d < 120000 && d > -120000 &&
         !strncmp(rings[i].note, f[3], strlen(f[3]))) return;
    }
    Ring* r = logInsert(kind, at);
    if(!r) return;
    const time_t t = time_t(e); struct tm lt; localtime_r(&t, &lt);
    snprintf(r->note, sizeof(r->note), "%.8s · %02d:%02d", f[3], lt.tm_hour, lt.tm_min);
  } else return;
  ++logSerial; dirty = true;
}
uint8_t recFlagsOf(const char* s) {
  uint8_t f = 0;
  for(; *s; ++s) f |= *s == 'v' ? RF_VIDEO : *s == 'a' ? RF_CALLER : *s == 'b' ? RF_HOME : *s == 'p' ? RF_PAD :
                     *s == 'w' ? RF_WALLPAD : *s == 'o' ? RF_OPEN : *s == 'r' ? RF_RUN : 0;
  return f;
}
// REC|L / REC|N: <id>|<s>|<station>|<kB>|<flags>[|<class>] -> the recording joins its call's entry (or makes one).
void recPut(char** f, int n) {
  const uint32_t id = uint32_t(strtoul(f[1], nullptr, 10));
  if(!id || !clockReady()) return;
  const uint8_t flags = recFlagsOf(f[5]);
  const char* station = strcmp(f[3], "-") ? f[3] : "";
  const uint64_t at = atOfEpochMs(int64_t(id) * 1000);
  const int kind = kindOfClass(n >= 7 ? f[6] : "", DOOR_LOBBY_OTHER);
  if(!recl.oldest || id < recl.oldest) recl.oldest = id;
  Ring* r = visitFor(id, at, station);
  if(!r) {
    if(!(r = logInsert(kind, at))) return;
    r->recOnly = true;
    const char* who = flags & RF_PAD ? "패드에서 " : flags & RF_WALLPAD ? "월패드에서 " : "";
    if(flags & RF_OPEN) snprintf(r->note, sizeof(r->note), "%s문 열림", who);
    else if(*who) snprintf(r->note, sizeof(r->note), "%s받음", who);
    else snprintf(r->note, sizeof(r->note), "받지 않음");
  } else if(lobbyKind(r->door) && kind != DOOR_LOBBY_OTHER) r->door = uint8_t(kind);
  r->rec = id; r->call = id; r->recFlags = flags;
  r->recSec = uint16_t(std::min(65535UL, strtoul(f[2], nullptr, 10)));
  if(*station) snprintf(r->station, sizeof(r->station), "%s", station);
  ++logSerial; dirty = true;
}
void recAskPage() {   // the next 10 recordings, older than the oldest listed (they need the clock to find their place)
  if(recl.asking || !recl.more || recl.state != 'o' || recl.pages >= 30 || !clockReady()) return;
  char l[40]; snprintf(l, sizeof(l), "REC|LIST|%lu|10", (unsigned long)recl.oldest);
  if(lancapSend(l)) { recl.asking = true; ++recl.pages; }
}
void thumbDrop(uint32_t id);
void lancapRec(const char* line) {
  char b[64]; snprintf(b, sizeof(b), "%s", line);
  char* f[9]; const int n = splitBar(b, f, 9);
  if(!strcmp(f[0], "S") && n == 5) {   // S|<ok|off|err>|<n>|<used MB>|<total MB>
    const char st = !strcmp(f[1], "ok") ? 'o' : !strcmp(f[1], "off") ? 'f' : !strcmp(f[1], "err") ? 'e' : 0;
    const bool was = recl.state == 'o';
    recl.state = st; recl.count = uint16_t(atoi(f[2]));
    recl.usedMb = uint32_t(strtoul(f[3], nullptr, 10)); recl.totalMb = uint32_t(strtoul(f[4], nullptr, 10));
    if(st == 'o' && !was) { recl.asking = false; recl.more = true; recl.oldest = 0; recl.pages = 0; recAskPage(); }
  } else if((!strcmp(f[0], "L") || !strcmp(f[0], "N")) && (n == 6 || n == 7)) {
    recPut(f, n);
  } else if(!strcmp(f[0], "LEND") && n == 3) {
    recl.asking = false; recl.more = atoi(f[2]) == 1;
    // more pages while they can still go into the log (a full log keeps nothing older than its oldest entry)
    const bool room = ringCount < RING_MAX || !recl.oldest ||
                      int64_t(atOfEpochMs(int64_t(recl.oldest) * 1000)) >= int64_t(rings[RING_MAX - 1].at);
    if(recl.more && room) recAskPage();
  } else if(!strcmp(f[0], "D") && n == 3) {   // D|<id>|<ok|fail>
    const uint32_t id = uint32_t(strtoul(f[1], nullptr, 10));
    if(!strcmp(f[2], "ok")) {
      for(int i = 0; i < ringCount; ++i) {
        if(rings[i].rec != id) continue;
        if(rings[i].recOnly && !rings[i].clip) {   // the recording was all there was of it: the entry goes too
          memmove(&rings[i], &rings[i + 1], sizeof(Ring) * (ringCount - i - 1));
          --ringCount; --i;
        } else { rings[i].rec = 0; rings[i].recSec = 0; rings[i].recFlags = 0; }
        ++logSerial; dirty = true;
      }
      thumbDrop(id);
      if(pl.open && pl.lancap && pl.rec == id) playerClose();
    } else if(recl.delAsked == id) notice("LANcap이 녹화를 지우지 못했습니다");
    if(recl.delAsked == id) recl.delAsked = 0;
  }
}
// This panel's own recordings on the SD card join the log too (at boot and whenever the card's list changes).
void attachClips() {
  for(int i = 0; i < ringCount; ++i) if(rings[i].clip) { rings[i].clip = 0; rings[i].clipHas = 0; }
  if(!clockReady()) return;
  ClipEntry e[8];
  for(int skip = 0; skip < 96; skip += 8) {
    const int n = clipList(e, 8, skip);
    for(int k = 0; k < n; ++k) {
      const uint64_t at = atOfEpochMs(int64_t(e[k].id));
      Ring* r = visitFor(0, at, "");
      if(!r && !(r = logInsert(DOOR_LOBBY_OTHER, at))) continue;
      r->clip = e[k].id;
      r->clipHas = uint8_t((e[k].videoBytes ? 1 : 0) | (e[k].photoBytes ? 2 : 0));
    }
    if(n < 8) break;
  }
  ++logSerial; dirty = true;
}

// ---------- commands (sent to bridge; state changes only on its reply) ----------
// dir: 1 = up call, -1 = down call. Through LANcap (encrypted command "CALL|U"/"CALL|D"; the state changes only
// on its answer: ELEV|..|1 = accepted, ELEVERR = refused or failed) or, if present, the USB bridge.
bool debugTouch = false;   // the touch being handled came from the serial TAP command (tests), not a finger
uint32_t elevDebugBlocked = 0;
void callElevator(int dir) {
  // A test touch never calls the real elevator (user 2026-12-12): the button flashes, nothing is sent.
  if(debugTouch && !demo) { ++elevDebugBlocked; Serial.println("ELEV|debug_tap|not_sent"); return; }
  if(demo) {
    elev.callDir = dir;
    if(elev.floor==DEMO_HOME_FLOOR) elev.arrivedAt = millis();
    else elev.calling = true;
  } else {
    if(!online()) { notice("엘리베이터에 연결되어 있지 않습니다"); return; }
    if(elev.calling || elev.pending) return;
    if(usbBridge()) {
      if(elev.floor==0) return;
      Serial.println("CMD|E|call");
    } else if(!lancapSend(dir > 0 ? "CALL|U" : "CALL|D")) {
      notice("LANcap에 연결되어 있지 않아 호출하지 못했습니다");
      return;
    }
    elev.callDir = dir;
    elev.pending = true; elev.requestedAt = millis();
  }
  dirty = true;
}
void callOffice() {
  if(demo) { office.calling = true; office.startedAt = millis(); }
  else {
    if(!usbBridge()) { if(online()) notice("관리실 호출은 USB 브리지로만 보냅니다 · LANcap은 수신만 함"); return; }
    if(office.calling || office.pending) return;
    Serial.println("CMD|O|call");
    office.pending = true; office.requestedAt = millis();
  }
  dirty = true;
}

// ---------- shared widgets ----------
int navStep(int count) { return count > 7 ? 54 : count > 6 ? 62 : 66; }   // 7 or 8 entries still end above the date (y 548)
void drawSidebar() {
  glass(12, 12, 184, 576, 26, 150);
  circle(46, 52, 22, ACCENT);
  iconCenter(ICON_HOME, S24, 46, 51, ON_ACCENT);
  text(80, 34, "우리집", TEXT, FONT_TITLE);
  int nav[PAGE_COUNT];
  const int count = navPages(nav);
  const int step = navStep(count);
  for(int k=0; k<count; ++k) {
    const int i = nav[k], y = 112 + k*step;
    const bool on = page==i;
    if(on) { shape(24, y, 160, 54, 16, WHITE, 30); shape(24, y+15, 4, 24, 2, ACCENT); }
    icon(pageIcons[i], S24, 42, y+15, on ? ACCENT : FAINT);
    text(78, y+(54-FONT_BODY.height)/2, pageNames[i], on ? TEXT : MUTED);
    if(i==CALLS && totalRings != seenRings && page!=CALLS) circle(168, y+27, 5, WARN);  // calls not seen yet
  }
  char up[40];
  const WallClock& c = devices().clock;
  struct tm now;
  if(localNow(now)) {
    snprintf(up, sizeof(up), "%d월 %d일 (%s)", now.tm_mon + 1, now.tm_mday, WEEKDAYS[now.tm_wday]);
  } else if(c.valid) {  // wallpad time (pushed to the entrance switch), advanced locally
    const uint32_t daySec = (uint32_t(c.hour)*3600 + c.minute*60 + c.second + (millis()-c.at)/1000) % 86400;
    snprintf(up, sizeof(up), "%u월 %u일 %02lu:%02lu", c.month, c.day, (unsigned long)(daySec/3600), (unsigned long)(daySec/60%60));
  } else {
    const unsigned long m = millis()/60000;
    if(m<60) snprintf(up, sizeof(up), "가동 %lu분", m); else snprintf(up, sizeof(up), "가동 %lu시간", m/60);
  }
  text(36, 548, up, FAINT, FONT_CAPTION);
}

void drawHeader() {
  text(224, 22, pageNames[page], TEXT, FONT_TITLE);
  // Which links are up: RS485 (EW11 bus) and/or LAN (LANcap); both = the whole wallpad.
  const bool rs = wallpadLive(), lan = lancapLive;
  const char* status = demo ? wallpadStatusText()
                     : rs && lan ? "월패드 연결됨" : rs ? "RS485 연결됨" : lan ? "LAN 연결됨" : wallpadStatusText();
  const uint16_t dot = demo ? WARN : (rs || lan ? ACCENT : FAINT);
  circle(230, 79, 4, dot);
  text(242, 66, status, MUTED, FONT_CAPTION);
}

constexpr int ELEV_UP_X = 930, ELEV_UP_W = 56, ELEV_GAP = ELEV_UP_W / 2;   // gap: half the up button, a dead zone
constexpr int ELEV_DOWN_X = 828, ELEV_DOWN_W = ELEV_UP_X - ELEV_GAP - ELEV_DOWN_X;
void drawElevator() {
  glass(600, 14, 400, 94, 26);
  circle(646, 61, 26, WHITE, 26);
  iconCenter(ICON_ELEVATOR, S32, 646, 61, TEXT);
  // Caption: "엘리베이터", or only the state when there is one (the elevator icon names the card). Kept short so
  // it ends before the down button (x 828).
  char cap[40] = "엘리베이터";
  if(!demo && elev.snapshot && elev.floor) {
    // How long the elevator has been at the shown floor/direction: 방금 / N분 전 / N시간 전 / N일 전
    const uint64_t s = (nowMs() - elev.changedAt) / 1000;
    if(s < 60) snprintf(cap, sizeof(cap), "방금");
    else if(s < 3600) snprintf(cap, sizeof(cap), "%lu분 전", (unsigned long)(s / 60));
    else if(s < 86400) snprintf(cap, sizeof(cap), "%lu시간 전", (unsigned long)(s / 3600));
    else snprintf(cap, sizeof(cap), "%lu일 전", (unsigned long)(s / 86400));
  }
  // The state of the call shows in the caption (the two buttons only carry arrows).
  if(recent(elev.failedAt, NOTICE_MS)) snprintf(cap, sizeof(cap), "호출 실패");
  else if(elev.pending) snprintf(cap, sizeof(cap), "요청 중");
  else if(elev.calling) snprintf(cap, sizeof(cap), elev.busCallAt ? "호출됨" : "요청 중");
  else if(recent(elev.arrivedAt, 5000)) snprintf(cap, sizeof(cap), "도착");
  else if(!demo && !online()) snprintf(cap, sizeof(cap), "미연결");
  text(686, 22, cap, MUTED, FONT_CAPTION);
  char f[12]; formatFloor(f, sizeof(f), elev.floor);
  text(686, 48, f, elev.floor && !(!demo && elevStale()) ? TEXT : FAINT, FONT_DISPLAY);
  int x = 686 + textWidth(f, FONT_DISPLAY) + 4;
  if(elev.floor>=0) {   // "B1" / "B2" already say it is a floor: no "층" after them
    text(x, 66, "층", MUTED);
    x += textWidth("층", FONT_BODY) + 6;
  }
  if(elev.dir>0) icon(ICON_UP, S24, x, 67, ACCENT);
  else if(elev.dir<0) icon(ICON_DOWN, S24, x, 67, ACCENT);

  // Down (the usual call) is the big button, 74x66 at x 828; up keeps 56x66 at the right edge (x 930), half its
  // width apart. Tapping the card left of the gap also calls down; the gap does nothing (see tap()).
  // Idle: both accent. While a call is pending/made/failed only the pressed direction shows it (neither for a call
  // made elsewhere); the other stays dim. Not callable (no link, or USB bridge without a floor): both dim.
  const bool callable = demo || (online() && (usbBridge() ? elev.floor != 0 : true));
  for(int k = 0; k < 2; ++k) {
    const int dir = k == 0 ? -1 : 1, bx = k == 0 ? ELEV_DOWN_X : ELEV_UP_X, bw = k == 0 ? ELEV_DOWN_W : ELEV_UP_W;
    uint16_t fill = ACCENT, ink = ON_ACCENT; unsigned a = 256;
    const bool mine = elev.callDir == dir;
    if(recent(elev.failedAt, NOTICE_MS)) { if(mine) { fill = DANGER; ink = DANGER; a = 48; } else { fill = WHITE; ink = FAINT; a = 26; } }
    else if(elev.pending) { if(mine) { fill = WHITE; ink = WARN; a = 30; } else { fill = WHITE; ink = FAINT; a = 26; } }
    else if(elev.calling) { if(mine) { fill = WARN; ink = ON_WARN; } else { fill = WHITE; ink = FAINT; a = 26; } }
    else if(recent(elev.arrivedAt, 5000)) { if(!mine) { fill = WHITE; ink = FAINT; a = 26; } }
    else if(!callable) { fill = WHITE; ink = FAINT; a = 26; }
    shape(bx, 28, bw, 66, 18, fill, a);
    iconCenter(dir > 0 ? ICON_UP : ICON_DOWN, dir > 0 ? S24 : S32, bx + bw / 2, 61, ink);
  }
}

// ---------- weather helpers ----------

IconId weatherIcon(uint8_t code, bool day) {
  if(code == 0 || code == 1) return day ? ICON_SUN : ICON_MOON;
  if(code == 2) return day ? ICON_CLOUD_SUN : ICON_CLOUD;
  if(code == 3) return ICON_CLOUD;
  if(code == 45 || code == 48) return ICON_FOG;
  if(code >= 95) return ICON_STORM;
  if((code >= 71 && code <= 77) || code == 85 || code == 86) return ICON_SNOW;
  return ICON_RAIN;  // drizzle, rain, showers
}
// ---- layered weather icons (masks from assets/assets.bin, colored and stacked here) ----
// Geometry matches tools/make_assets.py (unit box): full body (0.50,0.50) r 0.25,
// partial body (0.36,0.36) r 0.19, twilight sun on the horizon at y 0.70, r 0.22.
constexpr uint16_t WX_SUN = rgb(0xFDB813), WX_RAYS = rgb(0xFCD34D), WX_MOON = rgb(0xDADCE0), WX_MOON_DARK = rgb(0x475569);
constexpr uint16_t WX_CLOUD_D = rgb(0xF1F5F9), WX_SHADE_D = rgb(0xCBD5E1), WX_CLOUD_N = rgb(0xCBD5E1), WX_SHADE_N = rgb(0x94A3B8);
constexpr uint16_t WX_BACK = rgb(0x94A3B8), WX_RAIN_C = rgb(0x60A5FA), WX_SNOW_C = rgb(0xE0F2FE), WX_BOLT_C = rgb(0xFACC15), WX_FOG_C = rgb(0xCBD5E1);

enum Sky { SKY_CLEAR, SKY_MOSTLY, SKY_PARTLY, SKY_OVERCAST, SKY_FOG, SKY_DRIZZLE, SKY_RAIN, SKY_HEAVY,
           SKY_SHOWER, SKY_SNOW, SKY_SLEET, SKY_STORM };
Sky skyOf(uint8_t code) {
  switch(code) {
    case 0: return SKY_CLEAR;
    case 1: return SKY_MOSTLY;
    case 2: return SKY_PARTLY;
    case 3: return SKY_OVERCAST;
    case 45: case 48: return SKY_FOG;
    case 51: case 53: case 55: return SKY_DRIZZLE;
    case 56: case 57: case 66: case 67: return SKY_SLEET;   // freezing drizzle / rain
    case 61: case 63: return SKY_RAIN;
    case 65: return SKY_HEAVY;
    case 80: case 81: case 82: return SKY_SHOWER;
    case 71: case 73: case 75: case 77: case 85: case 86: return SKY_SNOW;
    default: return code >= 95 ? SKY_STORM : SKY_OVERCAST;
  }
}
float moonAgeNow() {
  static time_t at = 0; static float age = 0;
  const time_t now = time(nullptr);
  if(now / 60 != at / 60) { age = moonAge(now); at = now; }
  return age;
}

// twilight: 0 none, 1 around sunrise, 2 around sunset (clear to partly cloudy skies only)
void drawWeatherIcon(uint8_t code, bool day, int cx, int cy, IconSize size, int twilight = 0) {
  const int n = ICON_SIZES[size], x0 = cx - n/2, y0 = cy - n/2;
  const Sky sky = skyOf(code);
  auto layer = [&](IconId id, uint16_t c) { icon(id, size, x0, y0, c); };
  const bool calm = sky == SKY_CLEAR || sky == SKY_MOSTLY || sky == SKY_PARTLY;
  if(twilight && calm) {
    layer(ICON_WX_TWILIGHT_RAYS, WX_RAYS);
    disc(x0 + 0.50f*n, y0 + 0.70f*n, 0.22f*n, WX_SUN, 256, y0 + 0.70f*n);
    layer(ICON_WX_HORIZON, WX_FOG_C);
    layer(twilight == 1 ? ICON_WX_ARROW_UP : ICON_WX_ARROW_DOWN, WX_RAYS);
    return;
  }
  auto body = [&](bool part) {
    const float bx = x0 + (part ? 0.36f : 0.50f)*n, by = y0 + (part ? 0.36f : 0.50f)*n, br = (part ? 0.19f : 0.25f)*n;
    if(day) { layer(part ? ICON_WX_RAYS_PART : ICON_WX_RAYS_FULL, WX_RAYS); disc(bx, by, br, WX_SUN); }
    else moonDisc(bx, by, part ? br : br * 1.1f, moonAgeNow(), WX_MOON, WX_MOON_DARK, 150);
  };
  const uint16_t cloud = day ? WX_CLOUD_D : WX_CLOUD_N, shade = day ? WX_SHADE_D : WX_SHADE_N;
  switch(sky) {
    case SKY_CLEAR: body(false); return;
    case SKY_MOSTLY: body(true); layer(ICON_WX_CLOUD_SMALL, cloud); return;
    case SKY_PARTLY: body(true); layer(ICON_WX_CLOUD_PART, cloud); layer(ICON_WX_CLOUD_PART_SHADE, shade); return;
    default: break;
  }
  if(sky == SKY_OVERCAST || sky == SKY_STORM || sky == SKY_HEAVY) layer(ICON_WX_CLOUD_BACK, WX_BACK);
  if(sky == SKY_SHOWER) body(true);
  layer(ICON_WX_CLOUD_MAIN, cloud);
  layer(ICON_WX_CLOUD_MAIN_SHADE, shade);
  switch(sky) {
    case SKY_FOG: layer(ICON_WX_FOG, WX_FOG_C); break;
    case SKY_DRIZZLE: layer(ICON_WX_DRIZZLE, WX_RAIN_C); break;
    case SKY_RAIN: case SKY_SHOWER: layer(ICON_WX_RAIN, WX_RAIN_C); break;
    case SKY_HEAVY: layer(ICON_WX_RAIN_HEAVY, WX_RAIN_C); break;
    case SKY_SNOW: layer(ICON_WX_SNOW, WX_SNOW_C); break;
    case SKY_SLEET: layer(ICON_WX_SLEET, WX_RAIN_C); break;
    case SKY_STORM: layer(ICON_WX_BOLT, WX_BOLT_C); break;
    default: break;
  }
}
// Index of today in weather.days (the forecast may be from yesterday until the next fetch).
int todayIndex() {
  if(!weather.firstNoon) return 0;
  const time_t now = time(nullptr);
  struct tm t; localtime_r(&now, &t);
  const time_t noon = now - (t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec) + 12 * 3600;
  const long days = lround(double(noon - weather.firstNoon) / 86400.0);
  return int(std::min<long>(WX_DAYS - 1, std::max<long>(0, days)));
}
// Sunrise/sunset within +-30 minutes of a local time in minutes.
int twilightAt(int minuteOfDay) {
  const WeatherDay& d = weather.days[todayIndex()];
  if(!d.sunrise || !d.sunset) return 0;
  if(abs(minuteOfDay - d.sunrise) <= 30) return 1;
  if(abs(minuteOfDay - d.sunset) <= 30) return 2;
  return 0;
}
int twilightNow() { struct tm now; return localNow(now) ? twilightAt(now.tm_hour*60 + now.tm_min) : 0; }

// Worst weather and average temperature over today's hours [from, to). False: no data
// (the forecast is too old to cover today).
bool summarize(int from, int to, uint8_t& code, int& temp) {
  int worst = -1, sum = 0, n = 0;
  const int base = todayIndex() * 24;
  for(int h=from + base; h<to + base && h<WX_HOURS; ++h) {
    const WeatherHour& w = weather.hours[h];
    if(weatherSeverity(w.code) > worst) { worst = weatherSeverity(w.code); code = w.code; }
    sum += w.temp; ++n;
  }
  temp = n ? (sum + (sum >= 0 ? n/2 : -n/2)) / n : 0;
  return n > 0;
}
bool isDayHour(int hourOfDay) {
  const WeatherDay& d = weather.days[todayIndex()];
  const int m = hourOfDay * 60 + 30;
  return d.sunrise && d.sunset ? (m >= d.sunrise && m < d.sunset) : (hourOfDay >= 7 && hourOfDay < 18);
}
// "맑은 밤" instead of "맑음" after sunset (the icon is a moon then).
const char* conditionText() {
  if(!weather.isDay && weather.code <= 1) return "맑은 밤";
  return weatherText(weather.code);
}
const char* weatherStatusText() {
  switch(weatherState()) {
    case WX_WAIT_NETWORK: return "인터넷 연결 대기";
    case WX_LOCATING: return "위치 확인 중";
    case WX_FETCHING: return "날씨 받는 중";
    case WX_ERROR: return weatherError();
    default: return "";
  }
}

// Rooms come from the wallpad link (or fixed sample values in demo mode).
void refreshRooms() {
  static RoomView demoRooms[ROOM_COUNT] = {{true,true,24,22},{true,false,18,25},{true,false,23,23},{true,true,27,23}};
  demoRoomsPtr = demoRooms;
  const uint32_t now = millis();
  uint32_t sig = demo ? 1 : 2;
  for(int i=0; i<ROOM_COUNT; ++i) {
    if(demo) rooms[i] = demoRooms[i];
    else {
      const HeatZone& z = wallpad.zones[i];
      const bool fresh = z.seen && now - z.at < ZONE_STALE_MS;
      rooms[i] = {fresh, fresh && z.on, fresh ? z.set : 0, fresh ? z.current : 0};
    }
    sig = sig*131 + (rooms[i].known<<1 | rooms[i].on);
    sig = sig*131 + rooms[i].set;
    sig = sig*131 + rooms[i].current;
  }
  sig = sig*131 + wallpad.state;
  sig = sig*131 + deviceSignature();
  if(page == CONTROL && !controlVisible()) { page = HOME; gasConfirm = false; }
  if(sig != roomSignature) { roomSignature = sig; dirty = true; }
}
// Devices other than heating: the live snapshot, or a fixed sample in demo mode.
WallpadSnapshot& demoDevices() {
  static WallpadSnapshot sample = [] {
    WallpadSnapshot d = {};
    d.gas = {true, 1, 0};
    d.lights[0] = {true, 3, 0b011, 1};
    d.lights[1] = {true, 2, 0b00, 1};
    d.outlets[0] = {true, 0x01, 85, 1};
    d.outlets[1] = {true, 0x11, 3, 1};
    d.vent = {true, true, 2, false, 1};
    d.energy[0] = {true, 1234, 1};
    d.energy[1] = {true, 1250, 1};
    d.energy[2] = {true, 456, 1};
    d.entrance = {true, 1, 0, 0, 1};
    return d;
  }();
  return sample;
}
const WallpadSnapshot& devices() { return demo ? demoDevices() : wallpad; }

// State of the device command addressed to (kind, target), for card feedback.
CommandState commandFor(CommandKind kind, uint8_t target, CommandKind alsoKind = CMD_NONE) {
  if(demo) return CMD_IDLE;
  for(int i = 0; i < wallpad.queued; ++i)
    if((wallpad.queue[i].kind == kind || wallpad.queue[i].kind == alsoKind) && wallpad.queue[i].target == target) return CMD_SENDING;
  const CommandStatus& c = wallpad.command;
  if((c.kind != kind && c.kind != alsoKind) || c.target != target) return CMD_IDLE;
  if(c.state == CMD_SENDING) return CMD_SENDING;
  if(c.state == CMD_FAILED && millis() - c.at < 5000) return CMD_FAILED;
  if(c.state == CMD_DONE && millis() - c.at < 2500) return CMD_DONE;
  return CMD_IDLE;
}
// Newest value asked for (kind, target): queued, being sent, or done within 10 s (the bus
// polls each heating zone again only after several seconds, so the report lags the reply).
// Taps build on it, so quick taps do not repeat a stale value.
bool requested(CommandKind kind, uint8_t target, int& value) {
  if(demo) return false;
  for(int i = wallpad.queued - 1; i >= 0; --i)
    if(wallpad.queue[i].kind == kind && wallpad.queue[i].target == target) { value = wallpad.queue[i].value; return true; }
  const CommandStatus& c = wallpad.command;
  if(c.kind != kind || c.target != target) return false;
  if(c.state == CMD_SENDING || (c.state == CMD_DONE && millis() - c.at < 10000)) { value = c.value; return true; }
  return false;
}
// After a command call: never waits; refresh the snapshot so the next tap sees the queue.
void sent(bool ok) { if(!ok) commandBusy(); wallpad = wallpadSnapshot(); dirty = true; }
VentState ventRequested(VentState v) {
  int code;
  if(!requested(CMD_VENT, 0, code)) return v;
  if(code == 0x06) v.on = false;
  else if(code == 0x05) v.on = true;
  else if(code == 0x04) { v.on = true; v.automatic = true; }
  else { v.on = true; v.automatic = false; v.speed = uint8_t(4 - code); }
  return v;
}
// Overrides a card's status text while a command for it is running or just failed.
bool commandStatus(CommandState st, char* status, size_t n, uint16_t& color, const char* doneText) {
  if(st == CMD_SENDING) { snprintf(status, n, "요청 중"); color = WARN; return true; }
  if(st == CMD_FAILED) { snprintf(status, n, "응답 없음"); color = DANGER; return true; }
  if(st == CMD_DONE && doneText) { snprintf(status, n, "%s", doneText); color = ACCENT; return true; }
  return false;
}
enum CardKind : uint8_t { CARD_GAS, CARD_LIGHT, CARD_VENT, CARD_OUTLET, CARD_METER, CARD_ENTRANCE };
struct ControlCard { CardKind kind; uint8_t index; };
constexpr int MAX_CARDS = 1 + LIGHT_GROUPS + 1 + OUTLETS + 3 + 1;
// One card per device, in display order; a card exists only while its device answers.
int controlCards(ControlCard* out) {
  const WallpadSnapshot& d = devices();
  int n = 0;
  if(d.gas.seen) out[n++] = {CARD_GAS, 0};
  for(int i=0; i<LIGHT_GROUPS; ++i) if(d.lights[i].seen) out[n++] = {CARD_LIGHT, uint8_t(i)};
  if(d.vent.seen) out[n++] = {CARD_VENT, 0};
  for(int i=0; i<OUTLETS; ++i) if(d.outlets[i].seen) out[n++] = {CARD_OUTLET, uint8_t(i)};
  for(int i=0; i<3; ++i) if(d.energy[i].seen) out[n++] = {CARD_METER, uint8_t(i)};
  if(d.entrance.seen) out[n++] = {CARD_ENTRANCE, 0};
  return n;
}
bool controlVisible() { ControlCard c[MAX_CARDS]; return controlCards(c) > 0; }
// Sidebar entries: the control tab is listed only while some device answers.
int navPages(int* out) {
  int n = 0;
  for(int i=0; i<PAGE_COUNT; ++i)
    if((i != CONTROL || controlVisible()) && (i != ENERGY || energyVisible()) && (i != CCTV_PAGE || cctvVisible())) out[n++] = i;
  return n;
}
uint32_t deviceSignature() {
  const WallpadSnapshot& d = devices();
  uint32_t sig = 7;
  auto mix = [&](uint32_t v) { sig = sig*131 + v; };
  mix(d.gas.seen); mix(d.gas.closedAt ? uint32_t(1 + (nowMs() - d.gas.closedAt) / 60000) : 0);
  mix(wallpad.command.state); mix(wallpad.command.kind); mix(wallpad.command.target); mix(wallpad.command.attempts);
  for(const LightGroup& l : d.lights) { mix(l.seen); mix(l.count); mix(l.bits); }
  for(const OutletState& o : d.outlets) { mix(o.seen); mix(o.mode); mix(o.watts); }
  mix(d.vent.seen); mix(d.vent.on); mix(d.vent.speed); mix(d.vent.automatic);
  for(const EnergyState& e : d.energy) { mix(e.seen); mix(e.value); }
  mix(d.entrance.seen); mix(uint8_t(d.entrance.gasClosed)); mix(uint8_t(d.entrance.away)); mix(uint8_t(d.entrance.lightsAllOff));
  mix(d.intercom.seen); mix(d.intercom.phase);
  mix(d.clock.valid ? d.clock.minute : 99);
  return sig;
}

// Through LANcap an unchanged packet pair comes again only every 5 s (RSBUS_REFRESH): a longer silence is normal.
bool wallpadLive() {
  return !demo && wallpad.state==WALLPAD_CONNECTED && wallpad.lastPacketAt &&
         millis()-wallpad.lastPacketAt < (wallpad.viaLancap ? 12000u : 5000u);
}
const char* wallpadStatusText() {
  if(demo) return "체험 모드";
  if(wallpad.viaLancap && wallpad.state != WALLPAD_CONNECTED) return "LANcap 버스 응답 대기";
  switch(wallpad.state) {
    case WALLPAD_NOT_CONFIGURED: return "LANcap 버스 대기";   // no EW11 address: the bus comes through LANcap only
    case WALLPAD_NO_ETHERNET: return "이더넷 장치 오류";
    case WALLPAD_NO_CABLE: return "LAN 케이블 연결 필요";
    case WALLPAD_NO_WIFI: return "WiFi 연결 중";
    case WALLPAD_NO_IP: return "네트워크 주소 받는 중";
    case WALLPAD_CONNECTING: return "월패드 연결 중";
    default: return wallpadLive() ? "월패드 연결됨" : "월패드 신호 없음";
  }
}
int heatingCount() { int n=0; for(const RoomView& r : rooms) n += r.known && r.on; return n; }
bool anyRoomKnown() { for(const RoomView& r : rooms) if(r.known) return true; return false; }
void formatDegrees(char* out,size_t n,const RoomView& r,bool setPoint) {
  if(!r.known) snprintf(out, n, "--°"); else snprintf(out, n, "%d°", setPoint ? r.set : r.current);
}

void drawNotice() {   // short message at the bottom (3 s)
  if(!noticeAt) return;
  const int w = textWidth(noticeText, FONT_CAPTION) + 40, x = 224 + (776 - w) / 2;
  shape(x, 540, w, 40, 20, GLASS, 240);
  shape(x, 540, w, 40, 20, WARN, 200, 1.5f);
  text(x + 20, 560 - FONT_CAPTION.height / 2, noticeText, WARN, FONT_CAPTION);
}
void drawFlash() {
  if(flashUntil) shape(flashX-3, flashY-3, flashW+6, flashH+6, flashR+3, ACCENT, 220, 3);
}

// ---------- pages ----------
// Text that is not a UI literal (place names from the map lookup, typed addresses, search results): FONT_TEXT has every
// Hangul syllable at the caption's size and weight, the UI fonts only the characters of the firmware's own text.
const Font& textFont() { return FONT_TEXT.count ? FONT_TEXT : FONT_CAPTION; }
void fitText(int x, int y, int w, const char* s, uint16_t c, const Font& f);
void drawClockCard(int x,int y,int w,int h) {
  glass(x, y, w, h, 26);
  struct tm now;
  if(localNow(now)) {
    char t[8], date[48];
    snprintf(t, sizeof(t), "%02d:%02d", now.tm_hour, now.tm_min);
    snprintf(date, sizeof(date), "%d월 %d일 %s요일", now.tm_mon + 1, now.tm_mday, WEEKDAYS[now.tm_wday]);
    text(x+24, y+22, now.tm_hour < 12 ? "오전" : "오후", MUTED, FONT_CAPTION);
    text(x+22, y+48, t, TEXT, FONT_DISPLAY);
    text(x+24, y+112, date, TEXT);
  } else {
    text(x+24, y+22, "현재 시각", MUTED, FONT_CAPTION);
    text(x+22, y+48, "--:--", FAINT, FONT_DISPLAY);
    text(x+24, y+112, "인터넷 시간 동기화 중", FAINT);
  }
  if(*skyPlace) {
    icon(ICON_BUILDING, S24, x+22, y+h-42, FAINT);
    fitText(x+52, y+h-42, w-70, skyPlace, FAINT, textFont());   // a looked-up place name: any Hangul syllable, kept in the card
  }
}

void fitText(int x, int y, int w, const char* s, uint16_t c, const Font& f);
const Eclipse* skyEvent();   // eclipse announced now (demo: the replayed one), see skyNow()
const Eclipse* skyEventAt(time_t& t);   // the same, with the snapshot's time
void drawEclipseHalf(const Eclipse& e, int x, int y, int w, int h, time_t now);

void drawWeatherCard(int x,int y,int w,int h) {
  glass(x, y, w, h, 26);
  time_t eventTime = 0;
  if(const Eclipse* e = skyReady() ? skyEventAt(eventTime) : nullptr) {
    // an eclipse this week: the weather in short on the left, the eclipse on the right
    if(weather.valid) {
      drawWeatherIcon(weather.code, weather.isDay, x+62, y+60, S56, twilightNow());
      char t[12]; snprintf(t, sizeof(t), "%d°", int(lroundf(weather.temp)));
      text(x+24, y+98, t, TEXT, FONT_TITLE);
      text(x+24, y+138, conditionText(), TEXT, FONT_CAPTION);
      char hl[32]; snprintf(hl, sizeof(hl), "최고 %d° 최저 %d°", weather.days[todayIndex()].tmax, weather.days[todayIndex()].tmin);
      text(x+24, y+164, hl, MUTED, FONT_CAPTION);
    } else {
      iconCenter(ICON_CLOUD_SUN, S56, x+62, y+60, FAINT);
      text(x+24, y+110, "날씨", TEXT, FONT_CAPTION);
      fitText(x+24, y+136, 128, weatherStatusText(), FAINT, FONT_CAPTION);
    }
    shape(x + 160, y + 24, 1, h - 48, 0, WHITE, 28);
    drawEclipseHalf(*e, x + 176, y, w - 176, h, eventTime);
    return;
  }
  if(!weather.valid) {
    iconCenter(ICON_CLOUD_SUN, S56, x+60, y+66, FAINT);
    text(x+110, y+42, "날씨", TEXT);
    text(x+110, y+72, weatherStatusText(), FAINT, FONT_CAPTION);
    return;
  }
  drawWeatherIcon(weather.code, weather.isDay, x+58, y+60, S80, twilightNow());
  char t[12]; snprintf(t, sizeof(t), "%d°", int(lroundf(weather.temp)));
  text(x+102, y+30, t, TEXT, FONT_DISPLAY);
  const int tw = textWidth(t, FONT_DISPLAY);
  text(x+110+tw, y+34, conditionText(), TEXT);
  char feel[48]; snprintf(feel, sizeof(feel), "체감 %d° · 습도 %u%%", int(lroundf(weather.feels)), weather.humidity);
  text(x+110+tw, y+64, feel, MUTED, FONT_CAPTION);
  // morning / afternoon / evening
  static const char* names[3] = {"아침", "점심", "저녁"};
  static const int ranges[3][2] = {{6, 10}, {11, 15}, {17, 21}};
  const int colW = (w - 32) / 3;
  for(int i=0; i<3; ++i) {
    uint8_t code = 0; int temp = 0;
    const bool known = summarize(ranges[i][0], ranges[i][1], code, temp);
    const int cx = x + 16 + i*colW;
    shape(cx + 4, y+106, colW - 8, h - 120, 16, WHITE, 18);
    centerText(cx + 4, y+112, colW - 8, names[i], MUTED, FONT_CAPTION);
    if(!known) { centerText(cx + 4, y+140, colW - 8, "--", FAINT); continue; }
    char tt[8]; snprintf(tt, sizeof(tt), "%d°", temp);
    const int rowW = 32 + 6 + textWidth(tt, FONT_BODY), rx = cx + 4 + (colW - 8 - rowW) / 2;
    drawWeatherIcon(code, i < 2, rx + 16, y+152, S32);
    text(rx + 38, y+140, tt, TEXT);
  }
}

void drawHome() {
  drawClockCard(224, 126, 300, 206);
  drawWeatherCard(540, 126, 460, 206);

  // Boiler (from the wallpad bus)
  glass(224, 348, 384, 184, 26);
  const int heatingRooms = heatingCount();
  iconChip(248, 368, ICON_FLAME, heatingRooms ? HEAT : WHITE, heatingRooms ? 256 : 30, heatingRooms ? ON_HEAT : TEXT);
  text(316, 368, "보일러", TEXT);
  char summary[40];
  if(!anyRoomKnown()) snprintf(summary, sizeof(summary), "%s", wallpadStatusText());
  else if(heatingRooms) snprintf(summary, sizeof(summary), "%d개 방 난방 중", heatingRooms);
  else snprintf(summary, sizeof(summary), "모두 꺼짐");
  text(316, 396, summary, heatingRooms ? HEAT : (anyRoomKnown() ? MUTED : FAINT), FONT_CAPTION);
  icon(ICON_CHEVRON, S24, 572, 378, FAINT);
  for(int i=0; i<ROOM_COUNT; ++i) {  // one small column per room
    const int cx = 248 + i*84;
    const RoomView& r = rooms[i];
    char t[12]; formatDegrees(t, sizeof(t), r, false);
    text(cx, 444, roomNames[i], MUTED, FONT_CAPTION);
    text(cx, 470, t, r.known ? (r.on ? HEAT : TEXT) : FAINT, FONT_TITLE);
  }

  // Door calls
  glass(624, 348, 376, 184, 26);
  icon(ICON_BELL, S24, 648, 368, MUTED);
  text(682, 366, "방문 호출", TEXT);
  icon(ICON_CHEVRON, S24, 952, 368, FAINT);
  // The latest 3 entries of the calls page's log (bus door bells, LANcap lobby calls, car entries), newest first.
  if(!ringCount) centerText(624, 440, 376, "호출 기록이 없습니다", FAINT, FONT_CAPTION);
  for(int i=0; i<std::min(ringCount, 3); ++i) {
    const int y = 410 + i*38;
    const bool fresh = recentCall(rings[i].at, 10*60000);
    icon(doorIcons[rings[i].door], S24, 648, y, fresh ? WARN : MUTED);
    text(682, y-2, doorNames[rings[i].door], TEXT, FONT_CAPTION);
    char ago[24]; formatAgo(ago, sizeof(ago), rings[i].at);
    rightText(976, y-2, ago, fresh ? WARN : FAINT, FONT_CAPTION);
  }
  // The bottom line: demo, a weather problem, else electricity today / this month / the month's end (a tap opens
  // the energy summary), else where the weather comes from.
  char eline[128];
  const bool weatherOld = weather.valid && *weatherError() && millis() - weather.fetchedAt > 3UL * 3600 * 1000;
  homeEnergyLine = false;
  if(demo) text(224, 554, "체험 모드: 실제 기기와 연결되지 않은 화면입니다", WARN, FONT_CAPTION);
  else if(weatherOld) text(224, 554, "날씨 갱신 실패 · 표시 중인 날씨는 3시간 이상 지난 정보입니다", FAINT, FONT_CAPTION);
  else if(energyHomeText(eline, sizeof(eline))) {
    homeEnergyLine = true;
    text(224, 554, eline, MUTED, FONT_CAPTION);
    icon(ICON_CHEVRON, S24, 224 + textWidth(eline, FONT_CAPTION) + 6, 554 + FONT_CAPTION.height / 2 - 12, FAINT);
  } else if(weather.valid) text(224, 554, "날씨: Open-Meteo · 위치는 설정 탭에서 바꿀 수 있습니다", FAINT, FONT_CAPTION);
}

// ---------- weather tab ----------
// ---- sun, moon and eclipses (astro.cpp) ----
Eclipse eclipses[8];
int eclipseCount = 0;
uint32_t eclipseSignature = 0;
// Demo: replays two real eclipses as seen from here, 12 s each.
constexpr time_t DEMO_LUNAR_PEAK = 1772537760;   // 2026-03-03 total lunar eclipse (UTC)
constexpr time_t DEMO_SOLAR_PEAK = 2072306905;   // 2035-09-02 solar eclipse, deep partial in central Korea (UTC)
time_t demoSkyTime(const char*& name) {
  const int ms = int(millis() % 24000);
  if(ms < 12000) { name = "개기월식"; return DEMO_LUNAR_PEAK + time_t(ms - 6000) * (170 * 60) / 6000; }
  name = "부분일식"; return DEMO_SOLAR_PEAK + time_t(ms - 18000) * (80 * 60) / 6000;
}
const char* eclipseName(const Eclipse& e) {
  if(e.solar) return e.kind == ECLIPSE_TOTAL ? "개기일식" : (e.kind == ECLIPSE_ANNULAR ? "금환일식" : "부분일식");
  return e.kind == ECLIPSE_TOTAL ? "개기월식" : (e.kind == ECLIPSE_PARTIAL ? "부분월식" : "반영월식");
}
// Next eclipse that can be seen from here (lunar: moon above the horizon at maximum).
const Eclipse* nextEclipse(time_t now) {
  for(int i=0; i<eclipseCount; ++i)
    if(eclipses[i].end > now && (eclipses[i].solar || eclipses[i].visible)) return &eclipses[i];
  return nullptr;
}
constexpr time_t COUNTDOWN_S = 7 * 86400;    // countdown shown from a week before the start
// The eclipse to announce now: from a week before its start until its end.
const Eclipse* activeEclipse(time_t now) {
  const Eclipse* e = nextEclipse(now);
  return e && e->start - now <= COUNTDOWN_S ? e : nullptr;
}
void formatWhen(char* out, size_t n, time_t utc, time_t now) {   // "20:40" today, else "3/3 20:40"
  struct tm a, b; localtime_r(&utc, &a); localtime_r(&now, &b);
  if(a.tm_yday == b.tm_yday && a.tm_year == b.tm_year) snprintf(out, n, "%02d:%02d", a.tm_hour, a.tm_min);
  else snprintf(out, n, "%d월 %d일 %02d:%02d", a.tm_mon + 1, a.tm_mday, a.tm_hour, a.tm_min);
}
void formatCountdown(char* out, size_t n, long left) {
  const long d = left / 86400, h = left / 3600 % 24, m = left / 60 % 60, s = left % 60;
  if(d) snprintf(out, n, "%ld일 %02ld:%02ld:%02ld", d, h, m, s); else snprintf(out, n, "%02ld:%02ld:%02ld", h, m, s);
}
// Home card, right part: name, countdown or progress, its shape (live, or at maximum
// before it starts), contact times and magnitude.
void drawEclipseHalf(const Eclipse& e, int x, int y, int w, int h, time_t now) {
  const bool running = now >= e.start;
  text(x, y + 18, eclipseName(e), WARN);
  char line[48];
  if(running) snprintf(line, sizeof(line), "진행 중");
  else { char cd[24]; formatCountdown(cd, sizeof(cd), long(e.start - now)); snprintf(line, sizeof(line), "시작까지 %s", cd); }
  text(x, y + 48, line, running ? WARN : MUTED, FONT_CAPTION);
  const time_t t = running ? now : e.peak;
  const float lat = skyLat, lon = skyLon;
  const int bx = x + 40, by = y + 128, br = 32;
  if(e.solar) {
    SunCover cover;
    const bool on = solarCover(t, lat, lon, cover.dx, cover.dy, cover.moonR);
    if(!on) disc(bx, by, br + 10, WX_SUN, 36);
    sunDisc(bx, by, br, WX_SUN, on ? &cover : nullptr);
  } else {
    MoonShadow sh;
    const bool on = lunarShadow(t, sh.dx, sh.dy, sh.umbraR, sh.penumbraR);
    disc(bx, by, br + 9, WX_MOON, 16);
    moonDisc(bx, by, br, moonAge(t), WX_MOON, WX_MOON_DARK, 200, on ? &sh : nullptr);
  }
  centerText(x, y + 170, 80, running ? "지금" : "최대 때", FAINT, FONT_CAPTION);
  const int tx = x + 92;
  const char* labels[3] = {"시작", "최대", "종료"};
  const time_t times[3] = {e.start, e.peak, e.end};
  for(int i=0; i<3; ++i) {
    char when[32]; formatWhen(when, sizeof(when), times[i], now);
    text(tx, y + 84 + i * 26, labels[i], MUTED, FONT_CAPTION);
    text(tx + 40, y + 84 + i * 26, when, TEXT, FONT_CAPTION);
  }
  snprintf(line, sizeof(line), "식분 %.2f", e.magnitude);
  text(tx, y + 162, line, MUTED, FONT_CAPTION);
}
// Demo: the two replayed eclipses, computed once (contact times included).
const Eclipse* demoEvent(time_t t) {
  static Eclipse events[2];
  static bool ok[2];
  static float atLat = 1e9f, atLon = 1e9f;
  if(atLat != skyLat || atLon != skyLon) {
    atLat = skyLat; atLon = skyLon;
    ok[0] = eclipseNear(DEMO_LUNAR_PEAK, false, atLat, atLon, events[0]);
    ok[1] = eclipseNear(DEMO_SOLAR_PEAK, true, atLat, atLon, events[1]);
  }
  const int i = t < (DEMO_LUNAR_PEAK + DEMO_SOLAR_PEAK) / 2 ? 0 : 1;
  return ok[i] ? &events[i] : nullptr;
}
// The sky right now (demo: the replay time), computed once per second and shared by the
// home card and the weather page.
struct SkyNow {
  time_t t = 0; bool demo = false; float lat = 0, lon = 0;
  const Eclipse* event = nullptr;
  float sunAz = 0, sunAlt = 0, moonAz = 0, moonAlt = 0, age = 0, illum = 0;
  bool solarOn = false, lunarOn = false;
  SunCover cover = {}; MoonShadow shadow = {};
  float planetAz[PLANETS] = {}, planetAlt[PLANETS] = {};
};
const SkyNow& skyNow() {
  static SkyNow s;
  const char* name;
  const time_t t = demo ? demoSkyTime(name) : time(nullptr);
  if(t == s.t && demo == s.demo && s.lat == skyLat && s.lon == skyLon) return s;
  s.t = t; s.demo = demo; s.lat = skyLat; s.lon = skyLon;
  sunAzAlt(t, s.lat, s.lon, s.sunAz, s.sunAlt);
  moonAzAlt(t, s.lat, s.lon, s.moonAz, s.moonAlt);
  s.age = moonAge(t); s.illum = moonIllumination(t);
  s.solarOn = solarCover(t, s.lat, s.lon, s.cover.dx, s.cover.dy, s.cover.moonR) && s.sunAlt > -1;
  s.lunarOn = lunarShadow(t, s.shadow.dx, s.shadow.dy, s.shadow.umbraR, s.shadow.penumbraR);
  s.event = demo ? demoEvent(t) : activeEclipse(t);
  planetsAzAlt(t, s.lat, s.lon, s.planetAz, s.planetAlt);
  return s;
}
const Eclipse* skyEvent() { return skyNow().event; }
const Eclipse* skyEventAt(time_t& t) { const SkyNow& s = skyNow(); t = s.t; return s.event; }

time_t localMidnight(time_t utc) {
  struct tm t; localtime_r(&utc, &t);
  return utc - (t.tm_hour*3600 + t.tm_min*60 + t.tm_sec);
}
void formatClock(char* out, size_t n, time_t utc) {
  if(!utc) { snprintf(out, n, "--:--"); return; }
  struct tm t; localtime_r(&utc, &t);
  snprintf(out, n, "%02d:%02d", t.tm_hour, t.tm_min);
}
// Rise and set times; `ref` is the shown time: a time on another day gets "+1" / "-1".
// The row is moved left when the marks would pass `right`.
void riseSetRow(int x, int y, time_t rise, time_t set, uint16_t riseC, uint16_t setC, time_t ref = 0, int right = SCREEN_W) {
  char tr[8], ts[8], mr[8] = "", ms[8] = "";
  formatClock(tr, sizeof(tr), rise); formatClock(ts, sizeof(ts), set);
  auto mark = [&](time_t when, char* out) {
    if(!when || !ref) return;
    const long days = long((localMidnight(when) - localMidnight(ref)) / 86400);
    if(days) snprintf(out, 8, "%+ld", days);
  };
  mark(rise, mr); mark(set, ms);
  auto width = [&](const char* t, const char* m) { return 26 + textWidth(t, FONT_CAPTION) + (*m ? 2 + textWidth(m, FONT_CAPTION) : 0); };
  const int w1 = width(tr, mr), gap = 8;
  const int second = std::max(78, w1 + gap);
  const int total = second + width(ts, ms);
  if(x + total > right) x = right - total;
  auto one = [&](int ix, IconId id, uint16_t c, const char* t, const char* m) {
    icon(id, S24, ix, y, c);
    text(ix + 26, y, t, TEXT, FONT_CAPTION);
    if(*m) text(ix + 26 + textWidth(t, FONT_CAPTION) + 2, y - 4, m, FAINT, FONT_CAPTION);
  };
  one(x, ICON_SUNRISE, riseC, tr, mr);
  one(x + second, ICON_SUNSET, setC, ts, ms);
}

// The pass a body is on at time t (else its next one). For the current time it comes from the
// weather task (computed on core 0); for demo times it is computed here once and kept.
const SkyPass& passFor(bool moon, time_t t, float lat, float lon) {
  static SkyPass shared[2];
  static float sharedLat = 0, sharedLon = 0;
  static uint32_t polledAt = 0;
  static SkyPass kept[2][4];                    // demo: a few passes per body
  static float keptLat[2][4], keptLon[2][4];
  static int next[2] = {0, 0};
  auto fits = [&](const SkyPass& p, float la, float lo, time_t slack) {
    return p.valid && la == lat && lo == lon && p.from <= t && t <= p.set + slack;
  };
  if(!demo) {
    if(millis() - polledAt > 1000 || !polledAt) { polledAt = millis(); weatherPasses(shared[0], shared[1], sharedLat, sharedLon); }
    // just after the set the task is about to publish the next pass: keep the old one meanwhile
    if(fits(shared[moon], sharedLat, sharedLon, 180)) return shared[moon];
  }
  for(int i = 0; i < 4; ++i) if(fits(kept[moon][i], keptLat[moon][i], keptLon[moon][i], 0)) return kept[moon][i];
  const int i = next[moon]; next[moon] = (i + 1) % 4;
  computePass(moon, t, lat, lon, kept[moon][i]);   // demo times, or before the task has one
  keptLat[moon][i] = lat; keptLon[moon][i] = lon;
  return kept[moon][i];
}

// Fraction of a unit disc covered by a disc of radius r at distance d (circle overlap area).
float covered(float r, float d) {
  if(d >= 1 + r) return 0;
  if(d <= fabsf(r - 1)) return r < 1 ? r * r : 1;
  const float a = acosf((d*d + 1 - r*r) / (2*d)), b = acosf((d*d + r*r - 1) / (2*d*r));
  return (a + r*r*b - 0.5f * sqrtf(std::max(0.f, (-d + 1 + r) * (d + 1 - r) * (d - 1 + r) * (d + 1 + r)))) / float(M_PI);
}

void drawSunMoonCard(int x,int y,int w,int h);
void drawSunMoon(int x,int y,int w,int h) {
  const uint32_t t0 = micros();
  drawSunMoonCard(x, y, w, h);
  perfSection[5] = micros() - t0;
}
void drawSunMoonCard(int x,int y,int w,int h) {
  glass(x, y, w, h, 26);
  text(x+24, y+18, "해와 달", TEXT);
  const SkyNow& sky = skyNow();
  const float lat = skyLat, lon = skyLon;
  const time_t t = sky.t;
  char badge[64] = "";
  const char* tag = demo ? "체험 · " : "";
  if(const Eclipse* e = sky.event) {
    if(t >= e->start) snprintf(badge, sizeof(badge), "%s%s 진행 중", tag, eclipseName(*e));
    else { char cd[24]; formatCountdown(cd, sizeof(cd), long(e->start - t)); snprintf(badge, sizeof(badge), "%s%s까지 %s", tag, eclipseName(*e), cd); }
  } else if(demo) { char clk[8]; formatClock(clk, sizeof(clk), t); snprintf(badge, sizeof(badge), "체험 · %s", clk); }
  if(*badge) rightText(x + w - 20, y + 22, badge, WARN, FONT_CAPTION);
  const int half = w / 2;
  shape(x + half, y + 58, 1, h - 76, 0, WHITE, 28);

  // current state of both bodies, eclipses included
  const float sunAz = sky.sunAz, sunAlt = sky.sunAlt, moonAz = sky.moonAz, moonAlt = sky.moonAlt;
  const float age = sky.age, illum = sky.illum;
  const SunCover cover = sky.cover; const bool solar = sky.solarOn;
  const MoonShadow sh = sky.shadow; const bool lunar = sky.lunarOn;

  // left: the sky. Paths of today as dotted arcs (east left, west right), bodies where they are now
  const int hx0 = x + 34, hx1 = x + half - 28, horizon = y + 118, top = y + 56;
  auto skyX = [&](float az) { return hx0 + (hx1 - hx0) * (std::max(45.f, std::min(315.f, az)) - 45.f) / 270.f; };
  auto skyY = [&](float alt) { return horizon - (horizon - top) * std::min(alt, 80.f) / 80.f; };
  span(hx0 - 6, horizon, hx1 - hx0 + 12, FAINT, 120);
  text(x + 14, horizon - FONT_CAPTION.height / 2, "동", FAINT, FONT_CAPTION);
  text(hx1 + 8, horizon - FONT_CAPTION.height / 2, "서", FAINT, FONT_CAPTION);
  // One whole pass per body (from its rise to its set): the pass it is on now, else the next one.
  // The times under the chart are that pass's rise and set ("+1" when on the next day).
  const SkyPass& sunP = passFor(false, localMidnight(t) + 12 * 3600, lat, lon);   // today's sun
  const SkyPass& moonP = passFor(true, t, lat, lon);
  auto drawPass = [&](const SkyPass& p, uint16_t c) {
    if(!p.valid) return;
    for(int i = 0; i < PASS_POINTS; ++i) if(p.alt[i] >= 0) plot(int(skyX(p.az[i])), int(skyY(p.alt[i])), c, 150);
  };
  drawPass(sunP, WARN);
  drawPass(moonP, MUTED);
  const time_t sunRise = sunP.valid ? sunP.rise : 0, sunSet = sunP.valid ? sunP.set : 0;
  const time_t moonRise = moonP.valid ? moonP.rise : 0, moonSet = moonP.valid ? moonP.set : 0;
  // planets above the horizon, faded in and out with the darkness of the sky: the sun's depth
  // below the horizon (0 at the horizon .. 1 at -12 degrees) or, during a solar eclipse, how
  // much of the sun is hidden (0 at half .. 1 at all). Brighter planets show up earlier.
  {
    auto ramp = [](float a, float b, float v) { float t = (v - a) / (b - a); t = t < 0 ? 0 : (t > 1 ? 1 : t); return t * t * (3 - 2 * t); };
    const float hidden = solar ? covered(cover.moonR, hypotf(cover.dx, cover.dy)) : 0.f;
    const float darkness = std::max(ramp(0, 12, -sunAlt), sunAlt > -1 ? ramp(0.5f, 1.f, hidden) : 0.f);
    static const char* const NAMES[PLANETS] = {"수", "금", "화", "목", "토"};
    static const uint16_t COLORS[PLANETS] = {rgb(0xB8B8B8), rgb(0xFFF4C8), rgb(0xFF8A5C), rgb(0xF2D9B0), rgb(0xE8C77A)};
    static const float BRIGHT[PLANETS] = {0.35f, 1.0f, 0.5f, 0.8f, 0.4f};   // Mercury .. Saturn, typical
    static const int ORDER[PLANETS] = {1, 3, 2, 4, 0};   // Venus, Jupiter, Mars, Saturn, Mercury
    int labelX[PLANETS], labelY[PLANETS], labels = 0;
    for(int k=0; k<PLANETS; ++k) {
      const int i = ORDER[k];
      if(sky.planetAlt[i] < 0) continue;
      const float start = 0.45f - 0.35f * BRIGHT[i];                        // Venus first, faint ones later
      const unsigned alpha = unsigned(256 * ramp(start, start + 0.3f, darkness));
      if(!alpha) continue;
      const float px = skyX(sky.planetAz[i]), py = skyY(sky.planetAlt[i]);
      // hidden behind the sun or the moon as drawn on the chart (disc + 3 px; the sun's glow too)
      auto behind = [&](float az, float alt, float r) { return alt >= 0 && hypotf(px - skyX(az), py - skyY(alt)) < r + 3; };
      if(behind(sunAz, sunAlt, solar ? 7.f : 11.f) || behind(moonAz, moonAlt, 7.f)) continue;
      disc(px, py, i == 1 || i == 3 ? 3.2f : 2.5f, COLORS[i], alpha);
      const int lx = int(px) + 4, ly = int(py) - FONT_CAPTION.height + 4;
      bool clear = true;
      for(int j=0; j<labels; ++j) if(abs(lx - labelX[j]) < 22 && abs(ly - labelY[j]) < 20) clear = false;
      if(!clear) continue;   // two planets close together: one label
      labelX[labels] = lx; labelY[labels] = ly; ++labels;
      text(lx, ly, NAMES[i], COLORS[i], FONT_CAPTION, alpha);   // label fades too
    }
  }
  if(moonAlt >= 0) moonDisc(skyX(moonAz), skyY(moonAlt), 7, age, WX_MOON, WX_MOON_DARK, 200, lunar ? &sh : nullptr);
  if(sunAlt >= 0) {
    if(!solar) disc(skyX(sunAz), skyY(sunAlt), 11, WX_SUN, 40);
    sunDisc(skyX(sunAz), skyY(sunAlt), 7, WX_SUN, solar ? &cover : nullptr);
  }
  char line[48];
  snprintf(line, sizeof(line), "해 %d° · 달 %d°", int(lroundf(sunAlt)), int(lroundf(moonAlt)));
  centerText(x + 8, horizon + 8, half - 16, line, MUTED, FONT_CAPTION);
  riseSetRow(x + 22, y + h - 32, sunRise, sunSet, WARN, HEAT, t, x + half - 6);

  // right: one big body. An eclipse in progress first, then the sun while it is up, else the moon
  const bool showSun = solar || (!(lunar && moonAlt > -1) && sunAlt >= 0);
  const int bx = x + half + 50, by = y + 96, br = 32;
  const int tx = bx + br + 16;
  if(showSun) {
    if(!solar) disc(bx, by, br + 10, WX_SUN, 36);       // soft glow (not while eclipsed)
    sunDisc(bx, by, br, WX_SUN, solar ? &cover : nullptr);
    text(tx, y + 62, "태양", TEXT, FONT_CAPTION);
    if(solar) {
      const float hidden = covered(cover.moonR, hypotf(cover.dx, cover.dy));   // share of the sun's area
      snprintf(line, sizeof(line), "가림 %d%%", int(lroundf(hidden * 100)));
      text(tx, y + 88, line, WARN, FONT_CAPTION);
    }
    snprintf(line, sizeof(line), "고도 %d°", int(lroundf(sunAlt)));
    text(tx, y + 114, line, MUTED, FONT_CAPTION);
  } else {
    disc(bx, by, br + 9, WX_MOON, 16);
    moonDisc(bx, by, br, age, WX_MOON, WX_MOON_DARK, 200, lunar ? &sh : nullptr);
    text(tx, y + 62, lunar ? "월식" : moonPhaseName(age), lunar ? WARN : TEXT, FONT_CAPTION);
    // phase brightness is always 100% at a lunar eclipse: show the share inside the umbra instead
    if(lunar) {
      const float inUmbra = covered(sh.umbraR, hypotf(sh.dx, sh.dy));
      if(inUmbra > 0.005f) snprintf(line, sizeof(line), "가림 %d%%", int(lroundf(inUmbra * 100)));
      else snprintf(line, sizeof(line), "반영 속");
    } else snprintf(line, sizeof(line), "밝기 %d%%", int(lroundf(illum * 100)));
    text(tx, y + 88, line, lunar ? WARN : MUTED, FONT_CAPTION);
    snprintf(line, sizeof(line), "고도 %d°", int(lroundf(moonAlt)));   // below the horizon: negative, dimmed
    text(tx, y + 114, line, moonAlt >= 0 ? MUTED : FAINT, FONT_CAPTION);
  }
  riseSetRow(x + half + 14, y + h - 32, moonRise, moonSet, MUTED, FAINT, t, x + w - 10);
}

void drawWeather() {
  if(!weather.valid) {   // no forecast (yet): the sky does not depend on it
    glass(224, 126, 380, 196, 26);
    iconCenter(ICON_CLOUD_SUN, S56, 414, 200, FAINT);
    centerText(224, 248, 380, "날씨 정보 없음", MUTED);
    if(skyReady()) drawSunMoon(618, 126, 382, 196);
    else { glass(618, 126, 382, 196, 26); centerText(618, 210, 382, "시간·위치 확인 중", FAINT); }
    glass(224, 336, 776, 204, 22);
    centerText(224, 424, 776, weatherStatusText(), MUTED);
    return;
  }
  struct tm now;
  const bool timeOk = localNow(now);
  // current conditions
  glass(224, 126, 380, 196, 26);
  drawWeatherIcon(weather.code, weather.isDay, 284, 188, S80, twilightNow());
  char t[16]; snprintf(t, sizeof(t), "%d°", int(lroundf(weather.temp)));
  text(332, 146, t, TEXT, FONT_DISPLAY);
  text(332, 200, conditionText(), TEXT);
  char line[128];   // footer: place + age + " · 갱신 실패" (Hangul is 3 bytes a character)
  const int today0 = todayIndex();
  const WeatherDay& today = weather.days[today0];
  snprintf(line, sizeof(line), "최고 %d° · 최저 %d° · 체감 %d°", today.tmax, today.tmin, int(lroundf(weather.feels)));
  text(248, 248, line, MUTED, FONT_CAPTION);
  icon(ICON_DROP, S24, 248, 280, MUTED);
  snprintf(line, sizeof(line), "%u%%", weather.humidity); text(276, 280, line, TEXT, FONT_CAPTION);
  icon(ICON_WIND, S24, 344, 280, MUTED);
  snprintf(line, sizeof(line), "%.1fm/s", weather.wind); text(372, 280, line, TEXT, FONT_CAPTION);
  icon(ICON_SUN, S24, 470, 280, MUTED);
  if(today.uv == 255) snprintf(line, sizeof(line), "UV --"); else snprintf(line, sizeof(line), "UV %u", today.uv);
  text(498, 280, line, TEXT, FONT_CAPTION);

  if(skyReady()) drawSunMoon(618, 126, 382, 196);
  else { glass(618, 126, 382, 196, 26); centerText(618, 210, 382, "시간·위치 확인 중", FAINT); }

  // hourly: next 12 hours
  glass(224, 336, 776, 98, 22);
  const int startHour = today0 * 24 + (timeOk ? now.tm_hour : 0);
  for(int i=0; i<12; ++i) {
    const int hIndex = startHour + i;
    if(hIndex >= WX_HOURS) break;
    const WeatherHour& wh = weather.hours[hIndex];
    const int cx = 236 + i*63;
    char hh[8];
    if(i == 0) snprintf(hh, sizeof(hh), "지금"); else snprintf(hh, sizeof(hh), "%d시", hIndex % 24);
    centerText(cx, 344, 56, hh, i ? MUTED : TEXT, FONT_CAPTION);
    drawWeatherIcon(wh.code, isDayHour(hIndex % 24), cx + 28, 384, S32, i ? twilightAt((hIndex % 24)*60 + 30) : twilightNow());
    char tt[8]; snprintf(tt, sizeof(tt), "%d°", wh.temp);
    centerText(cx, 400, 56, tt, TEXT, FONT_BODY);
  }

  // weekly
  glass(224, 446, 776, 94, 22);
  for(int i=0; i + today0 < WX_DAYS; ++i) {
    const WeatherDay& d = weather.days[i + today0];
    const int cx = 232 + i*110;
    char dn[16];
    if(i == 0) snprintf(dn, sizeof(dn), "오늘"); else snprintf(dn, sizeof(dn), "%s %d", WEEKDAYS[d.weekday], d.day);
    centerText(cx, 452, 100, dn, i ? (d.weekday == 0 ? DANGER : MUTED) : TEXT, FONT_CAPTION);
    drawWeatherIcon(d.code, true, cx + 28, 492, S32);
    char tt[8];
    snprintf(tt, sizeof(tt), "%d°", d.tmax); text(cx + 54, 476, tt, TEXT, FONT_CAPTION);
    snprintf(tt, sizeof(tt), "%d°", d.tmin); text(cx + 54, 500, tt, MUTED, FONT_CAPTION);
    if(d.pop >= 30) { char pp[8]; snprintf(pp, sizeof(pp), "%u%%", d.pop); centerText(cx + 4, 512, 48, pp, rgb(0x7DD3FC), FONT_CAPTION); }
  }
  const uint32_t age = (millis() - weather.fetchedAt) / 60000;
  char ago[24];
  if(age < 60) snprintf(ago, sizeof(ago), "%lu분 전", (unsigned long)age);
  else if(age < 48 * 60) snprintf(ago, sizeof(ago), "%lu시간 전", (unsigned long)(age / 60));
  else snprintf(ago, sizeof(ago), "%lu일 전", (unsigned long)(age / 1440));
  snprintf(line, sizeof(line), "%s · Open-Meteo · %s 갱신%s", weather.place, ago, *weatherError() ? " · 갱신 실패" : "");
  fitText(224, 554, 780, line, FAINT, textFont());   // has the looked-up place name: any Hangul syllable
}

// ---------- location picker (map) ----------
int pickerMissing = 0;   // tiles not drawn yet (retried every 10 s by a redraw)
void pickerNormalize();
struct Picker { bool open = false, moved = false, waitIp = false; int zoom = 13; double cx = 0, cy = 0; uint32_t gen = 0;
                float startLa = 0, startLo = 0; } picker;   // the saved location it opened at (0, 0 = none)
// Keep the map centre inside the world: wrap east-west, clamp north-south (Mercator limit).
void pickerNormalize() {
  const double world = ldexp(256.0, picker.zoom);
  picker.cx = fmod(fmod(picker.cx, world) + world, world);
  picker.cy = std::min(world - 1, std::max(0.0, picker.cy));
}
void pickerCenter(double lat, double lon) {
  lat = std::min(85.0, std::max(-85.0, lat));   // log(tan) is infinite at the poles
  mapWorldPixel(lat, lon, picker.zoom, picker.cx, picker.cy);
  pickerNormalize();
}
void openPicker() {
  // The map (tile cache ~5 MB PSRAM, 24 KB internal stack, JPEG engine) starts the first time the picker opens, not
  // at boot: the picker is rarely used. Once started it stays (its tiles are reused).
  mapBegin();
  pickerTouchReset = true;   // the tap that opened the picker is still on the glass
  float la, lo; char name[8];
  weatherLocation(la, lo, name, sizeof(name));
  picker = Picker();
  // Starts at the saved location (user rule 2026-12-07: the location is shared with every panel, so OK without moving
  // must keep it). Only with nothing saved does it move to the IP estimate once that arrives ("IP 위치" still works).
  picker.open = true; picker.waitIp = false; picker.startLa = la; picker.startLo = lo;
  if(la == 0 && lo == 0) { la = 37.5665f; lo = 126.978f; picker.zoom = 11; picker.waitIp = true; }   // nothing known: Seoul, then IP
  pickerCenter(la, lo);
  weatherRequestIpLocation();
}
void pickerZoom(int d) {
  const int z = std::min(MAP_MAX_ZOOM, std::max(MAP_MIN_ZOOM, picker.zoom + d));
  if(z == picker.zoom) return;
  const double k = ldexp(1.0, z - picker.zoom);
  picker.cx *= k; picker.cy *= k; picker.zoom = z; pickerNormalize();
}
void drawSearch();
void drawKeyboard();
bool searchOpen();
void drawPicker() {
  picker.gen = mapGeneration();
  pickerMissing = mapDraw(frame, 0, 0, SCREEN_W, SCREEN_H, picker.cx, picker.cy, picker.zoom);
  // pin at the map centre
  circle(512, 303, 15, BLACK, 70);
  circle(512, 300, 15, WHITE);
  circle(512, 300, 11, ACCENT);
  circle(512, 300, 4, WHITE);
  if(searchOpen()) { drawSearch(); return; }
  glass(12, 12, 1000, 84, 24, 225);
  button(24, 26, 120, 56, "취소", WHITE, 34, TEXT);
  centerText(156, 22, 588, "위치 설정", TEXT, FONT_TITLE);
  double lat, lon;
  mapLatLon(picker.cx, picker.cy, picker.zoom, lat, lon);
  char line[72];
  snprintf(line, sizeof(line), "끌어서 이동 · 두 손가락으로 확대 · %.4f, %.4f", lat, lon);
  centerText(156, 62, 588, line, MUTED, FONT_CAPTION);
  button(756, 26, 112, 56, "검색", WHITE, 34, TEXT, ICON_SEARCH);
  button(880, 26, 120, 56, "OK", ACCENT, 256, ON_ACCENT, ICON_CHECK);
  for(int i=0; i<2; ++i) {
    const int cy = 452 + i*72;
    circle(968, cy, 30, GLASS, 215);
    shape(938, cy - 30, 60, 60, 30, WHITE, 40, 1.2f);
    iconCenter(i ? ICON_MINUS : ICON_PLUS, S32, 968, cy, TEXT);
  }
  float il, io;
  const bool ipReady = weatherIpLocation(il, io);
  button(24, 520, 160, 56, ipReady ? "IP 위치" : (weatherIpFailed() ? "IP 확인 실패" : "IP 확인 중"), GLASS, 215, ipReady ? TEXT : FAINT);
  button(196, 520, 160, 56, "현재 설정", GLASS, 215, TEXT);
  const char* err = mapError();
  snprintf(line, sizeof(line), "%s%s지도 © Esri", err, *err ? " · " : "");
  const int lw = textWidth(line, FONT_CAPTION);
  shape(1010 - lw - 16, 574, lw + 16, 24, 8, GLASS, 190);
  text(1010 - lw - 8, 576, line, *err ? WARN : MUTED, FONT_CAPTION);
}
// ---------- on-screen keyboard (location search) ----------
// Two-set Korean (두벌식) and QWERTY layouts with a fixed digit row. Keystrokes are kept
// as jamo / ASCII code points and composed into syllables on every change, so
// backspace removes one jamo at a time like a phone keyboard.
namespace hangul {
const char16_t CHO[] = u"ㄱㄲㄴㄷㄸㄹㅁㅂㅃㅅㅆㅇㅈㅉㅊㅋㅌㅍㅎ";
const char16_t JUNG[] = u"ㅏㅐㅑㅒㅓㅔㅕㅖㅗㅘㅙㅚㅛㅜㅝㅞㅟㅠㅡㅢㅣ";
const char16_t JONG[] = u" ㄱㄲㄳㄴㄵㄶㄷㄹㄺㄻㄼㄽㄾㄿㅀㅁㅂㅄㅅㅆㅇㅈㅊㅋㅌㅍㅎ";   // index 0 = none
struct Pair { char16_t a, b, ab; };
const Pair VOWELS[] = {{u'ㅗ',u'ㅏ',u'ㅘ'},{u'ㅗ',u'ㅐ',u'ㅙ'},{u'ㅗ',u'ㅣ',u'ㅚ'},{u'ㅜ',u'ㅓ',u'ㅝ'},{u'ㅜ',u'ㅔ',u'ㅞ'},{u'ㅜ',u'ㅣ',u'ㅟ'},{u'ㅡ',u'ㅣ',u'ㅢ'}};
const Pair FINALS[] = {{u'ㄱ',u'ㅅ',u'ㄳ'},{u'ㄴ',u'ㅈ',u'ㄵ'},{u'ㄴ',u'ㅎ',u'ㄶ'},{u'ㄹ',u'ㄱ',u'ㄺ'},{u'ㄹ',u'ㅁ',u'ㄻ'},{u'ㄹ',u'ㅂ',u'ㄼ'},
                       {u'ㄹ',u'ㅅ',u'ㄽ'},{u'ㄹ',u'ㅌ',u'ㄾ'},{u'ㄹ',u'ㅍ',u'ㄿ'},{u'ㄹ',u'ㅎ',u'ㅀ'},{u'ㅂ',u'ㅅ',u'ㅄ'}};
int indexOf(const char16_t* table, uint32_t c, int from = 0) {
  for(int i=from; table[i]; ++i) if(table[i] == c) return i;
  return -1;
}
uint32_t combine(const Pair* pairs, int n, uint32_t a, uint32_t b) {
  for(int i=0; i<n; ++i) if(pairs[i].a == a && pairs[i].b == b) return pairs[i].ab;
  return 0;
}
const Pair* split(uint32_t ab) {
  for(const Pair& p : FINALS) if(p.ab == ab) return &p;
  return nullptr;
}
void put(char*& o, char* end, uint32_t c) {
  if(c < 0x80) { if(o + 1 < end) *o++ = char(c); }
  else if(c < 0x800) { if(o + 2 < end) { *o++ = char(0xC0 | (c >> 6)); *o++ = char(0x80 | (c & 63)); } }
  else if(o + 3 < end) { *o++ = char(0xE0 | (c >> 12)); *o++ = char(0x80 | ((c >> 6) & 63)); *o++ = char(0x80 | (c & 63)); }
}
// Keystrokes -> UTF-8 text.
void compose(const uint32_t* keys, int n, char* out, size_t size) {
  char* o = out; char* end = out + size;
  int cho = -1, jung = -1, jong = 0;
  auto flush = [&]() {
    if(cho >= 0 && jung >= 0) put(o, end, 0xAC00 + (cho * 21 + jung) * 28 + jong);
    else if(cho >= 0) put(o, end, CHO[cho]);
    else if(jung >= 0) put(o, end, JUNG[jung]);
    cho = -1; jung = -1; jong = 0;
  };
  for(int i=0; i<n; ++i) {
    const uint32_t k = keys[i];
    const int c = indexOf(CHO, k), v = indexOf(JUNG, k);
    if(c >= 0) {                                     // consonant
      if(cho >= 0 && jung >= 0) {
        if(!jong) { const int j = indexOf(JONG, k, 1); if(j > 0) { jong = j; continue; } }
        else if(const uint32_t ab = combine(FINALS, 11, JONG[jong], k)) { jong = indexOf(JONG, ab, 1); continue; }
      }
      flush(); cho = c;
    } else if(v >= 0) {                              // vowel
      if(jong) {                                     // the final consonant moves to the next syllable
        uint32_t next = JONG[jong];
        if(const Pair* p = split(next)) { jong = indexOf(JONG, p->a, 1); next = p->b; } else jong = 0;
        flush(); cho = indexOf(CHO, next); jung = v;
      } else if(jung >= 0) {
        if(const uint32_t ab = combine(VOWELS, 7, JUNG[jung], k)) jung = indexOf(JUNG, ab);
        else { flush(); jung = v; }
      } else jung = v;
    } else { flush(); put(o, end, k); }
  }
  flush();
  *o = 0;
}
}

enum KeyCode : uint32_t { KEY_SHIFT = 1, KEY_BACK = 2, KEY_LANG = 3, KEY_SEARCH = 4 };
// sym: the symbol rows (Wi-Fi passwords). wifi: the Wi-Fi screen's layout (language key cycles ABC -> #+= -> 한글,
// "." instead of ",", "연결" instead of "검색"); kb.open is the location search only.
struct Keyboard { bool open = false, hangul = true, shift = false, sym = false, wifi = false; uint32_t keys[48]; int count = 0; } kb;
bool searchOpen() { return kb.open; }
PlaceResult results[4];
int resultCount = 0;
SearchState searchState = SEARCH_IDLE;
constexpr int KB_TOP = 276, KB_ROW = 62, KB_KEY_H = 54, KB_MARGIN = 12, KB_GAP = 8;
constexpr float KB_UNIT = (SCREEN_W - 2 * KB_MARGIN - 9 * KB_GAP) / 10.f;

// Calls f(label, code, x, y, w, h) for every key of the current layout.
template<class F> void forEachKey(F f) {
  static const char* const KO[2][3] = {{"ㅂㅈㄷㄱㅅㅛㅕㅑㅐㅔ", "ㅁㄴㅇㄹㅎㅗㅓㅏㅣ", "ㅋㅌㅊㅍㅠㅜㅡ"},
                                       {"ㅃㅉㄸㄲㅆㅛㅕㅑㅒㅖ", "ㅁㄴㅇㄹㅎㅗㅓㅏㅣ", "ㅋㅌㅊㅍㅠㅜㅡ"}};
  static const char* const EN[2][3] = {{"qwertyuiop", "asdfghjkl", "zxcvbnm"}, {"QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM"}};
  // Every printable ASCII symbol is on the two symbol pages (shift: the first row differs).
  static const char* const SYM[2][3] = {{"!@#$%^&*()", "-_=+/\\|:;", "'\"<>?,."}, {"~`[]{}!@#$", "-_=+/\\|:;", "'\"<>?,."}};
  const char* const* rows = kb.sym ? SYM[kb.shift] : kb.hangul ? KO[kb.shift] : EN[kb.shift];
  auto keyRow = [&](const char* chars, float x, int y) {
    while(*chars) {
      const char* start = chars;
      const uint32_t code = nextChar(chars);
      char label[8]; const size_t len = size_t(chars - start);
      memcpy(label, start, len); label[len] = 0;
      f(label, code, int(x), y, int(KB_UNIT), KB_KEY_H);
      x += KB_UNIT + KB_GAP;
    }
  };
  const float step = KB_UNIT + KB_GAP, wide = 1.5f * KB_UNIT + 0.5f * KB_GAP;
  keyRow("1234567890", KB_MARGIN, KB_TOP);
  keyRow(rows[0], KB_MARGIN, KB_TOP + KB_ROW);
  keyRow(rows[1], KB_MARGIN + step / 2, KB_TOP + 2 * KB_ROW);
  const int y3 = KB_TOP + 3 * KB_ROW, y4 = KB_TOP + 4 * KB_ROW;
  f("", KEY_SHIFT, KB_MARGIN, y3, int(wide), KB_KEY_H);
  keyRow(rows[2], KB_MARGIN + wide + KB_GAP, y3);
  f("", KEY_BACK, int(SCREEN_W - KB_MARGIN - wide), y3, int(wide), KB_KEY_H);
  const char* lang = !kb.wifi ? (kb.hangul ? "ABC" : "한글") : kb.sym ? "한글" : kb.hangul ? "ABC" : "#+=";
  f(lang, KEY_LANG, KB_MARGIN, y4, int(wide), KB_KEY_H);
  f("-", '-', int(KB_MARGIN + wide + KB_GAP), y4, int(KB_UNIT), KB_KEY_H);
  f("띄어쓰기", ' ', int(KB_MARGIN + wide + KB_GAP + step), y4, int(5 * KB_UNIT + 4 * KB_GAP), KB_KEY_H);
  if(kb.wifi) f(".", '.', int(KB_MARGIN + wide + KB_GAP + 6 * step), y4, int(KB_UNIT), KB_KEY_H);
  else f(",", ',', int(KB_MARGIN + wide + KB_GAP + 6 * step), y4, int(KB_UNIT), KB_KEY_H);
  f(kb.wifi ? "연결" : "검색", KEY_SEARCH, int(SCREEN_W - KB_MARGIN - wide), y4, int(wide), KB_KEY_H);
}

// Text cut to a width (".." when shortened).
void fitText(int x, int y, int w, const char* s, uint16_t c, const Font& f) {
  if(textWidth(s, f) <= w) { text(x, y, s, c, f); return; }
  char buf[128]; size_t n = 0;
  const char* p = s;
  while(*p) {
    const char* q = p; nextChar(q);
    if(n + size_t(q - p) + 3 > sizeof(buf)) break;
    char trial[128]; memcpy(trial, buf, n); memcpy(trial + n, p, q - p); memcpy(trial + n + (q - p), "..", 3);
    if(textWidth(trial, f) > w) break;
    memcpy(buf + n, p, q - p); n += q - p; p = q;
  }
  memcpy(buf + n, "..", 3);
  text(x, y, buf, c, f);
}

void drawSearch() {
  char query[160];
  hangul::compose(kb.keys, kb.count, query, sizeof(query));
  glass(12, 12, 1000, 84, 24, 230);
  button(24, 26, 120, 56, "닫기", WHITE, 34, TEXT);
  shape(156, 24, 712, 60, 16, WHITE, 36);
  shape(156, 24, 712, 60, 16, ACCENT, 200, 1.5f);
  icon(ICON_SEARCH, S24, 172, 42, MUTED);
  const Font& tf = textFont();
  if(*query) {
    const int room = 640;
    const char* shown = query;                            // drop leading characters until the end fits
    while(*shown && textWidth(shown, tf) > room) nextChar(shown);
    const int tw = textWidth(shown, tf);
    text(206, 54 - tf.height / 2, shown, TEXT, tf);
    shape(206 + tw + 2, 38, 2, 32, 1, ACCENT);
  } else {
    text(206, 54 - FONT_CAPTION.height / 2, "주소나 장소 이름 (예: 서울시청)", FAINT, FONT_CAPTION);
    shape(204, 38, 2, 32, 1, ACCENT);
  }
  button(880, 26, 120, 56, "검색", ACCENT, 256, ON_ACCENT, ICON_SEARCH);

  // results
  if(searchState != SEARCH_IDLE) {
    glass(12, 104, 1000, 164, 22, 230);
    if(searchState == SEARCH_BUSY) centerText(12, 172, 1000, "찾는 중", MUTED, FONT_CAPTION);
    else if(searchState == SEARCH_FAILED) centerText(12, 172, 1000, "검색 실패 (인터넷 연결 확인)", WARN, FONT_CAPTION);
    else if(!resultCount) centerText(12, 172, 1000, "결과가 없습니다", MUTED, FONT_CAPTION);
    for(int i=0; i<std::min(resultCount, 3); ++i) {
      const int ry = 108 + i * 52;
      if(i) divider(36, ry, 952);
      circle(48, ry + 26, 7, ACCENT);
      fitText(68, ry + 26 - tf.height / 2, 920, results[i].name, TEXT, tf);
    }
  }
  drawKeyboard();
}

// The keyboard: opaque, so its image depends only on the layout state; drawn once per state.
void drawKeyboard() {
  const int kbTop = KB_TOP - 12;
  const size_t kbBytes = size_t(SCREEN_H - kbTop) * SCREEN_W * 2;
  static uint16_t* kbImage = nullptr;
  static int kbState = -1;
  const int state = (kb.hangul ? 2 : 0) | (kb.shift ? 1 : 0) | (kb.sym ? 4 : 0) | (kb.wifi ? 8 : 0);
  if(kbImage && kbState == state) { memcpy(frame + kbTop * SCREEN_W, kbImage, kbBytes); return; }
  shape(0, kbTop, SCREEN_W, SCREEN_H - kbTop, 0, GLASS, 256);
  forEachKey([&](const char* label, uint32_t code, int x, int y, int w, int h) {
    const bool special = code < 32;
    const bool accent = code == KEY_SEARCH || (code == KEY_SHIFT && kb.shift);
    shape(x, y, w, h, 12, accent ? ACCENT : WHITE, accent ? 256 : (special ? 22 : 40));
    const uint16_t ink = accent ? ON_ACCENT : TEXT;
    if(code == KEY_SHIFT) iconCenter(ICON_SHIFT, S24, x + w/2, y + h/2, ink);
    else if(code == KEY_BACK) iconCenter(ICON_BACKSPACE, S32, x + w/2, y + h/2, ink);
    else if(code == KEY_SEARCH && kb.wifi) centerText(x, y + (h - FONT_BODY.height)/2, w, label, ink);
    else if(code == KEY_SEARCH) { iconCenter(ICON_SEARCH, S24, x + w/2 - 30, y + h/2, ink); text(x + w/2 - 12, y + (h - FONT_BODY.height)/2, label, ink); }
    else {   // jamo and letters large, the space and language keys small
      const Font& f = code == ' ' || code == KEY_LANG ? FONT_CAPTION : (code >= 0x3131 ? FONT_TITLE : FONT_BODY);
      centerText(x, y + (h - f.height) / 2, w, label, ink, f);
    }
  });
  if(!kbImage) kbImage = static_cast<uint16_t*>(heap_caps_malloc(kbBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if(kbImage) { memcpy(kbImage, frame + kbTop * SCREEN_W, kbBytes); kbState = state; }
}

void startSearch() {
  char query[160];
  hangul::compose(kb.keys, kb.count, query, sizeof(query));
  if(!*query) return;
  weatherSearch(query);
  searchState = SEARCH_BUSY; resultCount = 0;
}
void searchTap(int x, int y) {
  if(inside(x,y,24,26,120,56)) { flash(24,26,120,56); kb.open = false; return; }
  if(inside(x,y,880,26,120,56)) { flash(880,26,120,56); startSearch(); return; }
  if(searchState == SEARCH_DONE)
    for(int i=0; i<std::min(resultCount, 3); ++i)
      if(inside(x,y,12,108 + i*52,1000,52)) {
        flash(12, 108 + i*52, 1000, 52, 0);
        picker.zoom = 15;
        pickerCenter(results[i].lat, results[i].lon);
        picker.moved = true; picker.waitIp = false; kb.open = false;
        return;
      }
  forEachKey([&](const char*, uint32_t code, int kx, int ky, int w, int h) {
    if(!inside(x, y, kx, ky, w, h)) return;
    flash(kx, ky, w, h, 12);
    if(code == KEY_SHIFT) kb.shift = !kb.shift;
    else if(code == KEY_BACK) { if(kb.count) --kb.count; }
    else if(code == KEY_LANG) { kb.hangul = !kb.hangul; kb.shift = false; }
    else if(code == KEY_SEARCH) startSearch();
    else if(kb.count < int(sizeof(kb.keys) / sizeof(kb.keys[0]))) { kb.keys[kb.count++] = code; kb.shift = false; }
  });
}

bool insideCircle(int x,int y,int cx,int cy,int r);
void pickerTap(int x, int y) {
  if(kb.open) { searchTap(x, y); return; }
  if(inside(x,y,756,26,112,56)) { flash(756,26,112,56); kb.open = true; kb.wifi = kb.sym = false; return; }
  if(inside(x,y,24,26,120,56)) { flash(24,26,120,56); picker.open = false; return; }
  if(inside(x,y,880,26,120,56)) {
    // The map centre still on the location the picker opened at (within a pixel or so): change nothing. The centre is
    // only pixel-exact, so saving it would move the location a little and share that with every panel; and if another
    // panel's location arrived meanwhile, OK must not put the old one back.
    const float sla = picker.startLa, slo = picker.startLo;
    if(sla != 0 || slo != 0) {
      double sx, sy;
      mapWorldPixel(std::min(85.0, std::max(-85.0, double(sla))), slo, picker.zoom, sx, sy);
      const double world = ldexp(256.0, picker.zoom);
      double dx = fabs(picker.cx - sx); dx = std::min(dx, world - dx);
      if(dx < 1.5 && fabs(picker.cy - sy) < 1.5) { picker.open = false; return; }
    }
    double lat, lon;
    mapLatLon(picker.cx, picker.cy, picker.zoom, lat, lon);
    lon = fmod(fmod(lon + 180, 360) + 360, 360) - 180;
    weatherSetLocation(float(lat), float(lon));
    shareLocation(float(lat), float(lon));
    picker.open = false;
    return;
  }
  if(insideCircle(x,y,968,452,36)) { flash(938,422,60,60,30); pickerZoom(1); return; }
  if(insideCircle(x,y,968,524,36)) { flash(938,494,60,60,30); pickerZoom(-1); return; }
  if(inside(x,y,24,520,160,56)) {
    flash(24,520,160,56);
    float la, lo;
    if(weatherIpLocation(la, lo)) pickerCenter(la, lo);
    picker.moved = false;   // the answer may arrive later: let it move the map
    weatherRequestIpLocation(); picker.waitIp = true;
    return;
  }
  if(inside(x,y,196,520,160,56)) {
    flash(196,520,160,56);
    float la, lo; char name[8];
    weatherLocation(la, lo, name, sizeof(name));
    if(la != 0 || lo != 0) { pickerCenter(la, lo); picker.startLa = la; picker.startLo = lo; }   // OK here: no change
    picker.moved = true; picker.waitIp = false;
  }
}
void tap(int x,int y);
// Drag moves the map, two fingers zoom (one map level per 1.5x pinch, around the
// fingers' midpoint), a touch that does not move is a tap (sent on release).
void pickerZoomAt(int d, int mx, int my) {
  const int z = std::min(MAP_MAX_ZOOM, std::max(MAP_MIN_ZOOM, picker.zoom + d));
  if(z == picker.zoom) return;
  const double k = ldexp(1.0, z - picker.zoom), ox = mx - SCREEN_W / 2, oy = my - SCREEN_H / 2;
  picker.cx = (picker.cx + ox) * k - ox; picker.cy = (picker.cy + oy) * k - oy; picker.zoom = z; pickerNormalize();
}
void pickerTouch(int n, const uint16_t* xs, const uint16_t* ys) {
  static bool down = false, dragging = false, pinched = false;
  static int sx, sy; static double scx, scy, pinchStart; static uint32_t lastSeen;
  static bool ignoring = false, cancelled = false;
  if(pickerTouchReset) { pickerTouchReset = false; down = dragging = pinched = false; ignoring = n > 0; }
  if(ignoring) { if(n == 0 || (n < 0 && millis() - lastSeen > 400)) ignoring = false; else { if(n > 0) lastSeen = millis(); return; } }
  if(n >= 2) { lastSeen = millis(); if(kb.open) { down = pinched = true; return; } }   // no tap from a two-finger touch
  if(n >= 2 && !kb.open) {
    const double dist = hypot(double(xs[0]) - xs[1], double(ys[0]) - ys[1]);
    const int mx = (xs[0] + xs[1]) / 2, my = (ys[0] + ys[1]) / 2;
    if(!pinched) { pinched = true; down = true; dragging = true; pinchStart = std::max(dist, 20.0); return; }
    if(dist > pinchStart * 1.5) { pickerZoomAt(1, mx, my); pinchStart = dist; dirty = true; }
    else if(dist < pinchStart / 1.5) { pickerZoomAt(-1, mx, my); pinchStart = dist; dirty = true; }
    picker.moved = true; picker.waitIp = false;
  } else if(n == 1) {
    lastSeen = millis();
    const int x = xs[0], y = ys[0];
    if(pinched) return;                                   // one finger left after a pinch: wait for release
    if(!down) { down = true; dragging = false; cancelled = false; sx = x; sy = y; scx = picker.cx; scy = picker.cy; return; }
    if(!dragging && abs(x - sx) + abs(y - sy) > 12) {
      if(!kb.open && sy > 100) dragging = true;
      else cancelled = true;                              // slid off a button or key
    }
    if(dragging) {
      picker.cx = scx - (x - sx); picker.cy = scy - (y - sy); pickerNormalize();
      picker.moved = true; picker.waitIp = false; dirty = true;
    }
  } else if(down && (n == 0 || millis() - lastSeen > 400)) {
    down = false;
    if(!dragging && !pinched && !cancelled) tap(sx, sy);
    cancelled = false;
    pinched = false;
  }
}

// ---------- Wi-Fi settings screen ----------
// One screen: the network name is a dropdown of the networks found nearby (strongest first, scanned when the screen
// opens and on "다시 찾기"; its last item "직접 입력" types a hidden network's name), then the password and 연결.
// The link task tries the new network and keeps the old one until the new one gets an address (WIFI_TRY_MS); if it
// does not, it goes back to the old one. The password is drawn only with "보기" on and is cleared from the screen
// state as soon as it is handed over.
struct WifiScreen {
  bool open = false, drop = false, manual = false, show = false;
  int field = 1;                      // 0 network name (typed: manual), 1 password
  uint32_t keys[2][64] = {}; int count[2] = {0, 0};
  char picked[33] = "";               // the network picked from the dropdown, as found
  char note[96] = ""; bool noteWarn = false;   // input check message; the change result comes from wifiSetup()
  uint32_t sig = 0;                   // the wifiSetup() state drawn last
} ws;
constexpr int WS_DROP_Y = 268, WS_DROP_H = 46, WS_DROP_ROWS = 6;   // dropdown rows over the keyboard: 6 networks + 직접 입력
constexpr int WS_NAME_X = 156, WS_NAME_Y = 116, WS_NAME_W = 844, WS_FIELD_H = 60;
constexpr int WS_PASS_X = 156, WS_PASS_Y = 186, WS_PASS_W = 600;

uint32_t wifiSignature(const WifiSetup& s) {
  uint32_t h = 2166136261u;
  auto mix = [&](uint32_t v) { h = (h ^ v) * 16777619u; };
  mix(s.scanSeq); mix(s.scanning); mix(s.connected); mix(s.fromSettings); mix(s.change); mix(s.reason);
  for(const char* p = s.ssid; *p; ++p) mix(uint8_t(*p));
  return h;
}
void wifiText(int field, char* out, size_t size) {
  if(field == 0 && !ws.manual) { snprintf(out, size, "%s", ws.picked); return; }
  hangul::compose(ws.keys[field], ws.count[field], out, size);
}
void wifiClearKeys() { memset(ws.keys, 0, sizeof(ws.keys)); ws.count[0] = ws.count[1] = 0; }
void wifiOpen() {
  wifiClearKeys();
  const WifiSetup s = wifiSetup();
  snprintf(ws.picked, sizeof(ws.picked), "%s", s.ssid);   // the network in use, until another is picked
  ws.open = true; ws.drop = s.wifi; ws.manual = false; ws.show = false; ws.field = 1; ws.note[0] = 0; ws.sig = 0;
  kb.wifi = true; kb.sym = false; kb.shift = false; kb.hangul = false;
  wifiScan();
}
void wifiClose() { wifiClearKeys(); ws.picked[0] = 0; ws.open = ws.drop = false; kb.wifi = false; }
const char* wifiReasonText(uint8_t r) {
  switch(r) {
    case 2: case 15: case 202: case 204: return "비밀번호를 확인하세요";
    case 201: return "네트워크를 찾지 못했습니다";
    case 0: return "주소를 받지 못했습니다";
    default: return "연결하지 못했습니다";
  }
}
// The change in progress or its result ("" none).
void wifiChangeLine(const WifiSetup& s, char* out, size_t size, uint16_t& ink) {
  ink = MUTED; *out = 0;
  if(s.change == WIFI_CHANGE_TRYING) snprintf(out, size, "%s 연결 중 (최대 %lu초)", s.changeSsid, (unsigned long)(WIFI_TRY_MS / 1000));
  else if(s.change == WIFI_CHANGE_OK) { snprintf(out, size, "%s 연결됨 · 저장했습니다", s.changeSsid); ink = ACCENT; }
  else if(s.change == WIFI_CHANGE_FAILED) { snprintf(out, size, "%s: %s · 이전 네트워크로 돌아갑니다", s.changeSsid, wifiReasonText(s.reason)); ink = WARN; }
  else if(s.change == WIFI_CHANGE_RESTART) { snprintf(out, size, "다시 시작하면 기본 설정(빌드)의 Wi-Fi를 씁니다"); ink = WARN; }
}
void wifiBars(int x, int y, int rssi, uint16_t c) {   // 4 bars, 33 x 26
  const int level = rssi >= -55 ? 4 : rssi >= -67 ? 3 : rssi >= -75 ? 2 : 1;
  for(int i = 0; i < 4; ++i) {
    const int h = 8 + i * 6;
    shape(x + i * 9, y + 26 - h, 6, h, 2, i < level ? c : WHITE, i < level ? 256 : 40);
  }
}
void drawWifiField(int x, int y, int w, int h, int field, const char* hint, bool dropdown) {
  const bool active = ws.field == field && (field == 1 || ws.manual) && !ws.drop;
  shape(x, y, w, h, 16, WHITE, 36);
  if(active || (dropdown && ws.drop)) shape(x, y, w, h, 16, ACCENT, 200, 1.5f);
  char t[160];
  wifiText(field, t, sizeof(t));
  if(field == 1 && !ws.show) { const size_t n = strlen(t); memset(t, '*', n); }
  const Font& tf = textFont();
  const int room = w - (dropdown ? 80 : 40);
  if(*t) {
    const char* shown = t;                           // typing: drop leading characters until the end fits
    if(active) while(*shown && textWidth(shown, tf) > room) nextChar(shown);
    if(active) {
      text(x + 18, y + h / 2 - tf.height / 2, shown, TEXT, tf);
      shape(x + 18 + textWidth(shown, tf) + 2, y + 14, 2, h - 28, 1, ACCENT);
    } else fitText(x + 18, y + h / 2 - tf.height / 2, room, t, TEXT, tf);
  } else {
    text(x + 18, y + h / 2 - FONT_CAPTION.height / 2, hint, FAINT, FONT_CAPTION);
    if(active) shape(x + 16, y + 14, 2, h - 28, 1, ACCENT);
  }
  if(dropdown) iconCenter(ws.drop ? ICON_UP : ICON_DOWN, S24, x + w - 32, y + h / 2, MUTED);
}
void drawWifiDrop(const WifiSetup& s) {   // over the keyboard area, opaque
  shape(0, WS_DROP_Y - 8, SCREEN_W, SCREEN_H - WS_DROP_Y + 8, 0, GLASS, 256);
  const Font& tf = textFont();
  char line[64];
  const int rows = std::min(s.count, WS_DROP_ROWS);
  for(int i = 0; i < rows; ++i) {
    const WifiNet& n = s.nets[i];
    const int ry = WS_DROP_Y + i * WS_DROP_H;
    if(i) divider(36, ry, 952);
    const bool chosen = !ws.manual && !strcmp(n.ssid, ws.picked);
    if(chosen) shape(12, ry + 2, 1000, WS_DROP_H - 4, 12, ACCENT, 40);
    wifiBars(40, ry + WS_DROP_H / 2 - 13, n.rssi, chosen ? ACCENT : TEXT);
    fitText(96, ry + WS_DROP_H / 2 - tf.height / 2, 600, n.ssid, chosen ? ACCENT : TEXT, tf);
    snprintf(line, sizeof(line), "%s%s%d dBm", !strcmp(n.ssid, s.ssid) && s.connected ? "연결됨 · " : "",
             n.open ? "암호 없음 · " : "", int(n.rssi));
    rightText(988, ry + WS_DROP_H / 2 - FONT_CAPTION.height / 2, line, MUTED, FONT_CAPTION);
  }
  const int ry = WS_DROP_Y + rows * WS_DROP_H;
  if(rows) divider(36, ry, 952);
  if(s.scanning) centerText(12, ry + WS_DROP_H / 2 - FONT_CAPTION.height / 2, 1000, "주변 네트워크 찾는 중", MUTED, FONT_CAPTION);
  else {
    if(!rows) centerText(12, ry + WS_DROP_H + 16, 1000, "찾은 네트워크가 없습니다", MUTED, FONT_CAPTION);   // under 직접 입력
    text(96, ry + WS_DROP_H / 2 - FONT_BODY.height / 2, "직접 입력 (숨긴 네트워크)", ws.manual ? ACCENT : TEXT);
  }
}
void drawWifi() {
  const WifiSetup s = wifiSetup();
  ws.sig = wifiSignature(s);
  glassBegin(background ? background : BG_IMAGE, PAGE_COUNT);   // its own glass cache (pages use 0..PAGE_COUNT-1)
  char line[128]; uint16_t ink;
  const bool busy = s.change == WIFI_CHANGE_TRYING;
  glass(12, 12, 1000, 84, 24, 230);
  button(24, 26, 120, 56, "닫기", WHITE, 34, TEXT);
  centerText(156, 22, 672, "Wi-Fi", TEXT, FONT_TITLE);
  // Second line: an input message, else the change in progress / its result, else the connection.
  if(*ws.note) { snprintf(line, sizeof(line), "%s", ws.note); ink = ws.noteWarn ? WARN : MUTED; }
  else wifiChangeLine(s, line, sizeof(line), ink);
  if(!*line) {
    if(!s.wifi) snprintf(line, sizeof(line), "유선(이더넷) 연결 사용 중");
    else snprintf(line, sizeof(line), "%s %s · %s", s.connected ? "연결됨" : "연결 안 됨", s.ssid,
                  s.fromSettings ? "이 화면에서 저장한 설정" : "기본 설정(빌드)");
    ink = s.connected || !s.wifi ? MUTED : WARN;
  }
  centerText(156, 62, 672, line, ink, FONT_CAPTION);
  if(s.change == WIFI_CHANGE_RESTART) button(840, 26, 160, 56, "다시 시작", WARN, 256, ON_WARN);
  else if(s.fromSettings) button(840, 26, 160, 56, "기본 설정", WHITE, 34, busy ? FAINT : TEXT);
  if(!s.wifi) {
    glass(12, 104, 1000, 152, 24, 230);
    centerText(12, 170, 1000, "이 패널은 유선으로 연결되어 있어 Wi-Fi를 바꾸지 않습니다", MUTED, FONT_CAPTION);
    if(!glassEnd()) drawWifi();   // the cached cards did not match: once more with real glass
    return;
  }
  glass(12, 104, 1000, 152, 24, 230);
  button(24, WS_NAME_Y, 120, WS_FIELD_H, s.scanning ? "찾는 중" : "다시 찾기", WHITE, 34, s.scanning || busy ? FAINT : TEXT);
  drawWifiField(WS_NAME_X, WS_NAME_Y, WS_NAME_W, WS_FIELD_H, 0, ws.manual ? "네트워크 이름 (SSID)" : "네트워크 선택", true);
  button(24, WS_PASS_Y, 120, WS_FIELD_H, ws.show ? "가리기" : "보기", WHITE, 34, TEXT);
  drawWifiField(WS_PASS_X, WS_PASS_Y, WS_PASS_W, WS_FIELD_H, 1, "비밀번호 (8~63자, 암호 없으면 비움)", false);
  button(768, WS_PASS_Y, 232, WS_FIELD_H, "연결", busy ? GLASS : ACCENT, 256, busy ? FAINT : ON_ACCENT);
  if(!glassEnd()) { drawWifi(); return; }   // the cached cards did not match: once more with real glass
  if(ws.drop) drawWifiDrop(s); else drawKeyboard();
}
// Checks what was typed and hands it to the link task. false: a message says why.
bool wifiConnect() {
  char ssid[160], pass[160];
  wifiText(0, ssid, sizeof(ssid)); wifiText(1, pass, sizeof(pass));
  const size_t n = strlen(ssid), p = strlen(pass);
  bool ascii = true, hex = p == 64;
  for(size_t i = 0; i < p; ++i) { if(pass[i] < 0x20 || pass[i] > 0x7E) ascii = false; if(!isxdigit((unsigned char)pass[i])) hex = false; }
  const char* why = !n ? "네트워크를 고르거나 이름을 입력하세요" : n > 32 ? "네트워크 이름이 너무 깁니다 (32바이트)" :
                    !ascii ? "비밀번호에는 영문·숫자·기호만 씁니다" :
                    (p && p < 8) ? "비밀번호는 8자 이상입니다" : (p > 63 && !hex) ? "비밀번호는 63자 이하입니다" : nullptr;
  const bool ok = !why && wifiUse(ssid, pass);
  memset(pass, 0, sizeof(pass));
  if(!ok) { snprintf(ws.note, sizeof(ws.note), "%s", why ? why : "다른 연결을 시도하는 중입니다"); ws.noteWarn = true; return false; }
  memset(ws.keys[1], 0, sizeof(ws.keys[1])); ws.count[1] = 0;   // the password leaves the screen state
  ws.note[0] = 0;
  return true;
}
void wifiTap(int x, int y) {
  const WifiSetup s = wifiSetup();
  const bool busy = s.change == WIFI_CHANGE_TRYING;
  if(inside(x,y,24,26,120,56)) { flash(24,26,120,56); wifiClose(); return; }
  if(s.change == WIFI_CHANGE_RESTART && inside(x,y,840,26,160,56)) ESP.restart();
  if(s.fromSettings && inside(x,y,840,26,160,56)) { if(!busy) { flash(840,26,160,56); wifiForget(); } return; }
  if(!s.wifi) return;
  ws.note[0] = 0;
  if(inside(x,y,24,WS_NAME_Y,120,WS_FIELD_H)) {   // 다시 찾기: the list shows the new results
    if(!s.scanning && !busy) { flash(24,WS_NAME_Y,120,WS_FIELD_H); wifiScan(); ws.drop = true; }
    return;
  }
  if(inside(x,y,WS_NAME_X,WS_NAME_Y,WS_NAME_W,WS_FIELD_H)) {
    // A typed name: the field takes the keyboard, its arrow opens the list. A picked one: the field opens the list.
    if(ws.manual && x < WS_NAME_X + WS_NAME_W - 72) { ws.field = 0; ws.drop = false; }
    else ws.drop = !ws.drop;
    return;
  }
  if(inside(x,y,24,WS_PASS_Y,120,WS_FIELD_H)) { flash(24,WS_PASS_Y,120,WS_FIELD_H); ws.show = !ws.show; return; }
  if(inside(x,y,WS_PASS_X,WS_PASS_Y,WS_PASS_W,WS_FIELD_H)) { ws.field = 1; ws.drop = false; return; }
  if(inside(x,y,768,WS_PASS_Y,232,WS_FIELD_H)) { if(!busy) { flash(768,WS_PASS_Y,232,WS_FIELD_H); wifiConnect(); } return; }
  if(ws.drop) {
    const int rows = std::min(s.count, WS_DROP_ROWS);
    for(int i = 0; i <= rows; ++i) {
      const int ry = WS_DROP_Y + i * WS_DROP_H;
      if(!inside(x, y, 12, ry, 1000, WS_DROP_H)) continue;
      if(i == rows && s.scanning) return;
      flash(12, ry, 1000, WS_DROP_H, 12);
      if(i < rows) {   // a network: its password next (an open one: 연결 with it empty)
        snprintf(ws.picked, sizeof(ws.picked), "%s", s.nets[i].ssid);
        ws.manual = false; ws.field = 1;
      } else {         // 직접 입력
        ws.manual = true; ws.field = 0; ws.picked[0] = 0;
      }
      memset(ws.keys[1], 0, sizeof(ws.keys[1])); ws.count[1] = 0;   // a password belongs to its network
      ws.drop = false;
      return;
    }
    return;
  }
  forEachKey([&](const char*, uint32_t code, int kx, int ky, int w, int h) {
    if(!inside(x, y, kx, ky, w, h)) return;
    flash(kx, ky, w, h, 12);
    const int f = ws.field;
    if(code == KEY_SHIFT) kb.shift = !kb.shift;
    else if(code == KEY_LANG) {   // ABC -> #+= -> 한글 -> ABC
      if(kb.sym) { kb.sym = false; kb.hangul = true; } else if(kb.hangul) kb.hangul = false; else kb.sym = true;
      kb.shift = false;
    } else if(code == KEY_SEARCH) { if(!busy) wifiConnect(); }
    else if(code == KEY_BACK) { if(ws.count[f]) --ws.count[f]; }
    else if(ws.count[f] < 64) { ws.keys[f][ws.count[f]++] = code; if(!kb.sym) kb.shift = false; }
  });
}

void roundButton(int cx,int cy,int r,IconId id) {
  circle(cx, cy, r, WHITE, 34);
  iconCenter(id, S32, cx, cy, TEXT);
}

// Control cards: all the same size (smaller than the boiler cards), 3 x 3 grid.
constexpr int CARD_W = 249, CARD_H = 124, CARD_GAP = 14, CARD_COLS = 3, CARD_ROWS = 3;

// Boiler room cards: power switch, current temperature, set temperature -/+.
constexpr int ROOM_W = 380, ROOM_H = 190;
int roomX(int i) { return 224 + (i%2)*396; }
int roomY(int i) { return 126 + (i/2)*204; }

void drawBoiler() {
  for(int i=0; i<ROOM_COUNT; ++i) {
    const int x = roomX(i), y = roomY(i), w = ROOM_W;
    const RoomView& r = rooms[i];
    glass(x, y, w, ROOM_H, 26);
    text(x+24, y+18, roomNames[i], TEXT);
    char status[32]; uint16_t statusColor = r.known ? (r.on ? HEAT : MUTED) : FAINT;
    snprintf(status, sizeof(status), "%s", !r.known ? "미확인" : (r.on ? "난방 중" : "꺼짐"));
    commandStatus(commandFor(CMD_HEAT_POWER, i + 1, CMD_HEAT_SET), status, sizeof(status), statusColor, nullptr);
    text(x+24, y+48, status, statusColor, FONT_CAPTION);
    // power switch
    const int sx = x + w - 24 - 72, sy = y + 18;
    int onNow = r.on; requested(CMD_HEAT_POWER, uint8_t(i + 1), onNow);
    if(r.known) {
      shape(sx, sy, 72, 40, 20, onNow ? HEAT : WHITE, onNow ? 256 : 44);
      circle(onNow ? sx+52 : sx+20, sy+20, 15, onNow ? WHITE : MUTED);
    } else shape(sx, sy, 72, 40, 20, WHITE, 20);
    // current temperature
    char cur[16]; formatDegrees(cur, sizeof(cur), r, false);
    text(x+24, y+90, "현재", FAINT, FONT_CAPTION);
    text(x+22, y+116, cur, r.known ? TEXT : FAINT, FONT_DISPLAY);
    // set temperature with -/+
    char set[16]; formatDegrees(set, sizeof(set), r, true);
    int want = r.set;
    const bool changing = r.known && requested(CMD_HEAT_SET, uint8_t(i + 1), want) && want != r.set;
    if(changing) snprintf(set, sizeof(set), "%d°", want);   // asked for, not reported by the bus yet
    centerText(x+w-150, y+90, 108, changing ? "설정 중" : "설정", changing ? ACCENT : FAINT, FONT_CAPTION);
    centerText(x+w-150, y+122, 108, set, changing ? ACCENT : (r.known ? TEXT : FAINT), FONT_TITLE);
    if(r.known) {
      circle(x+w-172, y+140, 22, WHITE, 34); iconCenter(ICON_MINUS, S24, x+w-172, y+140, TEXT);
      circle(x+w-46, y+140, 22, WHITE, 34); iconCenter(ICON_PLUS, S24, x+w-46, y+140, TEXT);
    }
  }
  char note[128];
  if(demo) snprintf(note, sizeof(note), "체험 모드: 예시 값입니다");
  else if(wallpadLive()) snprintf(note, sizeof(note), "월패드에서 읽은 값 · 켜기/끄기와 설정 온도를 바꿀 수 있습니다");
  else if(wallpad.viaLancap) snprintf(note, sizeof(note), "%s · LANcap RS485", wallpadStatusText());
  else snprintf(note, sizeof(note), "%s · EW11 %s", wallpadStatusText(), WALLPAD_HOST);
  text(224, 548, note, demo ? WARN : FAINT, FONT_CAPTION);
}

bool boilerTap(int x,int y) {
  for(int i=0; i<ROOM_COUNT; ++i) {
    const int rx = roomX(i), ry = roomY(i), w = ROOM_W;
    if(!inside(x, y, rx, ry, w, ROOM_H)) continue;
    const RoomView& r = rooms[i];
    if(!r.known) return true;
    const uint8_t group = uint8_t(i + 1);
    if(inside(x, y, rx+w-24-72-12, ry+6, 96, 64)) {                  // power switch
      flash(rx+w-24-72, ry+18, 72, 40, 20);
      int on = r.on; requested(CMD_HEAT_POWER, group, on);
      if(demo && demoRoomsPtr) demoRoomsPtr[i].on = !r.on; else sent(wallpadHeatingPower(group, !on));
    } else if(inside(x, y, rx+w-172-32, ry+108, 64, 64) || inside(x, y, rx+w-46-32, ry+108, 64, 64)) {   // set -1 / +1
      const bool up = x >= rx+w-46-32;
      flash(up ? rx+w-68 : rx+w-194, ry+118, 44, 44, 22);
      int base = r.set; requested(CMD_HEAT_SET, group, base);   // keeps counting from the last tap
      const int t = std::min(30, std::max(10, base + (up ? 1 : -1)));
      if(demo && demoRoomsPtr) demoRoomsPtr[i].set = t;
      else if(t != base) sent(wallpadHeatingSet(group, uint8_t(t)));
    }
    return true;
  }
  return false;
}

void controlCard(int x,int y,const ControlCard& card) {
  const WallpadSnapshot& d = devices();
  glass(x, y, CARD_W, CARD_H, 22);
  char title[24], status[32], detail[40] = "";
  IconId glyph = ICON_POWER;
  bool active = false;
  uint16_t statusColor = MUTED;
  int dots = 0; uint8_t dotBits = 0;
  bool gasButton = false;
  const char* action1 = nullptr;  // right-hand button label
  const char* action2 = nullptr;  // left-hand button label (ventilation)
  switch(card.kind) {
    case CARD_GAS: {
      glyph = ICON_FLAME;
      snprintf(title, sizeof(title), "가스 밸브");
      // The controller does not report the valve position: show the last confirmed close.
      if(d.gas.closedAt) {
        const uint32_t mins = uint32_t((nowMs() - d.gas.closedAt) / 60000);
        if(mins == 0) snprintf(status, sizeof(status), "방금 잠금 확인");
        else if(mins < 60) snprintf(status, sizeof(status), "%lu분 전 잠금", (unsigned long)mins);
        else snprintf(status, sizeof(status), "%lu시간 전 잠금", (unsigned long)(mins / 60));
        statusColor = ACCENT;
      } else { snprintf(status, sizeof(status), "상태 미확인"); statusColor = FAINT; }
      if(demo && recent(demoGasDoneAt, 2500)) { snprintf(status, sizeof(status), "잠금 확인"); statusColor = ACCENT; }
      commandStatus(commandFor(CMD_GAS_CLOSE, 0), status, sizeof(status), statusColor, "잠금 확인");
      gasButton = true;
      break;
    }
    case CARD_LIGHT: {
      const LightGroup& g = d.lights[card.index];
      glyph = ICON_SUN;
      snprintf(title, sizeof(title), "조명 %d", card.index + 1);
      const int on = __builtin_popcount(g.bits & ((1u << g.count) - 1));
      if(on) snprintf(status, sizeof(status), "%d/%d 켜짐", on, g.count); else snprintf(status, sizeof(status), "꺼짐");
      active = on > 0;
      statusColor = active ? HEAT : MUTED;
      dots = std::min<int>(g.count, 4); dotBits = g.bits;
      int wantOn = on > 0; requested(CMD_LIGHT, uint8_t(card.index + 1), wantOn);
      action1 = wantOn ? "끄기" : "켜기";
      commandStatus(commandFor(CMD_LIGHT, card.index + 1), status, sizeof(status), statusColor, nullptr);
      break;
    }
    case CARD_VENT:
      glyph = ICON_GEAR;
      snprintf(title, sizeof(title), "환기");
      if(!d.vent.on) snprintf(status, sizeof(status), "꺼짐");
      else if(d.vent.automatic) snprintf(status, sizeof(status), "자동");
      else snprintf(status, sizeof(status), "%u단", d.vent.speed);
      active = d.vent.on;
      statusColor = active ? HEAT : MUTED;
      action2 = ventRequested(d.vent).on ? "끄기" : "켜기";
      action1 = "풍량";
      commandStatus(commandFor(CMD_VENT, 0), status, sizeof(status), statusColor, nullptr);
      break;
    case CARD_OUTLET: {
      const OutletState& o = d.outlets[card.index];
      snprintf(title, sizeof(title), "콘센트 %d", card.index + 1);
      snprintf(status, sizeof(status), "%s", o.mode == 0x10 ? "차단됨" : (o.mode == 0x11 ? "대기전력 차단" : "켜짐"));
      snprintf(detail, sizeof(detail), "%uW", o.watts);
      active = o.mode != 0x10;
      statusColor = active ? HEAT : MUTED;
      int wantOn = active; requested(CMD_OUTLET, uint8_t(card.index + 1), wantOn);
      action1 = wantOn ? "끄기" : "켜기";
      commandStatus(commandFor(CMD_OUTLET, card.index + 1), status, sizeof(status), statusColor, nullptr);
      break;
    }
    case CARD_METER: {
      static const char* names[3] = {"전기", "가스", "수도"};
      const EnergyState& e = d.energy[card.index];
      glyph = ICON_BUILDING;
      snprintf(title, sizeof(title), "%s 사용량", names[card.index]);
      if(card.index == 0) snprintf(status, sizeof(status), "%luW", (unsigned long)e.value);
      else snprintf(status, sizeof(status), "%lu.%02lu", (unsigned long)(e.value/100), (unsigned long)(e.value%100));
      snprintf(detail, sizeof(detail), "에너지 미터");
      statusColor = TEXT;
      break;
    }
    case CARD_ENTRANCE: {
      const EntranceState& en = d.entrance;
      glyph = ICON_DOOR;
      snprintf(title, sizeof(title), "현관 스위치");
      snprintf(status, sizeof(status), "%s", en.away == 1 ? "외출 설정" : (en.away == 0 ? "외출 해제" : "연결됨"));
      snprintf(detail, sizeof(detail), "가스 %s · 일괄소등 %s",
               en.gasClosed < 0 ? "-" : (en.gasClosed ? "잠김" : "열림"),
               en.lightsAllOff < 0 ? "-" : (en.lightsAllOff ? "켜짐" : "꺼짐"));
      active = en.away == 1;
      statusColor = active ? HEAT : MUTED;
      break;
    }
  }
  const uint16_t chipFill = card.kind == CARD_GAS ? statusColor : HEAT;
  iconChip(x+16, y+16, glyph, active ? chipFill : WHITE, active ? 256 : 30, active ? ON_HEAT : TEXT);
  text(x+80, y+16, title, TEXT);
  text(x+80, y+44, status, statusColor, FONT_CAPTION);
  if(dots) {  // one dot per switch in the light group (first four)
    for(int b=0; b<dots; ++b) {
      const int cx = x + 26 + b*22, cy = y + 98;
      if(dotBits & (1u << b)) circle(cx, cy, 7, HEAT); else shape(cx-7, cy-7, 14, 14, 7, MUTED, 200, 1.5f);
    }
  } else if(gasButton) {
    text(x+18, y+86, "잠그기만 가능", FAINT, FONT_CAPTION);
  } else if(*detail && !action2) text(x+18, y+86, detail, FAINT, FONT_CAPTION);
  if(gasButton) button(x+CARD_W-16-100, y+72, 100, 40, "잠그기", WHITE, 40, TEXT);
  if(action1) button(x+CARD_W-16-100, y+72, 100, 40, action1, WHITE, 40, TEXT);
  if(action2) button(x+16, y+72, 100, 40, action2, WHITE, 40, TEXT);
}

// Next ventilation step: speed 1 -> 2 -> 3 -> auto -> speed 1 (codes 03, 02, 01, 04).
uint8_t nextVentCode(const VentState& v) {
  if(!v.on || v.automatic) return 0x03;
  return v.speed == 1 ? 0x02 : (v.speed == 2 ? 0x01 : 0x04);
}

// Control-card buttons. The touch area is the bottom band of the card (44 px+ target).
bool controlTap(int x,int y) {
  ControlCard cards[MAX_CARDS];
  const int n = std::min(controlCards(cards), CARD_COLS * CARD_ROWS);
  for(int i=0; i<n; ++i) {
    const int cx = 224 + (i % CARD_COLS)*(CARD_W + CARD_GAP), cy = 126 + (i / CARD_COLS)*(CARD_H + CARD_GAP);
    if(!inside(x, y, cx, cy + 66, CARD_W, CARD_H - 66)) continue;
    const bool right = x >= cx + CARD_W/2;
    const ControlCard& c = cards[i];
    const WallpadSnapshot& d = devices();
    const bool hasRight = c.kind == CARD_GAS || c.kind == CARD_LIGHT || c.kind == CARD_OUTLET || c.kind == CARD_VENT;
    const bool hasLeft = c.kind == CARD_VENT;
    if(right && hasRight) flash(cx+CARD_W-16-100, cy+72, 100, 40, 20);
    else if(!right && hasLeft) flash(cx+16, cy+72, 100, 40, 20);
    switch(c.kind) {
      case CARD_GAS:
        if(right) gasConfirm = true;
        return true;
      case CARD_LIGHT: {
        if(!right) return true;
        const LightGroup& g = d.lights[c.index];
        int on = (g.bits & ((1u << g.count) - 1)) != 0;
        requested(CMD_LIGHT, uint8_t(c.index + 1), on);
        if(demo) demoDevices().lights[c.index].bits = on ? 0 : uint8_t((1u << g.count) - 1);
        else sent(wallpadLight(c.index + 1, !on));
        return true;
      }
      case CARD_OUTLET: {
        if(!right) return true;
        int on = d.outlets[c.index].mode != 0x10;
        requested(CMD_OUTLET, uint8_t(c.index + 1), on);
        if(demo) demoDevices().outlets[c.index].mode = on ? 0x10 : 0x01;
        else sent(wallpadOutletPower(c.index + 1, !on));
        return true;
      }
      case CARD_VENT: {
        const VentState v = ventRequested(d.vent);
        const uint8_t code = right ? nextVentCode(v) : (v.on ? 0x06 : 0x05);
        if(demo) {
          VentState& dv = demoDevices().vent;
          if(code == 0x06) dv.on = false;
          else if(code == 0x05) dv.on = true;
          else if(code == 0x04) { dv.on = true; dv.automatic = true; }
          else { dv.on = true; dv.automatic = false; dv.speed = uint8_t(4 - code); }
        } else sent(wallpadVent(code));
        return true;
      }
      default:
        return true;
    }
  }
  return false;
}

void drawGasConfirm() {
  dimFrame();
  shape(292, 150, 440, 300, 32, GLASS, 236);
  shape(292, 150, 440, 300, 32, WHITE, 60, 1.5f);
  circle(512, 214, 34, WARN);
  iconCenter(ICON_FLAME, S32, 512, 214, ON_WARN);
  centerText(292, 262, 440, "가스 밸브를 잠글까요?", TEXT, FONT_TITLE);
  centerText(292, 306, 440, "원격으로는 다시 열 수 없습니다", MUTED, FONT_CAPTION);
  button(320, 366, 180, 60, "취소", WHITE, 40, TEXT);
  button(524, 366, 180, 60, "잠그기", WARN, 256, ON_WARN);
}

void drawControl() {
  ControlCard cards[MAX_CARDS];
  const int n = controlCards(cards);
  const int shown = std::min(n, CARD_COLS * CARD_ROWS);
  for(int i=0; i<shown; ++i)
    controlCard(224 + (i % CARD_COLS)*(CARD_W + CARD_GAP), 126 + (i / CARD_COLS)*(CARD_H + CARD_GAP), cards[i]);
  char note[96];
  if(demo) snprintf(note, sizeof(note), "체험 모드: 예시 값입니다");
  else if(n > shown) snprintf(note, sizeof(note), "장치 %d개 중 %d개 표시 · 명령 결과는 장치 응답으로 확인합니다", n, shown);
  else snprintf(note, sizeof(note), "월패드 버스에서 읽은 상태 · 명령 결과는 장치 응답으로 확인합니다");
  text(224, 548, note, demo ? WARN : FAINT, FONT_CAPTION);
}

// The visit log page: one list (calls, bells, cars) with each call's recording wherever it is kept; a row with a
// recording plays it. CALL_ROWS a page.
constexpr int CALL_ROWS = 5, CALL_ROW_Y = 192, CALL_ROW_H = 66, CALL_THUMB_X = 884;
int callsPage = 0;
int callsPages() { return std::max(1, (ringCount + CALL_ROWS - 1) / CALL_ROWS); }
// Thumbnails of LANcap's recordings (the first picture, T<id>), kept for the rows on screen and some more.
constexpr int THUMB_SLOTS = 24;
struct ThumbSlot { uint32_t id, used; uint8_t how; } thumbSlots[THUMB_SLOTS] = {};   // how: 0 picture, 1 none
uint16_t* thumbPx = nullptr;   // PSRAM: THUMB_SLOTS pictures of REC_THUMB_W x REC_THUMB_H
uint32_t thumbUse = 0, thumbRetryAt = 0;
ThumbSlot* thumbFind(uint32_t id) { for(auto& t : thumbSlots) if(t.id && t.id == id) return &t; return nullptr; }
void thumbDrop(uint32_t id) { for(auto& t : thumbSlots) if(t.id == id) t.id = 0; }
void thumbTick(bool connected) {   // UI loop: take what came, ask for the rows on screen
  if(!thumbPx) {
    thumbPx = static_cast<uint16_t*>(heap_caps_malloc(size_t(THUMB_SLOTS) * REC_THUMB_W * REC_THUMB_H * 2, MALLOC_CAP_SPIRAM));
    if(!thumbPx) return;
  }
  int slot = 0;   // the least recently used (an empty one first)
  for(int i = 1; i < THUMB_SLOTS; ++i) if(thumbSlots[i].used < thumbSlots[slot].used) slot = i;
  uint8_t how = 2;
  const uint32_t id = recThumbTake(thumbPx + size_t(slot) * REC_THUMB_W * REC_THUMB_H, how);
  if(id) {
    if(how == 2) thumbRetryAt = millis() | 1;   // no answer now: again in a while
    else { thumbDrop(id); thumbSlots[slot] = {id, ++thumbUse, how}; if(page == CALLS) dirty = true; }
  }
  static bool wasShown = false;
  const bool shown = page == CALLS && !pl.open && !cctvViewerOpen() && activeRing < 0 && screenPower != SCREEN_OFF;
  if(wasShown && !shown) recThumbForget();
  wasShown = shown;
  if(thumbRetryAt && millis() - thumbRetryAt < 15000) return;
  thumbRetryAt = 0;
  if(!shown || !connected || recl.state != 'o') return;
  for(int i = 0; i < CALL_ROWS; ++i) {
    const int k = callsPage * CALL_ROWS + i;
    if(k >= ringCount) break;
    const Ring& r = rings[k];
    if(!r.rec || !(r.recFlags & RF_VIDEO) || (r.recFlags & RF_RUN)) continue;
    if(ThumbSlot* t = thumbFind(r.rec)) { t->used = ++thumbUse; continue; }
    recThumbAsk(r.rec);
  }
}
void fmtDuration(char* out, size_t n, uint32_t s) { snprintf(out, n, "%lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60)); }
void playMark(int cx, int cy, int r, uint16_t c) {   // a play triangle pointing right, centred on (cx, cy)
  const int x0 = cx - r * 2 / 3;
  for(int dy = -r; dy <= r; ++dy) span(x0, cy + dy, (r - abs(dy)) * 17 / 10, c, 256);
}
void drawCalls() {
  seenRings = totalRings;
  const int pages = callsPages();
  callsPage = std::min(callsPage, pages - 1);
  glass(224, 126, 776, 406, 26);
  icon(ICON_BELL, S24, 256, 150, MUTED);
  text(290, 148, "방문 기록", TEXT);
  const IntercomState& ic = devices().intercom;
  const char* phase = nullptr;
  if(ic.phase == INTERCOM_RINGING) phase = ic.ringDoor == 1 ? "현관 벨 울리는 중" : "1층 현관 벨 울리는 중";
  else if(ic.phase == INTERCOM_CALL) phase = "인터폰 통화 중";
  else if(ic.phase == INTERCOM_BUSY) phase = "다른 인터폰 사용 중";
  if(phase) text(290 + textWidth("방문 기록", FONT_BODY) + 16, 154, phase, WARN, FONT_CAPTION);
  if(ringCount > CALL_ROWS) {
    button(752, 134, 80, 48, "이전", WHITE, 34, callsPage > 0 ? TEXT : FAINT);
    char pg[16]; snprintf(pg, sizeof(pg), "%d / %d", callsPage + 1, pages);
    centerText(832, 148, 72, pg, MUTED, FONT_CAPTION);
    button(904, 134, 80, 48, "다음", WHITE, 34, callsPage + 1 < pages ? TEXT : FAINT);
  }
  if(!ringCount) { centerText(224, 314, 776, "기록이 없습니다", FAINT); return; }
  for(int i = 0; i < CALL_ROWS; ++i) {
    const int k = callsPage * CALL_ROWS + i;
    if(k >= ringCount) break;
    const Ring& r = rings[k];
    const int y = CALL_ROW_Y + i * CALL_ROW_H;
    divider(256, y, 712);
    circle(282, y+33, 24, WHITE, 30);
    iconCenter(doorIcons[r.door], S32, 282, y+33, TEXT);
    text(322, y+20, doorNames[r.door], TEXT);
    if(r.note[0]) text(322 + textWidth(doorNames[r.door], FONT_BODY) + 14, y+24, r.note, MUTED, FONT_CAPTION);
    char ago[24]; formatAgo(ago, sizeof(ago), r.at);
    const bool lan = r.rec != 0, mine = r.clip && r.clipHas;
    if(!lan && !mine) { rightText(968, y+22, ago, MUTED, FONT_CAPTION); continue; }
    rightText(CALL_THUMB_X - 16, y+22, ago, MUTED, FONT_CAPTION);
    // the recording: its first picture (LANcap's) or a dark tile, a play mark and its length
    const int tx = CALL_THUMB_X, ty = y + 3, th = 60;
    const ThumbSlot* t = lan ? thumbFind(r.rec) : nullptr;
    if(t && t->how == 0 && thumbPx)
      blit(tx, ty, thumbPx + size_t(t - thumbSlots) * REC_THUMB_W * REC_THUMB_H + 6 * REC_THUMB_W, REC_THUMB_W, th, REC_THUMB_W);
    else shape(tx, ty, REC_THUMB_W, th, 8, rgb(0x0B1020), 230);
    if(lan && (r.recFlags & RF_RUN)) { centerText(tx, ty + 18, REC_THUMB_W, "녹화 중", WARN, FONT_SMALL); continue; }
    circle(tx + REC_THUMB_W / 2, ty + th / 2, 16, BLACK, 150);
    playMark(tx + REC_THUMB_W / 2 + 2, ty + th / 2, 8, WHITE);
    if(lan && r.recSec) {
      char d[12]; fmtDuration(d, sizeof(d), r.recSec);
      const int dw = textWidth(d, FONT_SMALL) + 8, dh = FONT_SMALL.height + 2;
      shape(tx + REC_THUMB_W - dw - 2, ty + th - dh - 2, dw, dh, 4, BLACK, 170);
      text(tx + REC_THUMB_W - dw + 2, ty + th - dh - 1, d, WHITE, FONT_SMALL);
    }
  }
}

// ---------- energy (LANcap reads the complex server's meter page; energy.cpp has the data and the sums) ----------
EnergyStore* energy = nullptr;   // PSRAM, from the first energy line on
EnergyRequests energyReq = {};
EnergyCaps energyCaps = {};
int energyKind = 0;
int energyMode = 2;              // 0 요약, 1 일별, 2 월별 (every time the tab is opened), 3 연간·계절
EnergyHist energyHist;           // past months, kept in NVS ("ehist")
EnergyHistReq energyHistReq = {};
uint32_t energyHistDirtyAt = 0;  // millis() | 1 of the first change not saved yet
uint8_t energyPostedKnown = 0, energyPostedYes = 0;   // per meter: posted once a day (settled, NVS "epost")
void energyLoad() {
  energyHistClear(energyHist);
  Preferences p;
  if(!p.begin("panel", true)) return;
  EnergyHist* h = static_cast<EnergyHist*>(heap_caps_malloc(sizeof(EnergyHist), MALLOC_CAP_SPIRAM));
  if(h && p.getBytesLength("ehist") == sizeof(EnergyHist) && p.getBytes("ehist", h, sizeof(EnergyHist)) == sizeof(EnergyHist) &&
     energyHistValid(*h)) {
    // Months the server had nothing for are asked again after a restart (a passing server fault is not kept for good).
    for(int i = 0; i < h->n; ++i) if(h->m[i].state == HIST_DATA) energyHist.m[energyHist.n++] = h->m[i];
  }
  heap_caps_free(h);
  const uint16_t posted = p.getUShort("epost", 0);
  energyPostedKnown = uint8_t(posted & 0x1f); energyPostedYes = uint8_t(posted >> 8) & energyPostedKnown;
  p.end();
}
const char* const ENERGY_NAMES[ENERGY_KINDS] = {"전기", "가스", "수도", "온수", "난방"};
EnergyStore* energyStore() {
  if(!energy) {
    energy = static_cast<EnergyStore*>(heap_caps_calloc(1, sizeof(EnergyStore), MALLOC_CAP_SPIRAM));
    if(energy) energyClear(*energy);
  }
  return energy;
}
// Listed once LANcap says it reads the server (CAPS), or while values from it are kept.
bool energyVisible() {
  return energyCaps.elog || energyCaps.eday || energyCaps.energy || (energy && (energy->logN || energy->dayN));
}
// CAPS|1|<list>: what this LANcap can do (comma separated). The energy requests start from it.
void energySetCaps(const char* s) {
  if(strncmp(s, "1|", 2)) return;   // another version: none of it is known
  const bool before = energyVisible();
  energyCaps = EnergyCaps{};
  char list[64]; snprintf(list, sizeof(list), "%s", s + 2);
  for(char* t = strtok(list, ","); t; t = strtok(nullptr, ",")) {
    if(!strcmp(t, "elog")) energyCaps.elog = true;
    else if(!strcmp(t, "eday")) energyCaps.eday = true;
    else if(!strcmp(t, "energy")) energyCaps.energy = true;
  }
  if(energyCaps.elog || energyCaps.eday || energyCaps.energy) energyStart(energyReq); else energyReq = EnergyRequests{};
  energyHistReset(energyHistReq);
  if(energyVisible() != before) dirty = true;
}
void energyOnLine(const char* l) {
  if(!energyStore()) return;
  const bool before = energyVisible();
  const EnergyEvent e = energyLine(*energy, l);
  energyAnswer(energyReq, e, millis());
  energyHistAnswer(energyHistReq, e);
  bool kept = false;   // a finished month (not the one under way): into the months kept here
  if(e.done == DONE_ENERGY && !e.fail && clockReady()) kept = energyHistCommit(energyHist, *energy, e.ym, uint32_t(time(nullptr)));
  if(kept && !energyHistDirtyAt) energyHistDirtyAt = millis() | 1;
  if(((e.changed || kept) && (page == ENERGY || page == HOME)) || energyVisible() != before) dirty = true;
}
// Every 250 ms, connected or not: the kept months to NVS (20 s after the first change, so a run of answers is one
// write), and which meters are posted once a day.
void energyKeep() {
  if(energyHistDirtyAt && millis() - energyHistDirtyAt > 20000) {
    energyHistDirtyAt = 0;
    Preferences p; if(p.begin("panel", false)) { p.putBytes("ehist", &energyHist, sizeof(energyHist)); p.end(); }
  }
  static uint32_t postedAt = 0;
  if(!energy || !clockReady() || millis() - postedAt < 60000) return;
  postedAt = millis();
  const uint8_t known = energyPostedKnown, yes = energyPostedYes;
  for(int k = 0; k < ENERGY_KINDS; ++k) {
    bool posted, settled; energyPosted(*energy, k, uint32_t(time(nullptr)), posted, settled);
    if(!settled) continue;
    energyPostedKnown |= uint8_t(1 << k);
    if(posted) energyPostedYes |= uint8_t(1 << k); else energyPostedYes &= uint8_t(~(1 << k));
  }
  if(known != energyPostedKnown || yes != energyPostedYes) {
    Preferences p; if(p.begin("panel", false)) { p.putUShort("epost", uint16_t(energyPostedKnown | energyPostedYes << 8)); p.end(); }
    if(page == ENERGY || page == HOME) dirty = true;
  }
}
// Called every 250 ms: the next request, and the requests again each new day (after 01:05, when LANcap has the
// day's first sample) and month.
void energyTick(bool connected) {
  energyKeep();
  if(!connected || !clockReady() || !energyStore()) return;
  const uint32_t now = uint32_t(time(nullptr));
  char cmd[40];
  if(energyNext(energyReq, *energy, energyCaps, millis(), now, cmd, sizeof(cmd)) && lancapSend(cmd)) energySent(energyReq, millis());
  // Past months for the report, one at a time, when the round above is done (read-only, as approved 2026-12-10).
  else if(!energyReq.active && energyCaps.energy && energyHistNext(energyHistReq, energyHist, millis(), now, cmd, sizeof(cmd)) &&
          lancapSend(cmd)) energyHistSent(energyHistReq, millis());
  if(!(energyCaps.elog || energyCaps.eday || energyCaps.energy)) return;
  // All of it again on a new day (from 01:05) and at once on a new month (last month's figure was read while that
  // month still ran). A round still running: after it.
  static uint32_t dayKey = 0, monthKey = 0, missingAt = 0;
  static uint8_t missingRounds = 0;   // per day: a month the server does not have is not asked for without end
  const uint32_t key = energyYmd(now - 3900), month = energyYmd(now) / 100;
  if(!dayKey) { dayKey = key; monthKey = month; missingAt = millis(); }
  if((key != dayKey || month != monthKey) && !energyReq.active) {
    if(month != monthKey) energyMonthTurned(*energy, now);
    energyStart(energyReq); dayKey = key; monthKey = month; missingAt = millis(); missingRounds = 0;
    energyHistReset(energyHistReq);
  }
  // The link stays up for days: what did not arrive (no EDAY for today, a month that failed) is asked again every
  // 30 min, only that.
  if(!energyReq.active && millis() - missingAt > 30u * 60 * 1000) {
    missingAt = millis();
    const uint8_t missing = energyMissing(*energy, energyCaps, now);
    if(missing && missingRounds < 6) { ++missingRounds; energyStart(energyReq, uint8_t(~missing)); }
  }
}
const char* energyUnit(const char* u) {   // as shown: m3 -> ㎥
  if(!strcmp(u, "m3")) return "㎥";
  if(!strcmp(u, "m3?")) return "㎥?";
  return u;
}
void energyNumber(char* out, size_t n, double v, const char* unit) {
  if(isnan(v)) { snprintf(out, n, "-"); return; }
  const double a = fabs(v);
  snprintf(out, n, a == 0 ? "%.0f %s" : a < 1 ? "%.3f %s" : a < 10 ? "%.2f %s" : a < 1000 ? "%.1f %s" : "%.0f %s", v, energyUnit(unit));
}
void energyClock(char* out, size_t n, uint32_t epoch) {   // HH:MM, or M/D HH:MM when not today
  time_t t = epoch; struct tm tm; localtime_r(&t, &tm);
  time_t now = time(nullptr); struct tm today; localtime_r(&now, &today);
  if(tm.tm_yday == today.tm_yday && tm.tm_year == today.tm_year) snprintf(out, n, "%02d:%02d", tm.tm_hour, tm.tm_min);
  else snprintf(out, n, "%d/%d %02d:%02d", tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
}
// A line of discs: solid (opaque, overlapping) or dotted (one dot every `gap` px).
void energyLine2(float x0, float y0, float x1, float y1, uint16_t c, float r, float gap = 0, unsigned alpha = 256) {
  const float len = hypotf(x1 - x0, y1 - y0);
  const float step = gap > 0 ? gap : 0.7f;
  const int n = std::max(1, int(len / step));
  for(int i = 0; i <= n; ++i) disc(x0 + (x1 - x0) * i / n, y0 + (y1 - y0) * i / n, r, c, alpha);
}
// The report (user request 2026-12-11, the same views as the tab app): the five meters on the left of the top row,
// four views on its right (요약 / 일별 / 월별 / 연간·계절; 월별 is shown first). One glass panel for every view, so
// the page's glass cache stays valid when the view changes. A value that is not known is drawn as "—".
constexpr int EN_CHIP_X = 224, EN_CHIP_Y = 126, EN_CHIP_W = 84, EN_CHIP_H = 48, EN_CHIP_GAP = 8;
constexpr int EN_TAB_X[5] = {696, 760, 824, 888, 1000};   // the views' edges
const char* const EN_TABS[4] = {"요약", "일별", "월별", "연간·계절"};
const char* const EN_SEASONS[4] = {"봄", "여름", "가을", "겨울"};
const char* const EN_WEEKDAYS[7] = {"월", "화", "수", "목", "금", "토", "일"};
constexpr int EN_L = 248, EN_R = 976;   // the panel's inner edges

// A number as the report shows it: no unit, thousands separated; "—" when not known.
void energyAmount(char* out, size_t n, double v) {
  if(isnan(v)) { snprintf(out, n, "—"); return; }
  const double a = fabs(v);
  if(a < 1000) { snprintf(out, n, a == 0 ? "0" : a < 10 ? "%.2f" : a < 100 ? "%.1f" : "%.0f", v); return; }
  char digits[20]; snprintf(digits, sizeof(digits), "%.0f", a);
  const int len = int(strlen(digits));
  size_t o = 0;
  if(v < 0 && o + 1 < n) out[o++] = '-';
  for(int i = 0; i < len && o + 2 < n; ++i) {
    out[o++] = digits[i];
    if((len - 1 - i) % 3 == 0 && i != len - 1) out[o++] = ',';
  }
  out[o] = 0;
}
void energyAmountUnit(char* out, size_t n, double v, const char* unit) {
  char a[24]; energyAmount(a, sizeof(a), v);
  if(isnan(v)) snprintf(out, n, "%s", a); else snprintf(out, n, "%s %s", a, energyUnit(unit));
}
// A change against something earlier: "▲15%" (more, in the warning colour) or "▼8%" (less). Empty when not known.
uint16_t energyDelta(char* out, size_t n, double ratio) {
  if(isnan(ratio)) { out[0] = 0; return FAINT; }
  const int pct = int(lround(fabs(ratio) * 100));
  if(pct == 0) { snprintf(out, n, "0%%"); return MUTED; }
  snprintf(out, n, "%s%d%%", ratio > 0 ? "▲" : "▼", pct);
  return ratio > 0 ? WARN : ACCENT;
}
void energyBar(float x, int base, int w, double value, double top, int height, uint16_t c, unsigned alpha = 256) {
  if(isnan(value) || top <= 0) return;
  const int h = std::max(2, int(lround(height * std::min(1.0, value / top))));
  shape(int(x), base - h, w, h, std::min(3, w / 2), c, alpha);
}
bool energyPostedFor(int k) {   // settled and kept, else what today's samples say so far
  if(energyPostedKnown >> k & 1) return energyPostedYes >> k & 1;
  if(!energy || !clockReady()) return false;
  bool posted, settled; energyPosted(*energy, k, uint32_t(time(nullptr)), posted, settled);
  return posted;
}
void energyStatRow(int x, int y, int w, const char* label, const char* value, uint16_t ink = TEXT) {
  text(x, y, label, MUTED, FONT_CAPTION);
  rightText(x + w, y, value, ink, FONT_CAPTION);
}

EnergyDaily enDaily;   // the UI loop's scratch (too large for its stack to carry twice)
EnergyMonthly enMonthly;

void energySummary(const EnergyView& v, const EnergyEstimate& est, uint32_t now, bool posted) {
  const int k = energyKind;
  energyDaily(*energy, k, now, 3, posted, v.today, enDaily);
  const uint32_t ym = energyYmd(now) / 100;
  const double last = energyHistUse(energyHist, *energy, k, energyAddMonths(ym, -1));
  const double goal = k < 4 ? cfg.goal[k] : 0;
  struct Tile { const char* label; char value[24]; char sub[48]; uint16_t ink, subInk; } t[4] = {};
  char a[24], d[16];
  // 1: today (a meter posted once a day shows yesterday's use here)
  t[0].label = posted ? "어제" : "오늘"; energyAmount(t[0].value, sizeof(t[0].value), v.today); t[0].ink = TEXT;
  energyAmount(a, sizeof(a), enDaily.d[posted ? 0 : 1].use);
  snprintf(t[0].sub, sizeof(t[0].sub), "%s %s", posted ? "그제" : "어제", a); t[0].subInk = FAINT;
  if(v.todayReset) { snprintf(t[0].sub, sizeof(t[0].sub), "계량기 초기화"); t[0].subInk = WARN; }
  // 2: this month
  t[1].label = "이번 달"; energyAmount(t[1].value, sizeof(t[1].value), est.soFar); t[1].ink = TEXT;
  energyAmount(a, sizeof(a), v.dailyAvg); snprintf(t[1].sub, sizeof(t[1].sub), "하루 평균 %s", a); t[1].subInk = FAINT;
  // 3: the month's end
  t[2].label = est.simple && !isnan(est.estimate) ? "월말 예상 · 단순" : "월말 예상";
  energyAmount(t[2].value, sizeof(t[2].value), est.estimate); t[2].ink = isnan(est.estimate) ? FAINT : WARN;
  if(isnan(est.estimate)) { snprintf(t[2].sub, sizeof(t[2].sub), "자료 부족"); t[2].subInk = FAINT; }
  else if(goal > 0) {
    const int pct = int(lround(est.estimate / goal * 100));
    snprintf(t[2].sub, sizeof(t[2].sub), "목표의 %d%%", pct); t[2].subInk = pct > 100 ? WARN : ACCENT;
  } else {
    t[2].subInk = energyDelta(d, sizeof(d), last > 0 ? est.estimate / last - 1 : NAN);
    if(*d) snprintf(t[2].sub, sizeof(t[2].sub), "지난달 대비 %s", d);
  }
  // 4: last month
  t[3].label = "지난달"; energyAmount(t[3].value, sizeof(t[3].value), last); t[3].ink = TEXT;
  const double yearBefore = energyHistUse(energyHist, *energy, k, energyAddMonths(ym, -13));
  t[3].subInk = energyDelta(d, sizeof(d), !isnan(last) && yearBefore > 0 ? last / yearBefore - 1 : NAN);
  if(*d) snprintf(t[3].sub, sizeof(t[3].sub), "전년 같은 달 %s", d);
  for(int i = 0; i < 4; ++i) {
    const int x = EN_L + i * 186;
    shape(x - 10, 200, 180, 98, 18, WHITE, 14);
    text(x + 4, 208, t[i].label, MUTED, FONT_CAPTION);
    text(x + 4, 230, t[i].value, t[i].ink, FONT_TITLE);
    if(strcmp(t[i].value, "—")) text(x + 10 + textWidth(t[i].value, FONT_TITLE), 230 + FONT_TITLE.height - FONT_CAPTION.height - 4, energyUnit(v.unit), FAINT, FONT_CAPTION);
    if(*t[i].sub) text(x + 4, 272, t[i].sub, t[i].subInk, FONT_CAPTION);
  }
  // the month: use since day 1 (solid), on to the month's end (dotted), last month and the goal (level lines)
  EnergyPoint pts[48];
  const int n = energyGraph(*energy, k, now, v, pts, 48);
  const int days = energyDaysIn(ym);
  constexpr int GX0 = 264, GX1 = 960, GY0 = 338, GY1 = 484;
  text(EN_L, 308, "이번 달 누적", MUTED, FONT_CAPTION);
  if(n == 0) { centerText(EN_L, 400, EN_R - EN_L, "이번 달 기록이 아직 없습니다", FAINT); return; }
  double top = isnan(est.estimate) ? 0 : est.estimate;
  if(!isnan(last)) top = std::max(top, last);
  top = std::max(top, goal);
  for(int i = 0; i < n; ++i) top = std::max(top, double(pts[i].y));
  top = top > 0 ? top * 1.12 : 1;
  auto gx = [&](float dd) { return GX0 + (GX1 - GX0) * dd / days; };
  auto gy = [&](double y) { return float(GY1 - (GY1 - GY0) * std::max(0.0, y) / top); };
  divider(GX0, GY1, GX1 - GX0);
  for(int dd : {1, 10, 20, days}) {
    char s[8]; snprintf(s, sizeof(s), "%d", dd);
    centerText(int(gx(float(dd - 1))) - 20, GY1 + 6, 40, s, FAINT, FONT_CAPTION);
  }
  const float nowX = gx(float(double(now - energyEpochOf(ym * 100 + 1)) / 86400.0));
  for(int y = GY0; y < GY1; y += 6) plot(int(nowX), y, WHITE, 90);   // now
  char s[48];
  if(!isnan(last) && last > 0) {
    const float y = gy(last);
    energyLine2(GX0, y, GX1, y, MUTED, 1.0f, 5);
    energyAmount(a, sizeof(a), last); snprintf(s, sizeof(s), "지난달 %s", a);
    text(GX0 + 4, int(y) - FONT_CAPTION.height - 2, s, MUTED, FONT_CAPTION);
  }
  if(goal > 0) {
    const float y = gy(goal);
    energyLine2(GX0, y, GX1, y, ACCENT, 1.0f, 9, 180);
    energyAmount(a, sizeof(a), goal); snprintf(s, sizeof(s), "목표 %s", a);
    centerText(GX0, int(y) - FONT_CAPTION.height - 2, GX1 - GX0, s, ACCENT, FONT_CAPTION);
  }
  for(int i = 1; i < n; ++i)
    energyLine2(gx(pts[i - 1].x), gy(pts[i - 1].y), gx(pts[i].x), gy(pts[i].y), pts[i].estimate ? FAINT : ACCENT,
                pts[i].estimate ? 1.6f : 2.0f, pts[i].estimate ? 6 : 0);
  const EnergyPoint& end = pts[n - 1];
  disc(gx(end.x), gy(end.y), 4.5f, ACCENT);
  if(!isnan(est.estimate)) {
    // from the newest point; when the line starts from the first record (not from day 1), the graph's own height
    const double endY = v.fromFirst ? double(end.y) + (est.estimate - (isnan(est.soFar) ? est.estimate : est.soFar)) : est.estimate;
    const float ex = gx(float(days)), ey = gy(endY);
    energyLine2(gx(end.x), gy(end.y), ex, ey, WARN, 1.8f, 7, 220);
    disc(ex, ey, 4.5f, WARN);
    energyAmount(a, sizeof(a), est.estimate);
    rightText(GX1, std::max(GY0 - 26, int(ey) - FONT_CAPTION.height - 8), a, WARN, FONT_CAPTION);
  }
}

void energyDailyView(const EnergyView& v, uint32_t now, bool posted) {
  const int k = energyKind;
  energyDaily(*energy, k, now, ENERGY_DAYS_SHOWN, posted, v.today, enDaily);
  const EnergyDaily& d = enDaily;
  char s[64], a[24], b[24];
  snprintf(s, sizeof(s), "최근 %d일 · %s%s", d.n, energyUnit(v.unit), posted ? " · 하루 한 번 올라오는 계량기" : "");
  text(EN_L, 208, s, MUTED, FONT_CAPTION);
  constexpr int CX0 = 250, CX1 = 740, CY0 = 250, CY1 = 468;
  double top = isnan(d.avg) ? 0 : d.avg;
  int known = 0;
  for(int i = 0; i < d.n; ++i) if(!isnan(d.d[i].use)) { top = std::max(top, d.d[i].use); ++known; }
  divider(CX0, CY1, CX1 - CX0);
  const float pitch = float(CX1 - CX0) / d.n;
  if(!known) centerText(CX0, 340, CX1 - CX0, "날마다의 기록을 모으는 중입니다", FAINT);
  top = top > 0 ? top * 1.1 : 1;
  for(int i = 0; i < d.n; ++i) {
    const float x = CX0 + i * pitch + 2;
    if(isnan(d.d[i].use)) disc(x + 5.5f, CY1 - 5, 1.6f, FAINT, d.d[i].partial ? 0 : 200);
    else energyBar(x, CY1, 11, d.d[i].use, top, CY1 - CY0, d.d[i].partial ? WARN : ACCENT, d.d[i].partial || i == d.maxI ? 256 : 190);
    if((d.n - 1 - i) % 7 == 0) {
      snprintf(s, sizeof(s), "%lu/%lu", (unsigned long)(d.d[i].ymd / 100 % 100), (unsigned long)(d.d[i].ymd % 100));
      centerText(int(x) - 24, CY1 + 6, 60, s, d.d[i].partial ? WARN : FAINT, FONT_CAPTION);
    }
  }
  if(!isnan(d.avg)) {
    const float y = CY1 - float((CY1 - CY0) * d.avg / top);
    energyLine2(CX0, y, CX1, y, WHITE, 1.0f, 6, 150);
    energyAmount(a, sizeof(a), d.avg); snprintf(s, sizeof(s), "평균 %s", a);
    rightText(CX1, 226, s, MUTED, FONT_CAPTION);
  }
  // the figures
  constexpr int SX = 772, SW = EN_R - SX;
  shape(SX - 16, 206, 1, 300, 0, WHITE, 30);
  energyAmount(a, sizeof(a), d.avg); energyStatRow(SX, 208, SW, "하루 평균", a);
  auto dayOf = [&](int i, char* out, size_t n) {
    if(i < 0) { snprintf(out, n, "—"); return; }
    energyAmount(b, sizeof(b), d.d[i].use);
    snprintf(out, n, "%lu/%lu · %s", (unsigned long)(d.d[i].ymd / 100 % 100), (unsigned long)(d.d[i].ymd % 100), b);
  };
  dayOf(d.maxI, s, sizeof(s)); energyStatRow(SX, 242, SW, "최대", s, d.maxI >= 0 ? WARN : TEXT);
  dayOf(d.minI, s, sizeof(s)); energyStatRow(SX, 276, SW, "최소", s, d.minI >= 0 ? ACCENT : TEXT);
  energyAmount(a, sizeof(a), d.weekdayAvg); energyStatRow(SX, 310, SW, "평일 평균", a);
  energyAmount(a, sizeof(a), d.weekendAvg); energyStatRow(SX, 344, SW, "주말 평균", a);
  // by weekday
  double wtop = 0;
  for(double w : d.byWeekday) if(!isnan(w)) wtop = std::max(wtop, w);
  text(SX, 384, "요일별 평균", MUTED, FONT_CAPTION);
  for(int i = 0; i < 7; ++i) {
    const int x = SX + i * 29;
    if(wtop > 0) energyBar(float(x + 4), 486, 16, d.byWeekday[i], wtop, 70, i >= 5 ? WARN : ACCENT, 200);
    centerText(x, 490, 24, EN_WEEKDAYS[i], i >= 5 ? MUTED : FAINT, FONT_CAPTION);
  }
}

void energyMonthlyView(const EnergyView& v, const EnergyEstimate& est, uint32_t now) {
  const int k = energyKind;
  energyMonthly(energyHist, *energy, k, now, est.soFar, ENERGY_MONTHS_SHOWN, enMonthly);
  const EnergyMonthly& m = enMonthly;
  char s[64], a[24], dl[16];
  snprintf(s, sizeof(s), "최근 %d개월 · %s", m.n, energyUnit(v.unit));
  text(EN_L, 208, s, MUTED, FONT_CAPTION);
  constexpr int CX0 = 250, CX1 = 740, CY0 = 250, CY1 = 446;
  double top = isnan(est.estimate) ? 0 : est.estimate;
  if(!isnan(m.avg12)) top = std::max(top, m.avg12);
  int known = 0;
  for(int i = 0; i < m.n; ++i) {
    if(!isnan(m.m[i].use)) { top = std::max(top, m.m[i].use); ++known; }
    if(!isnan(m.prevYear[i])) top = std::max(top, m.prevYear[i]);
  }
  top = top > 0 ? top * 1.1 : 1;
  divider(CX0, CY1, CX1 - CX0);
  if(!known) centerText(CX0, 330, CX1 - CX0, "달마다의 기록을 받아 오는 중입니다", FAINT);
  const float pitch = float(CX1 - CX0) / m.n;
  for(int i = 0; i < m.n; ++i) {
    const float x = CX0 + i * pitch + 10;
    energyBar(x - 7, CY1, 18, m.prevYear[i], top, CY1 - CY0, WHITE, 46);                 // the same month a year before
    if(m.m[i].partial) {
      if(!isnan(est.estimate) && top > 0) {   // the month's end: an outline up to it
        const int h = std::max(2, int(lround((CY1 - CY0) * std::min(1.0, est.estimate / top))));
        shape(int(x), CY1 - h, 18, h, 3, WARN, 220, 1.6f);
      }
      energyBar(x, CY1, 18, m.m[i].use, top, CY1 - CY0, WARN);
    } else if(isnan(m.m[i].use)) disc(x + 9, CY1 - 5, 1.6f, FAINT, 200);
    else energyBar(x, CY1, 18, m.m[i].use, top, CY1 - CY0, ACCENT, i == m.maxI ? 256 : 200);
    snprintf(s, sizeof(s), "%lu", (unsigned long)(m.m[i].ym % 100));
    centerText(int(x) - 11, CY1 + 6, 40, s, m.m[i].partial ? WARN : FAINT, FONT_CAPTION);
    if(i == 0 || m.m[i].ym % 100 == 1) {
      snprintf(s, sizeof(s), "'%02lu", (unsigned long)(m.m[i].ym / 100 % 100));
      centerText(int(x) - 11, CY1 + 6 + FONT_CAPTION.height, 40, s, FAINT, FONT_CAPTION);
    }
  }
  if(!isnan(m.avg12)) {
    const float y = CY1 - float((CY1 - CY0) * m.avg12 / top);
    energyLine2(CX0, y, CX1, y, WHITE, 1.0f, 6, 150);
    energyAmount(a, sizeof(a), m.avg12); snprintf(s, sizeof(s), "평균 %s", a);
    rightText(CX1, 226, s, MUTED, FONT_CAPTION);
  }
  // what the bars are
  const int ly = 502;
  shape(CX0, ly + 4, 12, 12, 3, ACCENT, 220); text(CX0 + 18, ly, "사용량", FAINT, FONT_CAPTION);
  shape(CX0 + 96, ly + 4, 12, 12, 3, WHITE, 60); text(CX0 + 114, ly, "1년 전", FAINT, FONT_CAPTION);
  shape(CX0 + 192, ly + 4, 12, 12, 3, WARN, 220, 1.6f); text(CX0 + 210, ly, "이번 달 · 월말 예상", FAINT, FONT_CAPTION);
  // the figures
  constexpr int SX = 772, SW = EN_R - SX;
  shape(SX - 16, 206, 1, 300, 0, WHITE, 30);
  energyAmount(a, sizeof(a), m.sum12); energyStatRow(SX, 208, SW, "12개월 합계", a);
  energyAmount(a, sizeof(a), m.avg12); energyStatRow(SX, 242, SW, "월 평균", a);
  auto monthOf = [&](int i, char* out, size_t n) {
    if(i < 0) { snprintf(out, n, "—"); return; }
    energyAmount(a, sizeof(a), m.m[i].use);
    snprintf(out, n, "%lu월 · %s", (unsigned long)(m.m[i].ym % 100), a);
  };
  monthOf(m.maxI, s, sizeof(s)); energyStatRow(SX, 276, SW, "최대", s, m.maxI >= 0 ? WARN : TEXT);
  monthOf(m.minI, s, sizeof(s)); energyStatRow(SX, 310, SW, "최소", s, m.minI >= 0 ? ACCENT : TEXT);
  text(SX, 356, "지난달", MUTED, FONT_CAPTION);
  energyAmount(a, sizeof(a), energyHistUse(energyHist, *energy, k, energyAddMonths(energyYmd(now) / 100, -1)));
  rightText(SX + SW, 356, a, TEXT, FONT_CAPTION);
  uint16_t ink = energyDelta(dl, sizeof(dl), m.vsLastMonth); energyStatRow(SX, 390, SW, "전월 대비", *dl ? dl : "—", *dl ? ink : TEXT);
  ink = energyDelta(dl, sizeof(dl), m.vsLastYear); energyStatRow(SX, 424, SW, "전년 대비", *dl ? dl : "—", *dl ? ink : TEXT);
  energyAmount(a, sizeof(a), est.estimate); energyStatRow(SX, 470, SW, est.simple ? "월말 예상(단순)" : "월말 예상", a, isnan(est.estimate) ? TEXT : WARN);
}

void energyYearlyView(const EnergyView& v, const EnergyEstimate& est, uint32_t now) {
  const int k = energyKind;
  char s[96], a[24], b[24], dl[16];
  constexpr int CY0 = 262, CY1 = 430;
  // years
  EnergyYearUse years[ENERGY_YEARS_SHOWN];
  const int yn = energyYearly(energyHist, *energy, k, now, est.soFar, ENERGY_YEARS_SHOWN, years);
  snprintf(s, sizeof(s), "연도별 · %s", energyUnit(v.unit));
  text(EN_L, 208, s, MUTED, FONT_CAPTION);
  const int thisYear = int(energyYmd(now) / 10000);
  double top = 0;
  for(int i = 0; i < yn; ++i) top = std::max(top, years[i].use);
  divider(EN_L, CY1, 316);
  if(!yn) centerText(EN_L, 330, 316, "기록을 받아 오는 중입니다", FAINT, FONT_CAPTION);
  for(int i = 0; i < yn; ++i) {
    const int x = EN_L + 14 + i * 78;
    const bool cur = years[i].year == thisYear;
    energyBar(float(x), CY1, 46, years[i].use, top * 1.05, CY1 - CY0, cur ? WARN : ACCENT, cur ? 256 : 200);
    energyAmount(a, sizeof(a), years[i].use);
    const int h = top > 0 ? int(lround((CY1 - CY0) * years[i].use / (top * 1.05))) : 0;
    centerText(x - 16, CY1 - h - FONT_CAPTION.height - 4, 78, a, cur ? WARN : TEXT, FONT_CAPTION);
    snprintf(s, sizeof(s), "%d", years[i].year);
    centerText(x - 16, CY1 + 6, 78, s, cur ? WARN : MUTED, FONT_CAPTION);
    if(years[i].partial) {
      snprintf(s, sizeof(s), "(%d개월)", years[i].months);
      centerText(x - 16, CY1 + 6 + FONT_CAPTION.height, 78, s, FAINT, FONT_CAPTION);
    }
  }
  // seasons
  shape(586, 206, 1, 270, 0, WHITE, 30);
  text(608, 208, "계절별 · 흐린 막대는 1년 전", MUTED, FONT_CAPTION);
  EnergySeasonUse q[ENERGY_SEASONS_SHOWN];
  energySeasons(energyHist, *energy, k, now, est.soFar, ENERGY_SEASONS_SHOWN, q);
  top = 0;
  for(const EnergySeasonUse& x : q) { if(!isnan(x.use)) top = std::max(top, x.use); if(!isnan(x.prev)) top = std::max(top, x.prev); }
  divider(608, CY1, EN_R - 608);
  for(int i = 0; i < ENERGY_SEASONS_SHOWN; ++i) {
    const int x = 608 + 8 + i * 92;
    const bool cur = i == ENERGY_SEASONS_SHOWN - 1;
    energyBar(float(x), CY1, 30, q[i].prev, top * 1.05, CY1 - CY0, WHITE, 46);
    if(isnan(q[i].use)) disc(x + 37, CY1 - 5, 1.6f, FAINT, 200);
    else energyBar(float(x + 22), CY1, 30, q[i].use, top * 1.05, CY1 - CY0, cur ? WARN : ACCENT, cur ? 256 : 200);
    energyAmount(a, sizeof(a), q[i].use);
    const int h = top > 0 && !isnan(q[i].use) ? int(lround((CY1 - CY0) * q[i].use / (top * 1.05))) : 0;
    centerText(x - 8, CY1 - h - FONT_CAPTION.height - 4, 92, a, cur ? WARN : TEXT, FONT_CAPTION);
    snprintf(s, sizeof(s), "'%02d %s", q[i].year % 100, EN_SEASONS[q[i].season]);
    centerText(x - 8, CY1 + 6, 92, s, cur ? WARN : MUTED, FONT_CAPTION);
    if(q[i].months > 0 && q[i].months < 3) {
      snprintf(s, sizeof(s), "(%d개월)", q[i].months);
      centerText(x - 8, CY1 + 6 + FONT_CAPTION.height, 92, s, FAINT, FONT_CAPTION);
    }
  }
  // this year against last, over the same finished months
  double ytd, lastYtd; energyYearToLastMonth(energyHist, *energy, k, now, ytd, lastYtd);
  const int lastMonth = int(energyYmd(now) / 100 % 100) - 1;
  if(lastMonth >= 1) {
    energyAmountUnit(a, sizeof(a), ytd, v.unit); energyAmount(b, sizeof(b), lastYtd);
    const uint16_t ink = energyDelta(dl, sizeof(dl), !isnan(ytd) && lastYtd > 0 ? ytd / lastYtd - 1 : NAN);
    if(lastMonth == 1) snprintf(s, sizeof(s), "1월 %s · 작년 같은 기간 %s", a, b);
    else snprintf(s, sizeof(s), "1~%d월 %s · 작년 같은 기간 %s", lastMonth, a, b);
    text(EN_L, 492, s, MUTED, FONT_CAPTION);
    if(*dl) text(EN_L + textWidth(s, FONT_CAPTION) + 10, 492, dl, ink, FONT_CAPTION);
  }
}

void drawEnergy() {
  for(int k = 0; k < ENERGY_KINDS; ++k) {
    const int x = EN_CHIP_X + k * (EN_CHIP_W + EN_CHIP_GAP);
    const bool on = k == energyKind;
    shape(x, EN_CHIP_Y, EN_CHIP_W, EN_CHIP_H, EN_CHIP_H / 2, on ? ACCENT : WHITE, on ? 256 : 30);
    centerText(x, EN_CHIP_Y + (EN_CHIP_H - FONT_BODY.height) / 2, EN_CHIP_W, ENERGY_NAMES[k], on ? ON_ACCENT : TEXT);
  }
  for(int i = 0; i < 4; ++i) {
    const int x = EN_TAB_X[i], w = EN_TAB_X[i + 1] - x;
    const bool on = i == energyMode;
    centerText(x, EN_CHIP_Y + (EN_CHIP_H - FONT_CAPTION.height) / 2 - 2, w, EN_TABS[i], on ? TEXT : MUTED, FONT_CAPTION);
    if(on) shape(x + 10, EN_CHIP_Y + EN_CHIP_H - 6, w - 20, 3, 1, ACCENT);
  }
  glass(224, 190, 776, 342, 26);
  if(!energy || !clockReady()) {
    centerText(224, 350, 776, clockReady() ? "에너지 기록을 기다리는 중" : "시계 맞추는 중", FAINT);
    return;
  }
  const uint32_t now = uint32_t(time(nullptr));
  EnergyView v; energyView(*energy, energyKind, now, v);
  const EnergyEstimate est = energyEstimate(*energy, energyKind, now, v);
  const bool posted = energyPostedFor(energyKind);
  if(energyMode == 0) energySummary(v, est, now, posted);
  else if(energyMode == 1) energyDailyView(v, now, posted);
  else if(energyMode == 2) energyMonthlyView(v, est, now);
  else energyYearlyView(v, est, now);
  // under the panel: the meter itself and how fresh it is
  char line[160], a[24], b[24], c[32] = "";
  energyAmountUnit(a, sizeof(a), v.latest, v.unit);
  if(v.changedAt) energyClock(b, sizeof(b), v.changedAt); else snprintf(b, sizeof(b), "—");
  if(!isnan(v.rate) && !v.stale) { char r[24]; energyAmountUnit(r, sizeof(r), v.rate, v.unit); snprintf(c, sizeof(c), " · 최근 %s/시간", r); }
  snprintf(line, sizeof(line), "검침 %s · 서버 갱신 %s%s%s", a, b, c, energyKind == 4 ? " · 난방 단위는 확인 전" : "");
  text(224, 554, line, FAINT, FONT_CAPTION);
}
bool energyTap(int x, int y) {
  for(int k = 0; k < ENERGY_KINDS; ++k) {
    const int cx = EN_CHIP_X + k * (EN_CHIP_W + EN_CHIP_GAP);
    if(inside(x, y, cx, EN_CHIP_Y, EN_CHIP_W, EN_CHIP_H)) { if(k != energyKind) { energyKind = k; dirty = true; } return true; }
  }
  for(int i = 0; i < 4; ++i)
    if(inside(x, y, EN_TAB_X[i], EN_CHIP_Y - 6, EN_TAB_X[i + 1] - EN_TAB_X[i], EN_CHIP_H + 12)) { if(i != energyMode) { energyMode = i; dirty = true; } return true; }
  return false;
}
// The home page's line: electricity today, this month and the month's end. false: nothing to show yet.
bool energyHomeText(char* out, size_t n) {
  if(!energy || !clockReady() || !energyVisible()) return false;
  const uint32_t now = uint32_t(time(nullptr));
  EnergyView v; energyView(*energy, 0, now, v);
  const EnergyEstimate est = energyEstimate(*energy, 0, now, v);
  if(isnan(v.today) && isnan(est.soFar)) return false;
  char a[24], b[24], c[24];
  energyAmount(a, sizeof(a), v.today); energyAmount(b, sizeof(b), est.soFar); energyAmount(c, sizeof(c), est.estimate);
  snprintf(out, n, "전기 %s %s · 이번 달 %s · 월말 예상 %s kWh", energyPostedFor(0) ? "어제" : "오늘", a, b, c);
  return true;
}

// Settings: one panel of rows; only the panel scrolls (a drag inside it), the rest of the screen stays. Rows outside
// the panel are not drawn and take no touch (gfxClip). User request 2026-12-11.
enum SetRow : uint8_t { SR_BRIGHT, SR_DIM, SR_DIMTIME, SR_OFFTIME, SR_HOME, SR_RING, SR_TUNE, SR_VOLUME, SR_RECORD,
                        SR_GOAL_E, SR_GOAL_G, SR_GOAL_W, SR_GOAL_H, SR_PLACE, SR_TOUCH, SR_WALLPAD, SR_SOFTWARE, SR_BUTTONS,
                        SR_COUNT };
constexpr int SET_X = 224, SET_Y = 126, SET_W = 776, SET_H = 420, SET_TOP = 132, SET_BOTTOM = 540;
constexpr int SET_MINUS_X = 716, SET_PLUS_X = 940, SET_BTN_R = 24;
int settingsScroll = 0;
int setRowHeight(int r) { return r == SR_BRIGHT ? 124 : r == SR_BUTTONS ? 88 : 66; }
int settingsMaxScroll() {
  int total = 0;
  for(int r = 0; r < SR_COUNT; ++r) total += setRowHeight(r);
  return std::max(0, total - (SET_BOTTOM - SET_TOP));
}
void setDurationText(char* out, size_t n, uint32_t seconds) {
  if(seconds < 60) snprintf(out, n, "%lu초", (unsigned long)seconds);
  else if(seconds < 3600) snprintf(out, n, "%lu분", (unsigned long)(seconds / 60));
  else snprintf(out, n, "%lu시간", (unsigned long)(seconds / 3600));
}
void setGoalText(char* out, size_t n, int k) {
  if(!cfg.goal[k]) snprintf(out, n, "없음"); else snprintf(out, n, "%u %s", unsigned(cfg.goal[k]), k == 0 ? "kWh" : "㎥");
}
void setStepper(int cy, const char* label, const char* value, bool known = true) {
  text(290, cy - FONT_BODY.height / 2, label, TEXT);
  roundButton(SET_MINUS_X, cy, SET_BTN_R, ICON_MINUS);
  centerText(SET_MINUS_X + 30, cy - FONT_BODY.height / 2, SET_PLUS_X - SET_MINUS_X - 60, value, known ? ACCENT : MUTED);
  roundButton(SET_PLUS_X, cy, SET_BTN_R, ICON_PLUS);
}
void setToggle(int cy, const char* label, bool on, const char* note = nullptr) {
  text(290, cy - FONT_BODY.height / 2, label, TEXT);
  if(note) rightText(884, cy - FONT_CAPTION.height / 2, note, FAINT, FONT_CAPTION);
  shape(904, cy - 17, 64, 34, 17, on ? ACCENT : WHITE, on ? 256 : 40);
  circle(on ? 951 : 921, cy, 13, on ? ON_ACCENT : WHITE, on ? 256 : 200);
}
// The update line under the version: up to date (and when), fetching, ready, cannot check, failed.
void otaStateText(const OtaView& v, char* out, size_t n, uint16_t& ink) {
  char name[40];
  if(*v.offerName && strcmp(v.offerName, otaVersion())) snprintf(name, sizeof(name), "%s", v.offerName);
  else { char b[24]; otaBuildText(v.offer, b, sizeof(b)); snprintf(name, sizeof(name), "%s (빌드 %s)", otaVersion(), b); }
  ink = MUTED;
  if(v.phase == 1 || v.phase == 2 || v.phase == 3 || v.waiting) snprintf(out, n, "새 버전 %s 받는 중 %u%%", name, unsigned(v.percent));
  else if(v.phase == 4 || v.phase == 5) { snprintf(out, n, "새 버전 %s 준비됨 · 화면이 꺼지면 자동 설치", name); ink = ACCENT; }
  else if(v.rolledBack) { snprintf(out, n, "업데이트 실패 · 새 버전이 실행되지 않아 되돌림"); ink = WARN; }
  else if(v.phase == 6) { snprintf(out, n, "업데이트 실패 · %s", v.why); ink = WARN; }
  else if(!v.seen) snprintf(out, n, "업데이트 확인 불가");
  else {
    ink = ACCENT;
    struct tm t;
    const time_t at = v.installedAt;
    if(at && localtime_r(&at, &t)) snprintf(out, n, "최신 버전 · %d월 %d일 %02d:%02d에 설치됨", t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min);
    else snprintf(out, n, "최신 버전");
  }
}
void drawSetRow(int r, int y0) {
  const int cy = y0 + setRowHeight(r) / 2;
  char v[40];
  switch(r) {
    case SR_BRIGHT: {
      icon(ICON_SUN, S24, 256, y0 + 22, MUTED);
      text(290, y0 + 20, "화면 밝기", TEXT);
      snprintf(v, sizeof(v), "%d%%", brightness); rightText(968, y0 + 20, v, ACCENT);
      const int by = y0 + 84;
      roundButton(286, by, 28, ICON_MINUS);
      shape(332, by - 4, 584, 8, 4, WHITE, 40);
      const int fill = 584 * brightness / 100;
      shape(332, by - 4, fill, 8, 4, ACCENT);
      circle(332 + fill, by, 13, WHITE);
      roundButton(938, by, 28, ICON_PLUS);
      break;
    }
    case SR_DIM: icon(ICON_MOON, S24, 256, cy - 12, MUTED); snprintf(v, sizeof(v), "%d%%", cfg.dimPercent); setStepper(cy, "대기 화면 밝기", v); break;
    case SR_DIMTIME: setDurationText(v, sizeof(v), DIM_STEPS[cfg.dimStep]); setStepper(cy, "대기 화면까지", v); break;
    case SR_OFFTIME:
      if(OFF_STEPS[cfg.offStep]) setDurationText(v, sizeof(v), OFF_STEPS[cfg.offStep]); else snprintf(v, sizeof(v), "끄지 않음");
      setStepper(cy, "화면 끄기까지", v, OFF_STEPS[cfg.offStep] != 0);
      break;
    case SR_HOME: setToggle(cy, "대기 때 홈 화면으로", cfg.homeOnIdle); break;
    case SR_RING: icon(ICON_BELL, S24, 256, cy - 12, MUTED); setToggle(cy, "벨소리", cfg.ringOn, soundStatus().codec ? nullptr : "스피커 응답 없음"); break;
    case SR_TUNE: setStepper(cy, "벨소리 종류", SOUND_TUNE_NAMES[cfg.tune]); break;
    case SR_VOLUME: snprintf(v, sizeof(v), "%d%%", cfg.ringVolume); setStepper(cy, "벨소리 크기", v); break;
    case SR_RECORD: {
      const ClipStatus cs = clipStatus();
      icon(ICON_DOOR, S24, 256, cy - 12, MUTED);
      setToggle(cy, "방문 녹화", cfg.record, cs.card ? nullptr : "SD 카드 없음");
      break;
    }
    case SR_GOAL_E: case SR_GOAL_G: case SR_GOAL_W: case SR_GOAL_H: {
      const int k = r - SR_GOAL_E;
      char label[40]; snprintf(label, sizeof(label), "월 목표 · %s", ENERGY_NAMES[k]);
      setGoalText(v, sizeof(v), k);
      if(k == 0) icon(ICON_POWER, S24, 256, cy - 12, MUTED);
      setStepper(cy, label, v, cfg.goal[k] != 0);
      break;
    }
    case SR_PLACE: {
      icon(ICON_HOME, S24, 256, cy - 12, MUTED);
      text(290, cy - FONT_BODY.height / 2, "위치", TEXT);
      float la, lo; char place[48];
      weatherLocation(la, lo, place, sizeof(place));
      const bool pending = weatherLocationPending();
      const Font& pf = (pending || !*place) ? FONT_CAPTION : textFont();   // a looked-up place name: any Hangul syllable
      rightText(852, cy - pf.height / 2, pending ? "위치 확인 중" : (*place ? place : "인터넷 주소로 추정"), pending ? WARN : MUTED, pf);
      button(868, cy - 24, 100, 48, "변경", WHITE, 34, TEXT);
      break;
    }
    case SR_TOUCH:
      icon(ICON_CHECK, S24, 256, cy - 12, touchOk ? ACCENT : WARN);
      text(290, cy - FONT_BODY.height / 2, "터치", TEXT);
      rightText(968, cy - FONT_CAPTION.height / 2, touchOk ? "정상" : "확인 필요", touchOk ? ACCENT : WARN, FONT_CAPTION);
      break;
    case SR_WALLPAD: {
      icon(ICON_BUILDING, S24, 256, cy - 12, wallpadLive() ? ACCENT : MUTED);
      text(290, cy - FONT_BODY.height / 2, "월패드", TEXT);
      // Three columns, right-aligned as a group: RS485 (EW11 or through LANcap), LANcap, the wallpad itself
      // (-.-.-.- = not known yet). Under each link, in small type: its signal and packet count (modulo 10000).
      const LancapStatus lc = lancapStatus();
      const Font& small = FONT_SMALL.count ? FONT_SMALL : FONT_CAPTION;
      char top[3][32], bottom[3][40];
      uint16_t ink[3];
      if(wallpad.viaLancap) snprintf(top[0], sizeof(top[0]), "RS485 LANcap");
      else snprintf(top[0], sizeof(top[0]), "RS485 %s", *WALLPAD_HOST ? WALLPAD_HOST : "-.-.-.-");
      if(wallpad.viaLancap && wallpad.state==WALLPAD_CONNECTED) {   // no link of its own: the panel's Wi-Fi signal says nothing here
        snprintf(bottom[0], sizeof(bottom[0]), "LANcap 경유 · 패킷 %lu", (unsigned long)(wallpad.packets % 10000));
      } else if(wallpad.state==WALLPAD_CONNECTED) {
        char medium[16];
        if(wallpad.wifi) snprintf(medium, sizeof(medium), "WiFi %ddBm", wallpad.rssi); else snprintf(medium, sizeof(medium), "유선");
        snprintf(bottom[0], sizeof(bottom[0]), "%s · 패킷 %lu", medium, (unsigned long)(wallpad.packets % 10000));
      } else snprintf(bottom[0], sizeof(bottom[0]), "%s", wallpadStatusText());
      ink[0] = wallpadLive() ? ACCENT : MUTED;
      if(lc.connected) {
        snprintf(top[1], sizeof(top[1]), "LANcap %s", IPAddress(lc.peer).toString().c_str());
        char sig[8] = "-";
        if(lancapRssi) snprintf(sig, sizeof(sig), "%d", lancapRssi);
        snprintf(bottom[1], sizeof(bottom[1]), "WiFi %sdBm · 패킷 %lu", sig, (unsigned long)(lc.lines % 10000));
      } else {
        snprintf(top[1], sizeof(top[1]), "LANcap -.-.-.-");
        snprintf(bottom[1], sizeof(bottom[1]), "%s", lc.enabled ? "연결 대기" : "꺼짐");
      }
      ink[1] = lc.connected ? ACCENT : MUTED;
      snprintf(top[2], sizeof(top[2]), "월패드 %s", *wallpadAddr ? wallpadAddr : "-.-.-.-");
      bottom[2][0] = 0;
      ink[2] = *wallpadAddr ? TEXT : FAINT;
      constexpr int COL_GAP = 22;
      int colW[3], total = 2 * COL_GAP;
      for(int k = 0; k < 3; ++k) {
        colW[k] = max(textWidth(top[k], FONT_CAPTION), textWidth(bottom[k], small));
        total += colW[k];
      }
      const int y = cy - (FONT_CAPTION.height + small.height) / 2;
      for(int k = 0, x = 968 - total; k < 3; x += colW[k] + COL_GAP, ++k) {
        text(x, y, top[k], ink[k], FONT_CAPTION);
        if(*bottom[k]) text(x, y + FONT_CAPTION.height, bottom[k], MUTED, small);
      }
      break;
    }
    case SR_SOFTWARE: {   // the version and the update state (same wording as the tab app)
      OtaView ov; otaView(ov);
      char top[64], bottom[128], built[24];
      otaBuildText(ov.own, built, sizeof(built));
      snprintf(top, sizeof(top), "버전 %s · 빌드 %s", otaVersion(), built);
      uint16_t ink = MUTED;
      otaStateText(ov, bottom, sizeof(bottom), ink);
      icon(ICON_GEAR, S24, 256, cy - 12, ink == ACCENT ? ACCENT : MUTED);
      text(290, cy - FONT_BODY.height / 2, "소프트웨어", TEXT);
      const Font& small = FONT_SMALL.count ? FONT_SMALL : FONT_CAPTION;
      const int y = cy - (FONT_CAPTION.height + small.height) / 2;
      rightText(968, y, top, TEXT, FONT_CAPTION);
      rightText(968, y + FONT_CAPTION.height, bottom, ink, small);
      break;
    }
    case SR_BUTTONS:
      button(256, y0 + 16, 256, 56, demo ? "체험 종료" : "체험 시작", demo ? WARN : WHITE, demo ? 256 : 34, demo ? ON_WARN : TEXT);
      if(demo) button(528, y0 + 16, 256, 56, "방문 호출 시험", WHITE, 34, TEXT, ICON_BELL);
      button(800, y0 + 16, 168, 56, "Wi-Fi", WHITE, 34, TEXT);
      break;
  }
}
void drawSettings() {
  glass(SET_X, SET_Y, SET_W, SET_H, 26);
  settingsScroll = std::min(settingsMaxScroll(), std::max(0, settingsScroll));
  gfxClip(SET_TOP, SET_BOTTOM);
  int y = SET_TOP - settingsScroll;
  for(int r = 0; r < SR_COUNT; ++r) {
    const int h = setRowHeight(r);
    if(y + h > SET_TOP && y < SET_BOTTOM) {
      if(r) divider(256, y, 712);
      drawSetRow(r, y);
    }
    y += h;
  }
  gfxClip(0, SCREEN_H);
  const int span = SET_BOTTOM - SET_TOP - 24, maxScroll = settingsMaxScroll();   // where the panel is in the list
  if(maxScroll > 0) {
    const int thumb = std::max(40, span * (SET_BOTTOM - SET_TOP) / (maxScroll + SET_BOTTOM - SET_TOP));
    shape(986, SET_TOP + 12, 4, span, 2, WHITE, 24);
    shape(986, SET_TOP + 12 + (span - thumb) * settingsScroll / maxScroll, 4, thumb, 2, WHITE, 120);
  }
  text(224, 554, demo ? "체험 모드는 화면에서만 동작하며 실제 기기를 제어하지 않습니다" : "위아래로 밀어 더 많은 설정을 볼 수 있습니다", FAINT, FONT_CAPTION);
}
void settingsApplySound(bool preview) {
  soundSet(cfg.tune, cfg.ringVolume);
  soundTestAt = 0;
  soundPreviewPending = preview && cfg.ringOn && activeRing < 0;   // one cycle of it, from when it is ready (the loop)
}
bool settingsFront();
void settingsTap(int x, int y) {
  if(!inside(x, y, SET_X, SET_TOP, SET_W, SET_BOTTOM - SET_TOP)) return;
  int y0 = SET_TOP - settingsScroll, r = 0;
  for(; r < SR_COUNT; ++r) { const int h = setRowHeight(r); if(y < y0 + h) break; y0 += h; }
  if(r == SR_COUNT) return;
  const int h = setRowHeight(r), cy = y0 + h / 2;
  const bool minus = inside(x, y, SET_MINUS_X - 34, y0, 68, h), plus = inside(x, y, SET_PLUS_X - 34, y0, 70, h);
  const bool toggle = inside(x, y, 868, y0, 108, h);
  const int step = plus ? 1 : minus ? -1 : 0;
  auto flashStep = [&]() { const int cx = plus ? SET_PLUS_X : SET_MINUS_X; flash(cx - SET_BTN_R, cy - SET_BTN_R, 2 * SET_BTN_R, 2 * SET_BTN_R, SET_BTN_R); };
  const PanelConfig before = cfg;
  switch(r) {
    case SR_BRIGHT: {
      const int was = brightness, by = y0 + 84;
      if(insideCircle(x, y, 286, by, 36)) { flash(258, by - 28, 56, 56, 28); brightness = std::max(10, brightness - 10); }
      else if(insideCircle(x, y, 938, by, 36)) { flash(910, by - 28, 56, 56, 28); brightness = std::min(100, brightness + 10); }
      else if(inside(x, y, 332, by - 24, 584, 48)) brightness = std::min(100, std::max(10, ((x - 332) * 100 / 584 + 5) / 10 * 10));
      if(brightness != was) {
        panelBrightness(brightness);
        Preferences p; if(p.begin("panel", false)) { p.putUChar("bright", uint8_t(brightness)); p.end(); }
      }
      break;
    }
    case SR_DIM: if(step) { flashStep(); cfg.dimPercent = uint8_t(std::min(50, std::max(5, int(cfg.dimPercent) + step * 5))); } break;
    case SR_DIMTIME: if(step) { flashStep(); cfg.dimStep = uint8_t(std::min(int(sizeof(DIM_STEPS) / sizeof(DIM_STEPS[0])) - 1, std::max(0, int(cfg.dimStep) + step))); } break;
    case SR_OFFTIME: if(step) { flashStep(); cfg.offStep = uint8_t(std::min(int(sizeof(OFF_STEPS) / sizeof(OFF_STEPS[0])) - 1, std::max(0, int(cfg.offStep) + step))); } break;
    case SR_HOME: if(toggle) cfg.homeOnIdle = !cfg.homeOnIdle; break;
    case SR_RING: if(toggle) { cfg.ringOn = !cfg.ringOn; if(!cfg.ringOn) soundTestAt = 0; } break;
    case SR_TUNE: if(step) { flashStep(); cfg.tune = uint8_t((int(cfg.tune) + step + SOUND_TUNES) % SOUND_TUNES); settingsApplySound(true); } break;
    case SR_VOLUME:
      if(step) { flashStep(); cfg.ringVolume = uint8_t(std::min(100, std::max(10, int(cfg.ringVolume) + step * 10))); settingsApplySound(cfg.ringVolume != before.ringVolume); }
      break;
    case SR_RECORD: if(toggle) cfg.record = !cfg.record; break;
    case SR_GOAL_E: case SR_GOAL_G: case SR_GOAL_W: case SR_GOAL_H:
      if(step) {
        const int k = r - SR_GOAL_E, unit = k == 0 ? 50 : 1, most = k == 0 ? 2000 : 200;
        flashStep(); cfg.goal[k] = uint16_t(std::min(most, std::max(0, int(cfg.goal[k]) + step * unit)));
        if(cfg.goal[k] != before.goal[k]) shareGoals();   // every panel shows the same goals
      }
      break;
    case SR_PLACE: if(inside(x, y, 860, y0, 116, h)) { flash(868, cy - 24, 100, 48); openPicker(); } break;
    case SR_BUTTONS:
      if(inside(x, y, 256, y0 + 16, 256, 56)) { flash(256, y0 + 16, 256, 56); setDemo(!demo); }
      else if(inside(x, y, 800, y0 + 16, 168, 56)) { flash(800, y0 + 16, 168, 56); wifiOpen(); }
      else if(demo && inside(x, y, 528, y0 + 16, 256, 56)) addRing(int(totalRings % 3));
      break;
    default: break;
  }
  if(memcmp(&before, &cfg, sizeof(cfg))) cfgSave();
}

int ringButtonY = 412;   // where drawRingOverlay put 확인 (taps use the same)
void drawRingOverlay(bool dim = true) {
  if(dim) dimFrame();
  char ago[24], line[112]; formatAgo(ago, sizeof(ago), activeRingAt);   // Hangul is 3 bytes a character
  if(!activeFromLancap) snprintf(line, sizeof(line), "일방 호출 · %s", ago);
  else if(doorStatus[0]) snprintf(line, sizeof(line), "%s", doorStatus);
  else if(doorHangupAt) {
    snprintf(line, sizeof(line), "문 열기 보냄 · %lu초 뒤 끊습니다", (unsigned long)((doorHangupLeftMs() + 999) / 1000));
  } else if(doorTalk == TALK_ON) snprintf(line, sizeof(line), "통화 중 · 이 패널은 음성 없음");
  else if(doorTalk == TALK_ANSWERING) snprintf(line, sizeof(line), "받는 중...");
  else snprintf(line, sizeof(line), "%s · 받으면 영상과 문 열기 (음성 없음)", ago);
  int vw = 0, vh = 0;
  const uint16_t* picture = activeFromLancap ? videoAcquire(vw, vh) : nullptr;
  if(picture) {   // the door station's camera (LANcap video): taller popup, the picture on top
    shape(262, 16, 500, 568, 34, GLASS, dim ? 236 : 256);   // on the plain call screen: opaque (no blending)
    shape(262, 16, 500, 568, 34, WARN, 200, 2);
    shape(334, 38, VIDEO_BOX_W + 4, VIDEO_BOX_H + 4, 6, BLACK);
    crumbUi(5);
    blit(336 + (VIDEO_BOX_W - vw) / 2, 40 + (VIDEO_BOX_H - vh) / 2, picture, vw, vh, VIDEO_BOX_W);
    videoRelease();
    centerText(262, 342, 500, "방문 호출", WARN, FONT_CAPTION);
    centerText(262, 366, 500, doorNames[activeRing], TEXT, FONT_TITLE);
    centerText(262, 414, 500, line, MUTED, FONT_CAPTION);
    ringButtonY = 490;
  } else {
    shape(262, 88, 500, 424, 34, GLASS, 236);
    shape(262, 88, 500, 424, 34, WARN, 200, 2);
    circle(512, 178, 52, WARN, 40);
    circle(512, 178, 40, WARN);
    iconCenter(doorIcons[activeRing], S56, 512, 178, ON_WARN);
    centerText(262, 252, 500, "방문 호출", WARN, FONT_CAPTION);
    centerText(262, 282, 500, doorNames[activeRing], TEXT, FONT_TITLE);
    centerText(262, 330, 500, line, MUTED, FONT_CAPTION);
    ringButtonY = 412;
  }
  if(!activeFromLancap) { button(382, ringButtonY, 260, 68, "확인", ACCENT, 256, ON_ACCENT, ICON_CHECK); return; }
  // LANcap call: left = 받기 / 문 열기 (dimmed while its result is pending), right = 닫기 (this screen only) / 끊기
  const bool waiting = doorTalk == TALK_ANSWERING || doorOpenAt;
  const char* left = doorTalk == TALK_NONE ? "받기" : doorTalk == TALK_ANSWERING ? "받는 중" : doorOpenAt ? "보내는 중" : "문 열기";
  if(waiting) button(282, ringButtonY, 220, 68, left, WHITE, 20, FAINT);
  else button(282, ringButtonY, 220, 68, left, ACCENT, 256, ON_ACCENT, doorTalk == TALK_ON ? ICON_DOOR : ICON_HEADSET);
  button(522, ringButtonY, 220, 68, doorTalk == TALK_NONE ? "닫기" : "끊기", WHITE, 34, TEXT);
}
// Popup taps (buttons are where drawRingOverlay put them).
bool inside(int x,int y,int bx,int by,int w,int h);
void ringTap(int x, int y) {
  if(!activeFromLancap) { if(inside(x,y,382,ringButtonY,260,68)) { flash(382,ringButtonY,260,68); dismissRing(); } return; }
  if(inside(x, y, 282, ringButtonY, 220, 68)) {
    if(doorTalk == TALK_NONE && doorStation[0]) {
      flash(282, ringButtonY, 220, 68);
      char cmd[24]; snprintf(cmd, sizeof(cmd), "ANSWER|%s", doorStation);
      if(lancapSend(cmd)) { doorTalk = TALK_ANSWERING; doorTalkAt = millis(); doorStatus[0] = 0; }
      else snprintf(doorStatus, sizeof(doorStatus), "LANcap 연결이 없어 받을 수 없습니다");
    } else if(doorTalk == TALK_ON && !doorOpenAt) {
      flash(282, ringButtonY, 220, 68);
      if(lancapSend("OPEN")) { doorOpenAt = millis() | 1; doorStatus[0] = 0; }
      else snprintf(doorStatus, sizeof(doorStatus), "LANcap 연결이 없어 문 열기를 보내지 못했습니다");
    }
  } else if(inside(x, y, 522, ringButtonY, 220, 68)) {
    flash(522, ringButtonY, 220, 68);
    if(doorTalk == TALK_NONE) dismissRing(); else doorHangup();
  }
}

// Debug timing (serial PERF): render time and the longest gap between loop passes.
uint32_t perfRenderUs = 0, perfRenderMaxUs = 0, perfLoopGapMaxMs = 0, perfLoopAt = 0, perfRenders = 0;
// ---------- the player: a recording from the visit log, full screen ----------
// LANcap's recordings play over the video link from any second (bar, 10 s back / on, a tap on the picture pauses)
// with their voices on the speaker; this panel's own (SD card, when LANcap could not record) from the start, silent.
bool playable(const Ring& r) { return (r.rec && !(r.recFlags & RF_RUN)) || (r.clip && r.clipHas); }
void recWhen(char* out, size_t n, uint64_t at) {
  const time_t t = time_t(epochMsOfAt(at) / 1000);
  struct tm lt; localtime_r(&t, &lt);
  snprintf(out, n, "%d월 %d일 %s요일 %02d:%02d:%02d", lt.tm_mon + 1, lt.tm_mday, WEEKDAYS[lt.tm_wday], lt.tm_hour, lt.tm_min, lt.tm_sec);
}
void playerStop() {
  if(!pl.open) return;
  if(pl.lancap) recPlayStop(false); else clipViewClose();
}
void playerStart(const Ring& r) {
  const Ring e = r;   // r may be an entry of the log: copied before anything changes
  playerStop();
  pl = Player();
  pl.open = true; pl.at = e.at; pl.door = e.door; pl.flags = e.recFlags; pl.sec = e.recSec;
  snprintf(pl.note, sizeof(pl.note), "%s", e.note);
  pl.rec = e.rec; pl.clip = e.clip; pl.clipHas = e.clipHas;
  pl.lancap = e.rec && !(e.recFlags & RF_RUN);
  flashUntil = 0;   // the tapped row's outline does not belong on the picture
  if(pl.lancap) recPlayStart(pl.rec, 0); else if(pl.clipHas & 1) clipPlay(pl.clip); else clipShowPhoto(pl.clip);
  dirty = true;
}
void playerClose() { playerStop(); pl.open = false; pl.confirmDel = false; dirty = true; }
int playerIndex() {
  for(int i = 0; i < ringCount; ++i)
    if(pl.lancap ? rings[i].rec == pl.rec : (pl.clip && rings[i].clip == pl.clip)) return i;
  return -1;
}
int playerNeighbour(int d) {   // -1 newer, +1 older: the next entry with a recording (-1: none)
  const int i = playerIndex();
  if(i < 0) return -1;
  for(int j = i + d; j >= 0 && j < ringCount; j += d) if(playable(rings[j])) return j;
  return -1;
}
struct PlayerView { uint32_t posMs, totalMs; bool playing, ended, seekable; const char* status; };
PlayerView playerView() {
  PlayerView v = {0, 0, false, false, false, ""};
  if(pl.lancap) {
    const RecPlayStatus s = recPlayStatus();
    v.totalMs = (s.totalSec ? s.totalSec : pl.sec) * 1000u;
    v.posMs = pl.paused ? pl.pausedMs : s.posMs;
    v.playing = !pl.paused && (s.state == RECPLAY_PLAYING || s.state == RECPLAY_ASKING);
    v.ended = !pl.paused && s.state == RECPLAY_ENDED;
    v.seekable = true;
    if(pl.paused) v.status = "멈춤";
    else if(s.state == RECPLAY_ASKING) v.status = "불러오는 중";
    else if(v.ended) {
      v.status = !strcmp(s.end, "end") ? "끝" : !strcmp(s.end, "stop") ? "멈춤" : !strcmp(s.end, "call") ? "통화가 와서 멈춤" :
                 !strcmp(s.end, "gone") ? "녹화가 없습니다" : !strcmp(s.end, "busy") ? "지금은 재생할 수 없음" :
                 !strcmp(s.end, "link") ? "연결이 끊겼습니다" : !strcmp(s.end, "noanswer") ? "LANcap 응답 없음" : "재생 실패";
      if(!strcmp(s.end, "end")) v.posMs = v.totalMs;
    }
  } else {
    uint32_t seq, pos, dur;
    const ClipView c = clipViewState(seq, pos, dur);
    v.posMs = pos; v.totalMs = dur; v.playing = c == VIEW_PLAYING || c == VIEW_LOADING; v.ended = c == VIEW_PAUSED_END;
    v.status = c == VIEW_LOADING ? "불러오는 중" : c == VIEW_FAILED ? "열지 못했습니다" : c == VIEW_PAUSED_END ? "끝" :
               c == VIEW_PHOTO ? (pl.clipHas & 1 ? "첫 화면 사진" : "사진만 남음 (영상은 지워짐)") : "";
  }
  if(v.totalMs && v.posMs > v.totalMs) v.posMs = v.totalMs;
  return v;
}
// A picture twice as large (352 x 288 -> 704 x 576), straight into the frame.
void blit2x(int x0, int y0, const uint16_t* px, int w, int h, int stride) {
  if(x0 < 0 || x0 + 2 * w > SCREEN_W) return;
  for(int y = 0; y < h; ++y) {
    const int fy = y0 + 2 * y;
    if(fy < 0 || fy + 1 >= SCREEN_H) continue;
    uint16_t* o = frame + fy * SCREEN_W + x0;
    const uint16_t* s = px + y * stride;
    for(int x = 0; x < w; ++x) o[2 * x] = o[2 * x + 1] = s[x];
    memcpy(o + SCREEN_W, o, size_t(w) * 4);
  }
}
constexpr int PL_X = 744, PL_W = 264;
void drawPlayer() {
  std::fill(frame, frame + SCREEN_W * SCREEN_H, rgb(0x05070F));
  const PlayerView v = playerView();
  int w = 0, h = 0;
  if(pl.lancap) {
    pl.viewSeq = videoSeq();
    const uint16_t* px = videoAcquire(w, h);
    if(px) { blit2x(16 + (704 - 2 * w) / 2, 12 + (576 - 2 * h) / 2, px, w, h, VIDEO_BOX_W); videoRelease(); }
    else centerText(16, 290, 704, !(pl.flags & RF_VIDEO) ? "그림 없이 소리만 녹화됨" : *v.status ? v.status : "불러오는 중", MUTED);
  } else {
    uint32_t seq, pos, dur; clipViewState(seq, pos, dur); pl.viewSeq = seq;
    const uint16_t* px = clipViewAcquire(w, h);
    if(px) { blit(16 + (704 - w) / 2, 12 + (576 - h) / 2, px, w, h, w); clipViewRelease(); }
    else centerText(16, 290, 704, *v.status ? v.status : "불러오는 중", MUTED);
  }
  char line[112];
  recWhen(line, sizeof(line), pl.at);
  text(PL_X, 24, line, TEXT, FONT_CAPTION);
  snprintf(line, sizeof(line), "%s%s%s", doorNames[pl.door], pl.note[0] ? " · " : "", pl.note);
  text(PL_X, 56, line, MUTED, FONT_CAPTION);
  const char* voice = !pl.lancap ? "소리 없음 (이 패드 녹화)" :
                      (pl.flags & (RF_CALLER | RF_HOME)) == (RF_CALLER | RF_HOME) ? "소리: 방문자 · 집" :
                      pl.flags & RF_CALLER ? "소리: 방문자" : pl.flags & RF_HOME ? "소리: 집" : "소리 없음";
  text(PL_X, 88, voice, FAINT, FONT_CAPTION);
  // where it is: the bar (a tap moves there) and the time
  const float f = v.totalMs ? std::min(1.0f, float(v.posMs) / float(v.totalMs)) : 0;
  shape(PL_X, 150, PL_W, 8, 4, WHITE, 40);
  if(f > 0) shape(PL_X, 150, std::max(8, int(PL_W * f)), 8, 4, v.seekable ? ACCENT : MUTED, 256);
  if(v.seekable) circle(PL_X + int(PL_W * f), 154, 11, ACCENT);
  char a[16], b[16]; fmtDuration(a, sizeof(a), v.posMs / 1000); fmtDuration(b, sizeof(b), (v.totalMs + 999) / 1000);
  snprintf(line, sizeof(line), "%s / %s", a, b);
  text(PL_X, 176, line, TEXT, FONT_CAPTION);
  if(*v.status) rightText(PL_X + PL_W, 176, v.status, v.playing ? ACCENT : MUTED, FONT_CAPTION);
  const uint16_t seekInk = v.seekable ? TEXT : FAINT;
  button(PL_X, 228, 80, 64, "-10초", WHITE, 34, seekInk);
  button(PL_X + 92, 228, 80, 64, v.playing ? "멈춤" : v.ended ? "다시" : "재생", ACCENT, 256, ON_ACCENT);
  button(PL_X + 184, 228, 80, 64, "+10초", WHITE, 34, seekInk);
  button(PL_X, 312, 126, 64, "이전", WHITE, 34, playerNeighbour(-1) >= 0 ? TEXT : FAINT);
  button(PL_X + 138, 312, 126, 64, "다음", WHITE, 34, playerNeighbour(1) >= 0 ? TEXT : FAINT);
  button(PL_X, 396, PL_W, 64, "삭제", WHITE, 34, WARN);
  button(PL_X, 480, PL_W, 64, "닫기", WHITE, 34, TEXT);
  if(pl.confirmDel) {
    dimFrame();
    glass(272, 196, 480, 260, 28, 236);
    centerText(272, 228, 480, "이 녹화를 지울까요?", TEXT, FONT_TITLE);
    centerText(272, 290, 480, pl.lancap ? "LANcap에서 지우면 모든 패드에서 지워집니다" : "이 패드의 SD 카드에서 지워집니다",
               MUTED, FONT_CAPTION);
    button(296, 366, 200, 64, "취소", WHITE, 34, TEXT);
    button(528, 366, 200, 64, "지우기", WARN, 256, ON_WARN);
  }
}
uint64_t clipDeleteId = 0; uint32_t clipDeleteAt = 0;   // this panel's recording to remove once its viewer is closed
void playerSeek(int32_t sec) {
  const PlayerView v = playerView();
  const int32_t last = v.totalMs >= 1000 ? int32_t(v.totalMs / 1000) - 1 : 0;
  sec = std::max<int32_t>(0, std::min(sec, last));
  pl.paused = false;
  recPlayStart(pl.rec, uint32_t(sec));
}
void playerTap(int x, int y) {
  if(pl.confirmDel) {
    if(inside(x, y, 296, 366, 200, 64)) { flash(296, 366, 200, 64); pl.confirmDel = false; }
    else if(inside(x, y, 528, 366, 200, 64)) {
      flash(528, 366, 200, 64);
      if(pl.lancap) {
        char l[32]; snprintf(l, sizeof(l), "REC|DEL|%lu", (unsigned long)pl.rec);
        if(lancapSend(l)) { recl.delAsked = pl.rec; notice("녹화를 지우는 중"); }
        else notice("LANcap 연결이 없어 지우지 못했습니다");
      } else { clipDeleteId = pl.clip; clipDeleteAt = millis(); }
      playerClose();
    }
    return;
  }
  const PlayerView v = playerView();
  const bool middle = inside(x, y, PL_X + 92, 228, 80, 64);
  if(middle || inside(x, y, 16, 12, 704, 576)) {   // play / pause: the middle button or the picture
    if(middle) flash(PL_X + 92, 228, 80, 64);
    if(pl.lancap) {
      if(v.playing) { pl.pausedMs = v.posMs; pl.paused = true; recPlayStop(true); }
      else playerSeek(v.ended && !strcmp(recPlayStatus().end, "end") ? 0 : int32_t(v.posMs / 1000));
    } else {
      uint32_t seq, pos, dur;
      if(clipViewState(seq, pos, dur) == VIEW_PLAYING) clipShowPhoto(pl.clip); else if(pl.clipHas & 1) clipPlay(pl.clip);
    }
    return;
  }
  if(v.seekable && inside(x, y, PL_X - 12, 126, PL_W + 24, 56)) {
    const int at = std::max(0, std::min(PL_W, x - PL_X));
    playerSeek(int32_t(int64_t(at) * (v.totalMs / 1000) / PL_W));
    return;
  }
  if(inside(x, y, PL_X, 228, 80, 64)) { if(v.seekable) { flash(PL_X, 228, 80, 64); playerSeek(int32_t(v.posMs / 1000) - 10); } return; }
  if(inside(x, y, PL_X + 184, 228, 80, 64)) { if(v.seekable) { flash(PL_X + 184, 228, 80, 64); playerSeek(int32_t(v.posMs / 1000) + 10); } return; }
  if(inside(x, y, PL_X, 312, 126, 64)) { const int j = playerNeighbour(-1); if(j >= 0) { flash(PL_X, 312, 126, 64); playerStart(rings[j]); } return; }
  if(inside(x, y, PL_X + 138, 312, 126, 64)) { const int j = playerNeighbour(1); if(j >= 0) { flash(PL_X + 138, 312, 126, 64); playerStart(rings[j]); } return; }
  if(inside(x, y, PL_X, 396, PL_W, 64)) { flash(PL_X, 396, PL_W, 64); pl.confirmDel = true; return; }
  if(inside(x, y, PL_X, 480, PL_W, 64)) { flash(PL_X, 480, PL_W, 64); playerClose(); return; }
}

// ---------- the complex CCTV (WALLPAD_PROXY.md 7.7, user 2026-12-12) ----------
// LANcap checks the complex's CCTV channels at start and every hour and says which answer (CCTV|S|<one mark per channel>:
// 1 live, 0 no answer, - not checked yet). The sidebar entry is there while a channel is live on this LANcap session; the
// viewer (full screen, like the player) shows only live channels. Nothing is stored anywhere.
char cctvLive[CCTV_CHANNELS + 1] = "";   // this LANcap session's marks ("": not said, no CCTV)
struct CctvViewer { bool open = false, test = false; int ch = 0; uint32_t sig = 0, retryAt = 0, touchedAt = 0; } cv;
constexpr uint32_t CCTV_VIEW_MAX_MS = 600000;   // no touch for 10 min: the viewer closes (the screen may then sleep)
bool cctvChannelLive(int ch) { return ch >= 1 && ch <= CCTV_CHANNELS && int(strlen(cctvLive)) >= ch && cctvLive[ch - 1] == '1'; }
int cctvFirstLive() { for(int c = 1; c <= CCTV_CHANNELS; ++c) if(cctvChannelLive(c)) return c; return 0; }
bool cctvVisible() { return !demo && lancapLive && cctvFirstLive() > 0; }
bool cctvViewerOpen() { return cv.open; }
void cctvOpen(int ch) {
  if(!ch) return;
  playerClose();
  cv = CctvViewer(); cv.open = true; cv.ch = ch; cv.touchedAt = millis();
  cctvView(ch);
  flashUntil = 0;   // the sidebar's outline does not belong on the picture
  dirty = true;
}
void cctvClose() {
  if(!cv.open) return;
  cctvView(0);
  cv.open = false; dirty = true;
}
void lancapCctv(const char* s) {   // CCTV|S|<marks>
  if(strncmp(s, "S|", 2)) return;
  s += 2;
  char m[CCTV_CHANNELS + 1] = "";
  int k = 0;
  for(; k < CCTV_CHANNELS && (s[k] == '0' || s[k] == '1' || s[k] == '-'); ++k) m[k] = s[k];
  m[k] = 0;
  if(strcmp(m, cctvLive)) { memcpy(cctvLive, m, sizeof(m)); dirty = true; }
  if(cv.open && !cv.test && !cctvChannelLive(cv.ch)) {   // the channel shown no longer answers: another one, or close
    const int other = cctvFirstLive();
    if(other) { cv.ch = other; cctvView(other); } else { cctvClose(); notice("CCTV 카메라가 응답하지 않습니다"); }
  }
}
const char* cctvStateText(const CctvStatus& s) {
  if(cv.test) return s.lastAt ? "시험 사진" : s.bad ? "사진을 풀지 못했습니다" : "사진을 푸는 중";
  if(!lancapLive) return "LANcap 연결 없음";
  if(s.state == CCTV_ENDED) {
    if(!strcmp(s.end, "gone")) return "카메라가 응답하지 않습니다";
    if(!strcmp(s.end, "off")) return "LANcap의 CCTV가 꺼져 있습니다";
    if(!strcmp(s.end, "call")) return "공동현관 통화 중";
    if(!strcmp(s.end, "busy")) return "보는 기기가 너무 많습니다";
    if(!strcmp(s.end, "bad")) return "사진을 풀지 못했습니다";
    return "다시 연결하는 중";   // timeout, or a reason this panel does not know
  }
  if(s.state == CCTV_SHOWING) return millis() - s.lastAt < 5000 ? "실시간" : "사진이 늦어지는 중";
  return millis() - s.askedAt > 15000 ? "응답을 기다리는 중" : "불러오는 중";
}
constexpr int CV_X = 744, CV_W = 264, CV_BTN_Y = 136, CV_BTN_STEP = 80;
void drawCctv() {
  std::fill(frame, frame + SCREEN_W * SCREEN_H, rgb(0x05070F));
  const CctvStatus s = cctvStatus();
  const char* st = cctvStateText(s);
  int w = 0, h = 0;
  const uint16_t* px = videoAcquire(w, h);
  if(px) {   // 352 x 240 (the cameras seen) shown twice as large: 704 x 480
    blit2x(16 + (704 - 2 * w) / 2, 12 + (576 - 2 * h) / 2, px, w, h, VIDEO_BOX_W);
    videoRelease();
  } else centerText(16, 290, 704, st, MUTED);
  text(CV_X, 24, "단지 CCTV", TEXT, FONT_TITLE);
  const bool live = s.state == CCTV_SHOWING && millis() - s.lastAt < 5000;
  circle(CV_X + 6, 86, 5, live ? ACCENT : FAINT);
  text(CV_X + 20, 74, st, live ? TEXT : MUTED, FONT_CAPTION);
  int row = 0;
  for(int c = 1; c <= CCTV_CHANNELS; ++c) {
    if(!cctvChannelLive(c)) continue;
    char label[16]; snprintf(label, sizeof(label), "카메라 %d", c);
    const bool on = c == cv.ch;
    button(CV_X, CV_BTN_Y + row * CV_BTN_STEP, CV_W, 64, label, on ? ACCENT : WHITE, on ? 256 : 34, on ? ON_ACCENT : TEXT);
    ++row;
  }
  button(CV_X, 480, CV_W, 64, "닫기", WHITE, 34, TEXT);
}
void cctvTap(int x, int y) {
  cv.touchedAt = millis();
  if(inside(x, y, CV_X, 480, CV_W, 64)) { flash(CV_X, 480, CV_W, 64); cctvClose(); return; }
  int row = 0;
  for(int c = 1; c <= CCTV_CHANNELS; ++c) {
    if(!cctvChannelLive(c)) continue;
    const int by = CV_BTN_Y + row * CV_BTN_STEP;
    if(inside(x, y, CV_X, by, CV_W, 64)) {
      flash(CV_X, by, CV_W, 64);
      cv.test = false; cv.ch = c; cctvView(c);   // the same channel again: starts again if it had ended
      return;
    }
    ++row;
  }
  if(inside(x, y, 16, 12, 704, 576) && !cv.test && cv.ch) cctvView(cv.ch);   // the picture: start again after an end
}
void cctvTick() {   // loop: redraw on a new picture or state, start again after a call or a lost view, close when idle
  if(!cv.open) return;
  const CctvStatus s = cctvStatus();
  if(!cv.test && s.state == CCTV_ENDED && (!strcmp(s.end, "call") || !strcmp(s.end, "timeout")) && activeRing < 0 &&
     !videoStatus().on && millis() - cv.retryAt > 5000) {
    cv.retryAt = millis(); cctvView(cv.ch);
  }
  if(millis() - cv.touchedAt > CCTV_VIEW_MAX_MS || screenPower == SCREEN_OFF) { cctvClose(); return; }
  if(s.state == CCTV_SHOWING) lastActivity = millis();   // pictures coming: the screen stays awake (up to the 10 min)
  const char* st = cctvStateText(s);
  uint32_t sig = videoSeq() * 31u + uint32_t(s.state) * 7u + uint32_t(uintptr_t(st)) + uint32_t(cv.ch) * 131u;
  for(const char* p = cctvLive; *p; ++p) sig = sig * 3u + uint8_t(*p);
  if(sig != cv.sig) { cv.sig = sig; dirty = true; }
}

void renderFrame();
void render() {
  if(screenPower == SCREEN_OFF) return;   // backlight off: no drawing (dirty stays set; the wake draws once)
  const uint32_t t0 = micros();
  renderFrame();
  if(backlightPending) { backlightPending = false; panelBrightness(activeRing >= 0 ? 100 : brightness); }
  perfRenderUs = micros() - t0;
  perfRenderMaxUs = std::max(perfRenderMaxUs, perfRenderUs);
  ++perfRenders;
}
void renderFrame() {
  crumbUi(1);
  panelAcquireBack();   // the previous front buffer may still be on screen for a moment
  frame = panelBackBuffer();
  gfxSetTarget(frame);
  uint32_t t = micros();
  if(activeRing >= 0 && activeFromLancap && videoSeq()) {
    // Lobby camera: a plain dark call screen. Redrawn for every picture, so no page under it (page + full-screen dim
    // took about 100 ms a picture; this is a fill and the popup).
    crumbUi(3);
    std::fill(frame, frame + SCREEN_W * SCREEN_H, rgb(0x05070F));
    perfSection[0] = micros() - t; t = micros();
    crumbUi(4);
    drawRingOverlay(false);
    drawFlash();
    perfSection[3] = micros() - t; t = micros();
    crumbUi(6);
    panelPresent();
    perfSection[4] = micros() - t;
    shownMinute = minuteStamp();
    dirty = false;
    crumbUi(0);
    return;
  }
  // The location picker and the Wi-Fi screen come after the lobby camera: under the call screen nothing of them is
  // drawn (the map with a dimmed popup took about 100 ms a picture).
  if(picker.open) {
    drawPicker();
    if(activeRing>=0) drawRingOverlay();
    drawFlash();
    panelPresent();
    shownMinute = minuteStamp();
    dirty = false;
    crumbUi(0);
    return;
  }
  if(ws.open) {   // Wi-Fi settings: full screen, like the location picker
    drawWifi();
    if(activeRing>=0) drawRingOverlay();
    drawFlash();
    panelPresent();
    shownMinute = minuteStamp();
    dirty = false;
    crumbUi(0);
    return;
  }
  if(pl.open || cv.open) {   // a recording or the CCTV: full screen
    if(pl.open) drawPlayer(); else drawCctv();
    if(activeRing>=0) drawRingOverlay();
    drawFlash();
    panelPresent();
    shownMinute = minuteStamp();
    dirty = false;
    crumbUi(0);
    return;
  }
  // background + this page's glass cards come from a per-page cache (see gfx.h glassBegin)
  glassBegin(background ? background : BG_IMAGE, page);
  perfSection[0] = micros() - t; t = micros();
  drawSidebar();
  drawHeader();
  drawElevator();
  perfSection[1] = micros() - t; t = micros();
  if(page==HOME) drawHome();
  else if(page==WEATHER) drawWeather();
  else if(page==BOILER) drawBoiler();
  else if(page==CONTROL) drawControl();
  else if(page==CALLS) drawCalls();
  else if(page==ENERGY) drawEnergy();
  else drawSettings();
  if(!glassEnd()) { renderFrame(); return; }   // cards changed: redraw with real glass once
  perfSection[2] = micros() - t; t = micros();
  drawNotice();
  if(gasConfirm) drawGasConfirm();
  if(activeRing>=0) drawRingOverlay();
  drawFlash();
  perfSection[3] = micros() - t; t = micros();
  crumbUi(2);
  panelPresent();
  perfSection[4] = micros() - t;
  shownMinute = minuteStamp();
  dirty = false;
  crumbUi(0);
}

// ---------- input ----------
bool inside(int x,int y,int bx,int by,int w,int h) { return x>=bx && x<bx+w && y>=by && y<by+h; }
bool insideCircle(int x,int y,int cx,int cy,int r) { return (x-cx)*(x-cx)+(y-cy)*(y-cy) <= r*r; }

void tap(int x,int y) {
  dirty = true;
  if(activeRing>=0) { ringTap(x, y); return; }
  if(picker.open) { pickerTap(x, y); return; }
  if(ws.open) { wifiTap(x, y); return; }
  if(pl.open) { playerTap(x, y); return; }
  if(cv.open) { cctvTap(x, y); return; }
  if(gasConfirm) {
    if(inside(x,y,320,366,180,60)) { flash(320,366,180,60); gasConfirm = false; }
    else if(inside(x,y,524,366,180,60)) {
      flash(524,366,180,60);
      gasConfirm = false;
      if(demo) { demoGasDoneAt = millis(); demoDevices().gas.closedAt = nowMs(); } else sent(wallpadCloseGas());
    }
    return;
  }
  // Elevator card (600..1000 x 14..108): right of the gap = up, left of the gap = down, the gap = nothing.
  if(inside(x,y,ELEV_UP_X,14,1000-ELEV_UP_X,94)) { flash(ELEV_UP_X,28,ELEV_UP_W,66); callElevator(1); return; }
  if(inside(x,y,600,14,ELEV_DOWN_X+ELEV_DOWN_W-600,94)) { flash(ELEV_DOWN_X,28,ELEV_DOWN_W,66); callElevator(-1); return; }
  if(inside(x,y,600,14,400,94)) return;
  if(x<196 && y>=112) {
    int nav[PAGE_COUNT];
    const int count = navPages(nav), k = (y-112)/navStep(count);
    if(k < count && nav[k] == CCTV_PAGE) { flash(24, 112 + k * navStep(count), 160, 54); cctvOpen(cctvFirstLive()); return; }
    if(k < count) { page = nav[k]; if(page == ENERGY) energyMode = 2; if(page == CALLS) callsPage = 0; }   // the energy tab always opens on 월별 (user 2026-12-11)
    return;
  }
  if(page==CONTROL && controlTap(x, y)) return;
  if(page==BOILER && boilerTap(x, y)) return;
  if(page==HOME) {
    if(inside(x,y,540,126,460,206)) page = WEATHER;
    else if(inside(x,y,224,348,384,184)) page = BOILER;
    else if(inside(x,y,624,348,376,184)) { page = CALLS; callsPage = 0; }
    else if(homeEnergyLine && inside(x,y,224,538,776,54)) { page = ENERGY; energyMode = 2; energyKind = 0; }
  } else if(page==CALLS) {
    const int pages = callsPages();
    if(ringCount > CALL_ROWS && inside(x,y,752,134,80,48)) { if(callsPage > 0) { flash(752,134,80,48); --callsPage; } }
    else if(ringCount > CALL_ROWS && inside(x,y,904,134,80,48)) { if(callsPage + 1 < pages) { flash(904,134,80,48); ++callsPage; } }
    else for(int i = 0; i < CALL_ROWS; ++i) {   // a row with a recording plays it
      const int k = callsPage * CALL_ROWS + i, y0 = CALL_ROW_Y + i * CALL_ROW_H;
      if(k >= ringCount || !inside(x, y, 224, y0, 776, CALL_ROW_H)) continue;
      if(playable(rings[k])) { flash(240, y0 + 2, 744, 62); playerStart(rings[k]); }
      else if(rings[k].rec && (rings[k].recFlags & RF_RUN)) notice("아직 녹화 중입니다 · 통화가 끝나면 볼 수 있습니다");
      break;
    }
  } else if(page==ENERGY) {
    energyTap(x, y);
  } else if(page==SETTINGS) {
    settingsTap(x, y);
  }
}
bool settingsFront() { return page == SETTINGS && activeRing < 0 && !picker.open && !ws.open && !pl.open && !gasConfirm; }

// ---------- serial: bridge protocol + debug ----------
void sendScreenshot() {
  // Debug: raw RGB565 little-endian of the visible frame.
  if(!frame) { Serial.println("ERROR|no display"); return; }
  Serial.printf("SHOT|%d|%d\n", SCREEN_W, SCREEN_H);
  Serial.flush();
  const uint8_t* p = reinterpret_cast<const uint8_t*>(panelFrontBuffer());
  const size_t total = SCREEN_W*SCREEN_H*2;
  uint32_t progressAt = millis();
  for(size_t sent=0; sent<total; ) {
    // Paced: sent back to back, the core's USB interrupt handler has crashed the panel (store access fault / watchdog
    // in hw_cdc_isr_handler, about one capture in five).
    const size_t n = Serial.write(p+sent, std::min<size_t>(1024, total-sent));
    if(n) { sent += n; progressAt = millis(); delay(1); continue; }
    if(millis() - progressAt > 10000) return;  // host stopped reading: give up, don't hang the UI
    delay(1);
  }
  Serial.flush();
}

void bridgeLine(const char* l, bool fromLancap);
void energyDiagnose() {
  Serial.printf("ENERGY|caps|%d%d%d|req|active|%d|step|%u|waiting|%d|store|%d|log|%d|day|%d|version|%lu\n",
                energyCaps.elog, energyCaps.eday, energyCaps.energy, energyReq.active, unsigned(energyReq.step),
                energyReq.waiting, energy != nullptr, energy ? energy->logN : 0, energy ? energy->dayN : 0,
                (unsigned long)(energy ? energy->version : 0));
  Serial.printf("ENERGY|months|%d|asking|%lu|waiting|%d|fails|%u|posted_known|%u|posted|%u|view|%d\n", int(energyHist.n),
                (unsigned long)energyHistReq.ym, energyHistReq.waiting, unsigned(energyHistReq.fails), unsigned(energyPostedKnown),
                unsigned(energyPostedYes), energyMode);
  if(!energy || !clockReady()) return;
  const uint32_t now = uint32_t(time(nullptr));
  for(int k = 0; k < ENERGY_KINDS; ++k) {
    EnergyView v; energyView(*energy, k, now, v);
    Serial.printf("ENERGY|%c|latest|%.2f|today|%.2f|rate|%.3f|stale|%d|month|%.2f|first|%d|avg|%.3f|forecast|%.2f|last|%.2f|unit|%s\n",
                  ENERGY_LETTERS[k], v.latest, v.today, v.rate, v.stale, v.monthUse, v.fromFirst, v.dailyAvg, v.forecast,
                  v.lastMonth, v.unit);
  }
}
void serialLine(const String& line) {
  const char* l = line.c_str();
  int a, b, c; char extra;
  if(line=="SHOT") { sendScreenshot(); perfLoopAt = millis(); return; }
  if(line=="NET") {
    if(frame) {   // LCD init failed: the weather task (and its mutex) was never started
      float la, lo; char place[48];
      weatherLocation(la, lo, place, sizeof(place));
      // The location itself is private (AGENTS.md): only whether one is set.
      Serial.printf("NET|loc|set|%d|place_set|%d|share_pending|%d\n", la != 0 || lo != 0, place[0] != 0, *pendingShare != 0);
      // Weather: state (0 wait network, 1 locating, 2 fetching, 3 ready, 4 error), age of the last forecast, last error.
      WeatherData* w = static_cast<WeatherData*>(heap_caps_malloc(sizeof(WeatherData), MALLOC_CAP_SPIRAM));
      const bool have = w && weatherCopy(*w);
      const WeatherState ws = weatherState();
      Serial.printf("NET|weather|state|%d|valid|%d|age_s|%ld|error|%s\n", int(ws), have,
                    have ? long((millis() - w->fetchedAt) / 1000) : -1L, ws == WX_ERROR ? weatherError() : "-");
      heap_caps_free(w);
    }
    wallpadDiagnose(Serial, WIFI_SSID, false); return;
  }
  if(line=="WIFI") {   // the settings-screen state (never the password)
    const WifiSetup w = wifiSetup();
    Serial.printf("WIFI|mode|%s|profile|%s|connected|%d|change|%u|reason|%u|scanning|%d|scan_seq|%lu|found|%d\n",
                  w.wifi ? "wifi" : "ethernet", w.fromSettings ? "settings" : "build", w.connected, unsigned(w.change),
                  unsigned(w.reason), w.scanning, (unsigned long)w.scanSeq, w.count);
    return;
  }
  if(line=="WIFI FORGET") { Serial.println(wifiForget() ? "WIFI|forgot|restart_to_use_build_profile" : "WIFI|busy|a_change_is_being_tried"); return; }
  if(line=="NET SCAN") { wallpadDiagnose(Serial, WIFI_SSID, true); return; }
  if(line=="VIDEO") {
    const VideoStatus v = videoStatus();
    Serial.printf("VIDEO|on|%d|connected|%d|size|%ux%u|pictures|%lu|damaged|%lu|waited_intra|%lu|records|%lu|bytes|%lu"
                  "|decode_us|%lu|max_us|%lu|wait_us|%lu|crypto_us|%lu|error|%s\n", v.on, v.connected, v.w, v.h,
                  (unsigned long)v.pictures, (unsigned long)v.damaged, (unsigned long)v.waitedIntra, (unsigned long)v.records,
                  (unsigned long)v.bytes, (unsigned long)v.decodeUs, (unsigned long)v.decodeMaxUs, (unsigned long)v.waitUs,
                  (unsigned long)v.cryptoUs, *v.error ? v.error : "-");
    Serial.printf("VIDEO|totals_ms|crypto|%lu|pictures|%lu|voice|%lu|voice_frames|%lu|uptime_ms|%lu\n", (unsigned long)v.cryptoMs,
                  (unsigned long)v.pictureMs, (unsigned long)v.voiceMs, (unsigned long)v.voiceFrames, (unsigned long)millis());
    return;
  }
  if(line=="DEV") {
    const WallpadSnapshot w = wallpadSnapshot();
    Serial.printf("DEV|gas|%d|closed_ms_ago|%lu\n", w.gas.seen, w.gas.closedAt ? (unsigned long)(nowMs() - w.gas.closedAt) : 0UL);
    Serial.printf("DEV|command|state|%d|kind|%d|target|%u|value|%u|attempts|%u|queued|%u\n", w.command.state, w.command.kind, w.command.target, w.command.value, w.command.attempts, w.queued);
    for(int i=0; i<w.queued; ++i) Serial.printf("DEV|queue|%d|kind|%d|target|%u|value|%u\n", i, w.queue[i].kind, w.queue[i].target, w.queue[i].value);
    for(int i=0; i<HEAT_ZONES; ++i) if(w.zones[i].seen) Serial.printf("DEV|heat|%d|on|%d|set|%u|current|%u\n", i+1, w.zones[i].on, w.zones[i].set, w.zones[i].current);
    for(int i=0; i<LIGHT_GROUPS; ++i) if(w.lights[i].seen) Serial.printf("DEV|light|%d|%u|%02X\n", i+1, w.lights[i].count, w.lights[i].bits);
    for(int i=0; i<OUTLETS; ++i) if(w.outlets[i].seen) Serial.printf("DEV|outlet|%d|%02X|%u\n", i+1, w.outlets[i].mode, w.outlets[i].watts);
    Serial.printf("DEV|vent|%d|%d|%u|%d\n", w.vent.seen, w.vent.on, w.vent.speed, w.vent.automatic);
    for(int i=0; i<3; ++i) if(w.energy[i].seen) Serial.printf("DEV|energy|%d|%lu\n", i, (unsigned long)w.energy[i].value);
    Serial.printf("DEV|intercom|%d|%d|bells|%lu|opens|%lu\n", w.intercom.seen, w.intercom.phase, (unsigned long)w.doorbells, (unsigned long)w.doorOpens);
    Serial.printf("DEV|entrance|%d|gas|%d|away|%d|alloff|%d\n", w.entrance.seen, w.entrance.gasClosed, w.entrance.away, w.entrance.lightsAllOff);
    Serial.printf("DEV|elevator|calls|%lu|arrivals|%lu|clock|%d|debug_tap_blocked|%lu\n", (unsigned long)w.elevatorCalls,
                  (unsigned long)w.elevatorArrivals, w.clock.valid, (unsigned long)elevDebugBlocked);
    Serial.println("DEV|done");
    return;
  }
  if(line=="ASSETS") { Serial.printf("ASSETS|%s\n", assetsError()); return; }
  if(line=="OTA" || line=="OTA CHECK" || line=="OTA APPLY" || line=="OTA DROP" || line=="OTA CUT") {   // updates (ota.cpp)
    if(line=="OTA CHECK") otaCheckNow();
    if(line=="OTA DROP") otaDrop();        // test: forget what was fetched, fetch it again
    if(line=="OTA CUT") videoCutTest();    // test: drop the video link once (the download resumes)
    if(line=="OTA APPLY" && activeRing < 0) otaRequestApply();   // test: now, not at the next idle moment
    char o[400]; otaStatus(o, sizeof(o)); Serial.println(o);
    return;
  }
  if(line=="ENERGY") { energyDiagnose(); return; }
  if(line.startsWith("ELINE ")) {   // test: an energy line as if LANcap had sent it (CAPS|.., ELOG|.., EDAY|.., ENERGY|..)
    const char* t = l + 6;
    if(!strncmp(t, "CCTV|", 5)) { lancapCctv(t + 5); Serial.println("CCTV|line|taken"); return; }   // CCTV|S|.. too
    if(!strncmp(t, "OTA|", 4)) { otaAnnounce(t + 4); Serial.println("OTA|line|taken"); return; }
    if(!strncmp(t, "CAPS|", 5)) energySetCaps(t + 5); else energyOnLine(t);
    Serial.println("ENERGY|line|taken");
    return;
  }
  if(line=="CCTV") {   // the complex CCTV (WALLPAD_PROXY.md 7.7)
    const CctvStatus s = cctvStatus();
    Serial.printf("CCTV|live|%s|visible|%d|open|%d|test|%d|ch|%d|state|%d|end|%s|pictures|%lu|skipped|%lu|size|%ux%u|"
                  "decode_us|%lu|max_us|%lu|last_ago_ms|%ld\n", *cctvLive ? cctvLive : "-", cctvVisible(), cv.open, cv.test,
                  cv.ch, int(s.state), *s.end ? s.end : "-", (unsigned long)s.pictures, (unsigned long)s.bad, s.w, s.h,
                  (unsigned long)s.decodeUs, (unsigned long)s.decodeMaxUs, s.lastAt ? long(millis() - s.lastAt) : -1L);
    return;
  }
  if(line.startsWith("CCTV OPEN ")) {   // test: open the viewer on a channel (as the sidebar entry would)
    const int ch = int(line.substring(10).toInt());
    if(cctvChannelLive(ch) && activeRing < 0) { cctvOpen(ch); Serial.println("CCTV|open|requested"); }
    else Serial.println("CCTV|open|not_live");
    return;
  }
  if(line=="CCTV CLOSE") { cctvClose(); Serial.println("CCTV|closed"); return; }
  if(line.startsWith("CCTV TEST ")) {   // test: an SD card screenshot (/calls/c<id>.jpg) through the CCTV's JPEG path
    char path[48]; snprintf(path, sizeof(path), "/calls/c%llu.jpg", strtoull(line.c_str() + 10, nullptr, 10));
    File f = activeRing < 0 && !videoStatus().on ? SD_MMC.open(path) : File();
    const size_t n = f ? size_t(f.size()) : 0;
    uint8_t* buf = n >= 4 && n <= 65536 ? static_cast<uint8_t*>(heap_caps_malloc(n, MALLOC_CAP_SPIRAM)) : nullptr;
    const bool ok = buf && f.read(buf, n) == n;
    if(f) f.close();
    if(ok) {
      playerClose();
      cv = CctvViewer(); cv.open = true; cv.test = true; cv.touchedAt = millis(); dirty = true;
    }
    Serial.println(ok && cctvTestJpeg(buf, n) ? "CCTV|test|started" : "CCTV|test|failed");
    if(buf) heap_caps_free(buf);
    return;
  }
  if(line=="CLIP") { clipDiagnose(); return; }
  if(line=="REC") {   // LANcap's recordings and the player (WALLPAD_PROXY.md 7.5)
    int thumbs = 0; for(const auto& t : thumbSlots) if(t.id) ++thumbs;
    int withRec = 0, withClip = 0; for(int i = 0; i < ringCount; ++i) { withRec += rings[i].rec != 0; withClip += rings[i].clip != 0; }
    Serial.printf("REC|state|%c|count|%u|used_mb|%lu|total_mb|%lu|asking|%d|more|%d|pages|%d|oldest|%lu|hist_newest|%lu|"
                  "log|%d|with_rec|%d|with_clip|%d|thumbs|%d\n", recl.state ? recl.state : '-', unsigned(recl.count),
                  (unsigned long)recl.usedMb, (unsigned long)recl.totalMb, recl.asking, recl.more, recl.pages,
                  (unsigned long)recl.oldest, (unsigned long)histNewest, ringCount, withRec, withClip, thumbs);
    const RecPlayStatus p = recPlayStatus();
    Serial.printf("REC|play|open|%d|lancap|%d|id|%lu|state|%d|pos_ms|%lu|total_s|%lu|end|%s|paused|%d\n", pl.open, pl.lancap,
                  (unsigned long)p.id, int(p.state), (unsigned long)p.posMs, (unsigned long)p.totalSec, p.end, pl.paused);
    return;
  }
  if(line=="CALLS") {   // the visit log's newest entries (no station numbers)
    for(int i = 0; i < std::min(ringCount, 15); ++i) {
      const Ring& r = rings[i];
      Serial.printf("CALLS|%d|kind|%d|ago_s|%lld|call|%lu|rec|%lu|sec|%u|flags|%u|clip|%llu|has|%u|note|%s\n", i, r.door,
                    (long long)(int64_t(nowMs() - r.at) / 1000), (unsigned long)r.call, (unsigned long)r.rec, unsigned(r.recSec),
                    unsigned(r.recFlags), (unsigned long long)r.clip, unsigned(r.clipHas), r.note);
    }
    Serial.printf("CALLS|count|%d|page|%d\n", ringCount, callsPage);
    return;
  }
  if(line.startsWith("CLIP DELETE ")) { clipDeleteTest(strtoull(line.c_str() + 12, nullptr, 10)); return; }
  if(line.startsWith("CLIP FILL ")) { clipFill(uint32_t(std::max(0L, line.substring(10).toInt()))); return; }
  if(line.startsWith("CLIP GET ")) {   // CLIP GET <id> mp4|jpg [offset bytes]
    char kind[4] = ""; unsigned long long id = 0; unsigned off = 0, bytes = 0xffffffffu;
    sscanf(line.c_str() + 9, "%llu %3s %u %u", &id, kind, &off, &bytes);
    clipGet(id, strcmp(kind, "jpg") != 0, off, bytes);
    return;
  }
  if(line.startsWith("CLIP TEST")) {
    const int s = line.length() > 10 ? std::max(2, std::min(40, int(line.substring(10).toInt()))) : 10;
    // never against a real call: both would record into the same buffers
    Serial.println(activeRing < 0 && !videoStatus().on && clipSelfTest(s) ? "CLIP|test|started" : "CLIP|test|busy");
    return;
  }
  if(line.startsWith("CLIP PHOTO ") || line.startsWith("CLIP PLAY ")) {   // test: open the viewer on a recording
    const uint64_t id = strtoull(line.c_str() + line.lastIndexOf(' ') + 1, nullptr, 10);
    ClipEntry e[1]; ClipEntry hit = {};
    for(int skip = 0; clipList(e, 1, skip) > 0; ++skip) if(e[0].id == id) { hit = e[0]; break; }
    if(!hit.id) { Serial.println("CLIP|view|not_found"); return; }
    Ring r = {}; r.door = DOOR_LOBBY_OTHER; r.at = clockReady() ? atOfEpochMs(int64_t(id)) : nowMs(); r.clip = id;
    r.clipHas = uint8_t((hit.videoBytes && line.startsWith("CLIP PLAY ") ? 1 : 0) | (hit.photoBytes ? 2 : 0));
    playerStart(r);
    Serial.println("CLIP|view|requested");
    return;
  }
  if(line=="SOUND" || line=="SOUND TEST") {   // TEST: one ring (4.2 s) through the speaker
    if(line=="SOUND TEST") soundTestAt = millis() | 1;
    const SoundStatus st = soundStatus();
    Serial.printf("SOUND|codec|%s|playing|%d|starts|%u|loops|%u|ring|%u|%u|error|%s\n", st.codec ? "ok" : "none",
                  st.playing, unsigned(st.starts), unsigned(st.loops), unsigned(RING_RATE), unsigned(RING_SAMPLES), st.error);
    Serial.printf("SOUND|on|%d|tune|%d|volume|%d|cycle_ms|%lu|made_ms|%lu\n", cfg.ringOn, st.tune, st.volume,
                  (unsigned long)soundCycleMs(), (unsigned long)st.madeMs);
    Serial.printf("SOUND|voice|%d|samples|%lu|dropped|%lu\n", st.voice, (unsigned long)st.voiceSamples, (unsigned long)st.voiceDropped);
    { char d[160]; soundVoiceDebug(d, sizeof(d)); Serial.println(d); }
    return;
  }
  if(line=="PERF") {
    auto stack = [](const char* name) { TaskHandle_t t = xTaskGetHandle(name); return t ? int(uxTaskGetStackHighWaterMark(t)) : -1; };
    Serial.printf("PERF|render_us|%lu|max|%lu|renders|%lu|loop_gap_max_ms|%lu\n", (unsigned long)perfRenderUs,
                  (unsigned long)perfRenderMaxUs, (unsigned long)perfRenders, (unsigned long)perfLoopGapMaxMs);
    // Why the last restart happened (1 power-on, 3 software, 4 panic, 5-7 watchdogs, 9 brownout: esp_reset_reason_t).
    Serial.printf("PERF|reset_reason|%d|uptime_s|%lu\n", int(esp_reset_reason()), (unsigned long)(esp_timer_get_time() / 1000000));
    { uint32_t v, u; crumbsBefore(v, u); Serial.printf("PERF|before_reset|video_stage|%lu|ui_stage|%lu\n", (unsigned long)v, (unsigned long)u); }
    Serial.printf("PERF|heap_internal|%u|min|%u|psram|%u|largest_internal|%u\n",
                  heap_caps_get_free_size(MALLOC_CAP_INTERNAL), heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                  heap_caps_get_free_size(MALLOC_CAP_SPIRAM), heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    Serial.printf("PERF|last_us|background|%lu|chrome|%lu|page|%lu|overlay|%lu|present|%lu|sunmoon|%lu\n",
                  (unsigned long)perfSection[0], (unsigned long)perfSection[1], (unsigned long)perfSection[2],
                  (unsigned long)perfSection[3], (unsigned long)perfSection[4], (unsigned long)perfSection[5]);
    Serial.printf("PERF|stack_free|loop|%d|weather|%d|map|%d|wallpad|%d\n", int(uxTaskGetStackHighWaterMark(nullptr)),
                  stack("weather"), stack("map"), stack("wallpad"));
    Serial.printf("PERF|stack_free|lancap|%d|video|%d\n", stack("lancap"), stack("video"));
    Serial.printf("PERF|screen|%s|idle_ms|%lu\n", screenPower == SCREEN_AWAKE ? "awake" : screenPower == SCREEN_DIM ? "dim" : "off",
                  (unsigned long)(millis() - lastActivity));
    char mapLine[160]; mapStats(mapLine, sizeof(mapLine)); Serial.println(mapLine);
    perfRenderMaxUs = 0; perfLoopGapMaxMs = 0; perfRenders = 0;
    perfLoopAt = millis();   // the PERF print itself is not a stall
    return;
  }
  if(!frame) return;   // LCD init failed: nothing below may run (the tasks were not started)
  if(sscanf(l, "TAP|%d|%d%c", &a, &b, &extra)==2) { if(!screenWake()) { debugTouch = true; tap(a, b); debugTouch = false; } return; }   // like a finger, no elevator
  if(sscanf(l, "SCROLL|%d%c", &a, &extra)==1) { settingsScroll = std::min(settingsMaxScroll(), std::max(0, a)); dirty = true; return; }   // the settings panel
  if(sscanf(l, "PAN|%d|%d%c", &a, &b, &extra)==2 && picker.open) {   // debug: move the map like a drag, one frame
    picker.cx -= a; picker.cy -= b; pickerNormalize(); picker.moved = true; render(); perfLoopAt = millis(); return;
  }
  bridgeLine(l, false);
}

// Event lines from the USB bridge (tools/ha_bridge.py) or from LANcap over the LAN.
void bridgeLine(const char* l, bool fromLancap) {
  auto is = [l](const char* w) { return strcmp(l, w) == 0; };   // no String: this runs for every line
  int a, b, c, d; char extra;
  if(fromLancap && !strncmp(l, "SET|", 4)) {   // shared settings apply in demo too (they are not live state)
    applySetting(l);
    if(!demo) { lastLancap = millis(); if(!lancapLive) dirty = true; lancapLive = true; }
    return;
  }
  // What LANcap can do and the meter values are kept in demo too (after it, the energy tab is still filled).
  const bool caps = fromLancap && !strncmp(l, "CAPS|", 5);
  if(caps || (fromLancap && (!strncmp(l, "ELOG|", 5) || !strncmp(l, "EDAY|", 5) || !strncmp(l, "ENERGY|", 7)))) {
    if(caps) energySetCaps(l + 5); else energyOnLine(l);
    if(!demo) { lastLancap = millis(); if(!lancapLive) dirty = true; lancapLive = true; }
    return;
  }
  if(demo) return;
  // Liveness: every LANcap line counts (each one is authenticated; LANcap may send events instead of PING), while
  // the USB bridge is live only on its PING.
  if(fromLancap) { lastLancap = millis(); if(!lancapLive) dirty = true; lancapLive = true; }
  if(is("PING")) {
    if(!fromLancap) { lastBridge = millis(); if(!bridge) dirty = true; bridge = true; }
    return;
  }
  if(!online()) return;
  const Elevator elevBefore = elev; const Office officeBefore = office;
  if(sscanf(l, "ELEV|%d|%d|%d%c", &a, &b, &c, &extra)==3 && a>=-9 && a<=199 && b>=-1 && b<=1 && c>=0 && c<=2 && fromLancap) {
    if(usbBridge() && (elev.pending || (elev.calling && !elev.busCallAt))) return;
    // LANcap sees the floor only while the wallpad's elevator screen is open, and a call the
    // moment it is made (floor 0 = unknown). 2 = stopped at our floor after a call, seen only
    // while that screen is open: otherwise the call expires (checkTimeouts).
    if(a) {
      if(!elev.snapshot || elev.floor != a || elev.dir != b) elev.changedAt = nowMs();   // the caption ages from the last change, not the last report
      elev.floor = a; elev.dir = b; elev.floorAt = millis(); elev.snapshot = true;
    }
    if(c == 1 && !elev.calling) {
      if(!elev.pending) elev.callDir = 0;   // a call made elsewhere (wallpad): direction unknown, light neither button
      elev.calling = true; elev.pending = false; elev.busCallAt = millis();
    }
    if(c == 2) { elev.dir = 0; if(elev.calling) elev.arrivedAt = millis(); elev.calling = false; elev.busCallAt = 0; }
  } else if(fromLancap && sscanf(l, "WALLPAD|%d.%d.%d.%d%c", &a, &b, &c, &d, &extra)==4 &&
            a>=0 && a<=255 && b>=0 && b<=255 && c>=0 && c<=255 && d>=0 && d<=255) {
    char addr[16]; snprintf(addr, sizeof(addr), "%d.%d.%d.%d", a, b, c, d);
    if(strcmp(addr, wallpadAddr)) { memcpy(wallpadAddr, addr, sizeof(addr)); dirty = true; }
    return;
  } else if(fromLancap && sscanf(l, "WIFI|%d%c", &a, &extra)==1 && a>=-100 && a<=-1) {   // LANcap's Wi-Fi signal
    if(a != lancapRssi) { lancapRssi = a; if(page == SETTINGS) dirty = true; }
    return;
  } else if(!fromLancap && usbBridge() &&
            sscanf(l, "ELEV|%d|%d|%d%c", &a, &b, &c, &extra)==3 && a>=-9 && a<=199 && b>=-1 && b<=1 && c>=0 && c<=2) {
    elev.snapshot = false;
    if(c==2 && a) elev.arrivedAt = millis();
    elev.floor = a; elev.dir = b; elev.calling = c==1; elev.busCallAt = 0;
    if(c) elev.pending = false;
  } else if(!fromLancap && usbBridge() && is("ELEVERR")) {
    elev.pending = false; elev.calling = false; elev.busCallAt = 0; elev.failedAt = millis();
  } else if(fromLancap && is("ELEVERR")) {   // LANcap refused or lost our call; a call already made stays as it is
    if(elev.pending) { elev.pending = false; elev.failedAt = millis(); }
    else return;
  }
  else if(sscanf(l, "OFFICE|%d%c", &a, &extra)==1 && (a==0||a==1)) {
    if(a && !office.calling) office.startedAt = millis();
    office.calling = a; if(a) office.pending = false;
  } else if(is("OFFICEERR")) { office.pending = false; office.failedAt = millis(); }
  else if(sscanf(l, "RING|%d%c", &a, &extra)==1 && a>=0 && a<3) { addRing(a); activeRingLancap = fromLancap; return; }
  else if(fromLancap && !strncmp(l, "DOOR|", 5)) { lancapDoor(l + 5); return; }
  else if(fromLancap && !strncmp(l, "RES|", 4)) { lancapRes(l + 4); return; }
  else if(fromLancap && !strncmp(l, "CAR|", 4)) { lancapCar(l + 4); return; }
  else if(fromLancap && !strncmp(l, "HIST|", 5)) { lancapHist(l + 5); return; }
  else if(fromLancap && !strncmp(l, "REC|", 4)) { lancapRec(l + 4); return; }
  else if(fromLancap && !strncmp(l, "ELEVLAST|", 9)) { lancapElevLast(l + 9); return; }
  else if(fromLancap && !strncmp(l, "CCTV|", 5)) { lancapCctv(l + 5); return; }
  else if(fromLancap && !strncmp(l, "OTA|", 4)) { otaAnnounce(l + 4); return; }   // an update package on LANcap (7.8)
  else return;
  if(memcmp(&elevBefore, &elev, sizeof(elev)) || memcmp(&officeBefore, &office, sizeof(office))) dirty = true;
}

void demoTick() {
  if(!demo || millis()-lastDemoTick < 1200) return;
  lastDemoTick = millis();
  if(elev.calling) {
    elev.dir = elev.floor < DEMO_HOME_FLOOR ? 1 : -1;
    elev.floor += elev.dir;
    if(elev.floor==0) elev.floor += elev.dir;  // no floor 0
    if(elev.floor==DEMO_HOME_FLOOR) { elev.calling = false; elev.dir = 0; elev.arrivedAt = millis(); }
    dirty = true;
  }
  if(office.calling && millis()-office.startedAt > 5000) { office.calling = false; dirty = true; }
}

void checkTimeouts() {
  const uint32_t now = millis();
  // Through LANcap an answer can take longer (it waits for the wallpad's own connection, up to ~8 s, plus the call).
  if(elev.pending && now-elev.requestedAt > (usbBridge() ? REPLY_TIMEOUT_MS : 14000)) { elev.pending = false; elev.failedAt = now; dirty = true; }
  if(office.pending && now-office.requestedAt > REPLY_TIMEOUT_MS) { office.pending = false; office.failedAt = now; dirty = true; }
  for(uint32_t* at : {&elev.failedAt, &office.failedAt})
    if(*at && now-*at > NOTICE_MS) { *at = 0; dirty = true; }
  if(elev.arrivedAt && now-elev.arrivedAt > 5000) { elev.arrivedAt = 0; dirty = true; }
  if(elev.busCallAt && now - elev.busCallAt > 180000) {   // no arrival seen on the bus
    elev.busCallAt = 0;
    if(!demo && !usbBridge() && elev.calling) { elev.calling = false; dirty = true; }   // only the USB bridge reports arrivals
  }
  static bool staleShown = false; static uint32_t ageShown = 0;    // snapshot age label and dimming
  const uint32_t ageMin = elev.snapshot ? uint32_t((nowMs() - elev.changedAt) / 60000) : 0;
  if(elevStale() != staleShown || ageMin != ageShown) { staleShown = elevStale(); ageShown = ageMin; dirty = true; }
  if(activeRing>=0 && doorTalk == TALK_NONE && nowMs()-activeRingAt > RING_SHOW_MS) dismissRing();
  if(doorTalk == TALK_ANSWERING && now - doorTalkAt > DOOR_ANSWER_WAIT_MS) {
    doorHangup();   // no result: LANcap may still be taking it, so end it there too rather than leave a call no screen shows
    notice("공동현관 통화를 받지 못했습니다");
  }
  // (signed: these were set with millis() | 1, which can be 1 ms ahead of `now`)
  if(doorOpenAt && int32_t(now - doorOpenAt) > int32_t(DOOR_OPEN_WAIT_MS)) {
    doorOpenAt = 0; snprintf(doorStatus, sizeof(doorStatus), "문 열기 응답 없음"); dirty = true;
  }
  if(doorHangupAt) {   // auto hang-up 10 s after opening; the countdown on the popup changes once a second
    static uint32_t shownLeft = 0;
    const uint32_t left = doorHangupLeftMs();
    if(!left) doorHangup();
    else if((left + 999) / 1000 != shownLeft) { shownLeft = (left + 999) / 1000; dirty = true; }
  }
  // LANcap link lost during this panel's call: LANcap keeps the call 5 s for a panel that connects again from the same
  // address and then sends RES|ANSWER|OK again; without that OK within DOOR_RELINK_MS the call is over (its DOOR|end
  // went out while we were away). A call still being taken over is cancelled by LANcap at once.
  if(doorTalk == TALK_ANSWERING && !lancapLive) { dismissRing(); notice("LANcap 연결이 끊겨 받지 못했습니다"); }
  else if(doorTalk == TALK_ON) {
    if(!lancapLive && !doorLinkLostAt) {
      doorLinkLostAt = now | 1; snprintf(doorStatus, sizeof(doorStatus), "LANcap 연결 끊김 · 다시 연결하는 중"); dirty = true;
    } else if(doorLinkLostAt && int32_t(now - doorLinkLostAt) > int32_t(DOOR_RELINK_MS)) {
      dismissRing(); notice("LANcap 연결이 끊겨 통화가 끝났습니다");
    }
  }
  if(activeRing>=0 && activeFromLancap) {   // a new camera picture: draw it (only while a LANcap call rings)
    static uint32_t shownVideo = 0;
    const uint32_t s = videoSeq();
    if(s != shownVideo) { shownVideo = s; dirty = true; }
  }
  if(flashUntil && int32_t(now - flashUntil) >= 0) { flashUntil = 0; dirty = true; }
  if(noticeAt && millis() - noticeAt > noticeMs) { noticeAt = 0; dirty = true; }   // not `now`: a notice set above is newer
  if((bridge || lancapLive) && !online()) { bridge = lancapLive = false; clearLiveState(); dirty = true; }
  else {
    if(bridge && millis()-lastBridge >= 8000) { bridge = false; dirty = true; }        // the other source still live
    if(lancapLive && millis()-lastLancap >= 30000) { lancapLive = false; dirty = true; }
  }
  if(minuteStamp() != shownMinute) dirty = true;  // clock, uptime and "N분 전" labels
}
}

void setup() {
  rings = static_cast<Ring*>(heap_caps_calloc(RING_MAX, sizeof(Ring), MALLOC_CAP_SPIRAM));   // the visit log
  if(!rings) rings = static_cast<Ring*>(calloc(RING_MAX, sizeof(Ring)));
  { uint32_t v, u; crumbsBefore(v, u); }   // keep what the previous run left before anything writes new ones
  Serial.begin(115200);
  incoming.reserve(128);
  otaBootCheck();   // what the last update left (applied, or rolled back by the bootloader)
  if(!panelBegin()) { Serial.println("ERROR|LCD init failed"); return; }
  // Background, icons and fonts come from the asset partition (tools/upload_p4.py).
  if(!assetsBegin()) Serial.printf("ERROR|assets|%s\n", assetsError());
  if(BG_IMAGE) {
    background = static_cast<uint16_t*>(heap_caps_malloc(SCREEN_W*SCREEN_H*2, MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
    if(background) memcpy(background, BG_IMAGE, SCREEN_W*SCREEN_H*2);
  }
  frame = panelBackBuffer();
  touchOk = touchBegin();
  cfgLoad();
  soundSet(cfg.tune, cfg.ringVolume);   // before the sound task starts: it makes the chosen ringtone, once
  if(!soundBegin()) Serial.printf("ERROR|sound|%s\n", soundStatus().error);   // after touchBegin: same I2C bus
  if(!clipBegin()) Serial.println("ERROR|clip|no memory");   // lobby call recordings on the microSD card
  wallpadBegin(WALLPAD_HOST, WALLPAD_PORT, WIFI_SSID, WIFI_PASSWORD);
  lancapBegin(LANCAP_BEACON_PORT, LANCAP_KEY);
  weatherBegin(WEATHER_LAT, WEATHER_LON, WEATHER_PLACE, WEATHER_UTC_OFFSET);
  energyLoad();
  render();
  panelBrightness(brightness);
  Serial.println("HELLO|HomePanel|5");
}

void loop() {
  // An update is being written (the asset blob too): nothing draws or reads the assets until the restart.
  if(otaApplying()) { otaUiParked(); delay(50); return; }
  otaTick();
  {   // the settings row follows the update state; the first start after an update says so (about 20 s)
    static uint32_t otaSig = 0;
    static bool toldApplied = false;
    if(!toldApplied && millis() > 3000) {
      toldApplied = true;
      if(otaJustApplied()) {
        char b[24], t[96]; otaBuildText(otaOwnBuild(), b, sizeof(b));
        snprintf(t, sizeof(t), "업데이트했습니다 · 버전 %s (빌드 %s)", otaVersion(), b);
        notice(t, 20000); dirty = true;
      }
    }
    if(page == SETTINGS) {
      OtaView ov; otaView(ov);
      const uint32_t sig = uint32_t(ov.offer) * 2654435761u + ov.phase * 131u + ov.percent / 5 * 7u + ov.seen * 3u +
                           ov.waiting * 5u + ov.rolledBack * 11u + ov.installedAt + uint32_t(ov.why[0]) * 17u;
      if(sig != otaSig) { otaSig = sig; dirty = true; }
    }
  }
  // Ready: applied at an idle moment (no call, no player or CCTV open, the screen off or untouched for 5 min).
  if(otaReady() && !demo && activeRing < 0 && !pl.open && !cv.open &&
     (screenPower == SCREEN_OFF || millis() - lastActivity > 300000)) otaRequestApply();
  if(perfLoopAt) perfLoopGapMaxMs = std::max(perfLoopGapMaxMs, millis() - perfLoopAt);
  perfLoopAt = millis();
  while(Serial.available()) {
    char c = Serial.read();
    static bool overflow = false;
    if(c=='\n') { if(!overflow) serialLine(incoming); incoming = ""; overflow = false; }
    else if(c!='\r') { if(incoming.length()<127) incoming += c; else { incoming = ""; overflow = true; } }
  }
  if(!frame) { delay(100); return; }
  checkTimeouts();
  // The lobby call rings (DOOR|ring) until it is answered here or elsewhere, ends, or the LANcap link is gone.
  if(soundPreviewPending && soundReady()) { soundPreviewPending = false; soundTestAt = millis() | 1; }
  if(soundTestAt && millis() - soundTestAt >= soundCycleMs()) soundTestAt = 0;   // (left set, it would ring again when millis() wraps)
  soundRing((cfg.ringOn && activeRing >= 0 && activeFromLancap && doorTalk == TALK_NONE && lancapLive) ||
            (soundTestAt && millis() - soundTestAt < soundCycleMs()));
  demoTick();
  if(millis()-lastWallpadPoll > 250) {
    lastWallpadPoll = millis();
    wallpad = wallpadSnapshot();
    static uint32_t lancapShown = 0;
    const LancapStatus lcs = lancapStatus();
    const uint32_t lcSig = lcs.connected ? lcs.peer | 1u : 0;
    if(lcSig != lancapShown) {           // new or lost connection: an address from an earlier link no longer holds
      lancapShown = lcSig; wallpadAddr[0] = 0; lancapRssi = 0;
      if(page == SETTINGS) dirty = true;
    }
    if(*pendingShare) {   // a change not yet confirmed sent (made offline, or its link broke): see shareSetting
      const uint32_t link = lancapLinkSig();   // by session: a quick reconnect to the same LANcap is a new link
      if(link != shareLink) shareTry();                                      // new link (or none): queue it again
      else if(link && int32_t(lcs.lastAt - shareQueuedAt) > int32_t(SHARE_SETTLE_MS)) {   // LANcap spoke well after it:
        pendingShare[0] = 0; shareLink = 0;                                                  // the link was alive
      }
    }
    // The link to LANcap is gone: everything that came from it shows "-" at once (floor, call state, wallpad address),
    // not after the 30 s silence timeout.
    // Lines still queued from a link that is gone are dropped too (they would mark LANcap live again).
    // A burst (queue 32; ELOG|0 answers with ~288 lines): more per pass, the energy lines are cheap.
    // The marker of a new connection comes in order with its lines: what LANcap said before no longer holds (its
    // CAPS line says again what it can do), and the lines after it are live even if `lcs` was read just before.
    bool lcLive = lcs.connected;
    {
      char l[64];
      for(int k = 0; k < 64 && lancapPop(l, sizeof(l)); ++k) {
        if(!strcmp(l, LANCAP_NEW_SESSION)) {
          const LancapStatus fresh = lancapStatus();
          lcLive = fresh.connected; lancapSessionAt = millis();
          lancapShown = fresh.connected ? fresh.peer | 1u : 0; wallpadAddr[0] = 0; lancapRssi = 0;
          energyCaps = EnergyCaps{}; energyReq = EnergyRequests{};
          recl = RecLink{}; histWanted = true;   // REC|S says again whether LANcap records; HIST brings what was missed
          cctvLive[0] = 0;                       // CCTV|S comes again after CAPS (none: no CCTV on this LANcap)
          otaLinkDown();                         // OTA|S comes again after CAPS too
          dirty = true;
          continue;
        }
        if(lcLive) bridgeLine(l, true);
      }
    }
    energyTick(lcLive);
    if(histWanted && lcLive && clockReady() && !demo && millis() - lancapSessionAt > 1500) {
      char hl[32]; snprintf(hl, sizeof(hl), "HIST|%lu", (unsigned long)histNewest);
      if(lancapSend(hl)) histWanted = false;
    }
    if(lcLive && recl.state == 'o' && clockReady() && !recl.pages) recAskPage();   // REC|S came before the clock was set
    {   // the SD card's list changed (a new recording, a clean-up, a removal): its recordings join the log again
      static uint32_t clipSerialSeen = 0xFFFFFFFFu;
      const uint32_t cs = clipStatus().serial;
      if(cs != clipSerialSeen && clockReady() && !demo) { clipSerialSeen = cs; attachClips(); }
    }
    if(clipDeleteId && millis() - clipDeleteAt > 300) { clipDeleteTest(clipDeleteId); clipDeleteId = 0; }
    thumbTick(lcLive);
    if(!demo && !lcLive && lancapLive) {
      lancapLive = false; wallpadAddr[0] = 0; lancapRssi = 0; recl.state = 0; cctvLive[0] = 0;
      otaLinkDown();
      if(!usbBridge()) {
        const bool callLost = elev.pending; const int dir = elev.callDir;
        clearLiveState();
        if(callLost) { elev.callDir = dir; elev.failedAt = millis(); }   // the answer can't come now: show the failure
      }
      dirty = true;
    }
    // No wallpad address while LANcap is connected: ask again by reconnecting, every 60 s until it arrives
    // (LANcap sends it right after connecting, once it has seen the wallpad's traffic). Never during an elevator
    // call or a door call: the reconnect would drop LANcap's answer to it.
    static uint32_t addrMissingAt = 0;
    if(lcLive && !*wallpadAddr && !elev.pending && !elev.calling && activeRing < 0 && doorTalk == TALK_NONE &&
       (!*doorStation || nowMs() - doorCallAt > 200000)) {
      if(!addrMissingAt) addrMissingAt = millis();
      else if(millis() - addrMissingAt > 60000) { lancapRedial(); addrMissingAt = millis(); }
    } else addrMissingAt = 0;
    static bool graceShown = false;   // requested() stops showing a done command after 10 s: redraw then
    const bool grace = wallpad.command.state == CMD_DONE && millis() - wallpad.command.at < 10000;
    if(grace != graceShown) { graceShown = grace; dirty = true; }
    static uint32_t seenBells = 0, seenOpens = 0, seenCalls = 0, seenArrivals = 0;
    if(!demo) {
      if(wallpad.doorbells != seenBells) {   // home door / common door
        const int door = wallpad.lastDoorbell == 1 ? 0 : 1;
        // A common-door bell on the bus during a LANcap lobby call is the same visitor: keep that popup and entry.
        if(!(door == DOOR_LOBBY && activeFromLancap && activeRing >= 0)) addRing(door);
      }
      if(wallpad.elevatorCalls != seenCalls) {
        if(!elev.pending) elev.callDir = 0;   // not our call: direction unknown
        elev.calling = true; elev.pending = false; elev.busCallAt = millis(); dirty = true;
      }
      if(wallpad.elevatorArrivals != seenArrivals) { elev.calling = false; elev.dir = 0; elev.arrivedAt = millis(); dirty = true; }
      if(wallpad.doorOpens != seenOpens) dirty = true;
    }
    seenBells = wallpad.doorbells; seenOpens = wallpad.doorOpens;
    seenCalls = wallpad.elevatorCalls; seenArrivals = wallpad.elevatorArrivals;
    refreshRooms();
    WeatherData wx;
    weatherCopy(wx);
    const uint32_t wsig = wx.fetchedAt * 31 + weatherState();
    if(wsig != weatherSignature) { weather = wx; weatherSignature = wsig; dirty = true; }
    {
      float la, lo; char place[48];
      weatherLocation(la, lo, place, sizeof(place));
      if(la != skyLat || lo != skyLon || strcmp(place, skyPlace)) {
        skyLat = la; skyLon = lo; snprintf(skyPlace, sizeof(skyPlace), "%s", place); dirty = true;
      }
    }
    static bool clockFromBus = false;   // no NTP (time still 1970): take the wallpad's clock once
    // The CC 01 clock's byte encoding (binary or BCD) was never seen on this bus: accept only
    // a plausible year, so a BCD year (0x26 read as 38) cannot set the clock to 2038.
    if(!clockFromBus && time(nullptr) < 1700000000 && !demo && wallpad.clock.valid &&
       wallpad.clock.year >= 24 && wallpad.clock.year <= 40) {
      clockFromBus = true;
      struct tm t = {};
      t.tm_year = 100 + wallpad.clock.year; t.tm_mon = wallpad.clock.month - 1; t.tm_mday = wallpad.clock.day;
      t.tm_hour = wallpad.clock.hour; t.tm_min = wallpad.clock.minute;
      t.tm_sec = wallpad.clock.second + int((millis() - wallpad.clock.at) / 1000);
      const time_t local = mktime(&t);   // local time (the zone is set at boot)
      if(local > 1700000000) { const timeval tv = {local, 0}; settimeofday(&tv, nullptr); dirty = true; }
    }
    Eclipse found[8];
    const int ne = weatherEclipses(found, 8);
    uint32_t esig = 2166136261u + ne;   // FNV-1a over the whole list
    for(const uint8_t* b = reinterpret_cast<const uint8_t*>(found); b < reinterpret_cast<const uint8_t*>(found + ne); ++b) esig = (esig ^ *b) * 16777619u;
    if(esig != eclipseSignature) { memcpy(eclipses, found, sizeof(found)); eclipseCount = ne; eclipseSignature = esig; dirty = true; }
    if(picker.open) {
      float la, lo;
      if(picker.waitIp && !picker.moved && weatherIpLocation(la, lo)) { pickerCenter(la, lo); picker.waitIp = false; dirty = true; }
      if(mapGeneration() != picker.gen) dirty = true;
      static uint32_t retryAt = 0;
      if(pickerMissing && millis() - retryAt > 10000) { retryAt = millis(); dirty = true; }
      static bool ipFailedShown = false;
      if(weatherIpFailed() != ipFailedShown) { ipFailedShown = weatherIpFailed(); dirty = true; }
    }
    static uint32_t settingsTick = 0;   // live values on the settings page: at most once a second
    const bool settingsDue = page==SETTINGS && millis() - settingsTick > 1000;
    static bool wasPending = false;
    if(settingsDue && (weatherLocationPending() || wasPending)) { dirty = true; settingsTick = millis(); }
    wasPending = weatherLocationPending();
    if(picker.open && kb.open && searchState != SEARCH_IDLE) {
      PlaceResult r[4]; int n = 0;
      const SearchState st = weatherSearchResults(r, 4, n);
      if(st != searchState || (st == SEARCH_DONE && n != resultCount)) {
        searchState = st; resultCount = st == SEARCH_DONE ? n : 0;
        memcpy(results, r, sizeof(r)); dirty = true;
      }
    }
    static uint32_t shownPackets = 0;  // settings page shows a live packet counter
    if(settingsDue && wallpad.packets/10 != shownPackets/10) { shownPackets = wallpad.packets; dirty = true; settingsTick = millis(); }
    static uint32_t shownLines = 0;    // and the LANcap line counter
    if(settingsDue && lcs.lines != shownLines) { shownLines = lcs.lines; dirty = true; settingsTick = millis(); }
  }
  if(pl.open) {   // the player: a new picture, the second shown, its state (playing keeps the screen awake)
    const PlayerView v = playerView();
    uint32_t seq = 0, pos, dur;
    if(pl.lancap) seq = videoSeq(); else clipViewState(seq, pos, dur);
    const uint32_t sig = seq * 31u + v.posMs / 1000 * 7u + v.playing * 3u + v.ended * 5u + uint32_t(uintptr_t(v.status)) +
                         (v.totalMs / 1000) * 131u + pl.paused * 11u;
    if(sig != pl.sig) { pl.sig = sig; dirty = true; }
    if(v.playing) lastActivity = millis();
  }
  cctvTick();
  if(ws.open) {   // scan results, the change in progress (kept here too: under a call screen drawWifi() does not run)
    const uint32_t sig = wifiSignature(wifiSetup());
    if(sig != ws.sig) { ws.sig = sig; dirty = true; }
  }
  screenIdle();
  static bool held = false;
  static uint32_t lastPressReport = 0;
  if(picker.open && activeRing < 0) {   // the map takes two-finger gestures
    uint16_t xs[2], ys[2];
    const int n = touchOk ? touchReadPoints(xs, ys, 2) : -1;
    if(n > 0 && screenWake()) pickerTouchReset = true;   // a touch that only wakes the screen is no tap or drag
    pickerTouch(n, xs, ys);
    if(dirty) render();
    delay(12);
    return;
  }
  uint16_t x=0, y=0;
  const int report = touchOk ? touchRead(x, y) : -1;
  static uint32_t lastSkyFrame = 0;   // demo: animate the eclipse in the sun & moon card
  if(demo && !picker.open && skyReady() && millis() - lastSkyFrame > 200 && (page==WEATHER || (page==HOME && skyEvent()))) {
    lastSkyFrame = millis(); dirty = true;   // demo: the replayed eclipse moves
  }
  static time_t shownSecond = 0;      // eclipse countdown: redraw the weather page every second
  if(!demo && (page==WEATHER || page==HOME) && !picker.open && skyReady() && time(nullptr) != shownSecond) {
    shownSecond = time(nullptr);
    if(activeEclipse(shownSecond)) dirty = true;   // cheap: no sky recomputation for the test
  }
  if(idleHomePending) {   // dimmed with "home when idle" on
    idleHomePending = false;
    if(!picker.open && !ws.open && !pl.open && !cv.open && !gasConfirm && page != HOME) { page = HOME; settingsScroll = 0; dirty = true; }
  }
  // Settings: a drag inside the panel scrolls it; a touch that did not move is a tap when it lifts.
  static bool setDown = false, setMoved = false;
  static int setSx = 0, setSy = 0, setStart = 0;
  static uint32_t setSeen = 0;
  bool taken = false;
  if(setDown) {
    taken = true;
    if(report == 1) {
      setSeen = millis(); lastActivity = millis();
      if(abs(int(y) - setSy) > 12) setMoved = true;
      if(setMoved && settingsFront()) {
        const int s = std::min(settingsMaxScroll(), std::max(0, setStart - (int(y) - setSy)));
        if(s != settingsScroll) { settingsScroll = s; dirty = true; }
      }
    } else if(report == 0 || millis() - setSeen > 250) {
      setDown = false; lastPress = millis();
      if(!setMoved && settingsFront()) tap(setSx, setSy);
    }
  } else if(report == 1 && !held && settingsFront() && inside(x, y, SET_X, SET_Y, SET_W, SET_H) && millis() - lastPress > 180) {
    taken = true;
    if(screenWake()) { held = true; lastPress = lastPressReport = millis(); }   // this touch only woke the screen
    else { setDown = true; setMoved = false; setSx = x; setSy = y; setStart = settingsScroll; setSeen = millis(); }
  }
  if(!taken) {
    if(report==0) held = false;
    if(report==1) lastPressReport = millis();
    else if(held && millis() - lastPressReport > 400) held = false;
    if(report==1 && !held && millis()-lastPress > 180) { held = true; lastPress = millis(); if(!screenWake()) tap(x, y); }
  }
  // Redraw only on change; a static screen is never rewritten.
  if(dirty) render();
  delay(12);
}
