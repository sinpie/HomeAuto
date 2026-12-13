#include "wallpad_link.h"
#include <Arduino.h>
#include <ETH.h>
#include <WiFi.h>
#include <NetworkClient.h>
#include <initializer_list>
#include <NetworkUdp.h>
#include <esp_random.h>
#include <mbedtls/md.h>
#include <mbedtls/sha256.h>
#include <esp_heap_caps.h>
#include <algorithm>
#include "h263.h"
#include "clip.h"
#include "lancap_proto.h"
#include "sound.h"
#include "src/g723/g723_pcm.h"
#include <esp_wifi.h>
#include <esp_hosted.h>
#include <freertos/queue.h>
#include <Preferences.h>
#include "driver/jpeg_decode.h"
#include "ota.h"

// Samsung SDS wallpad packets (as observed on this home's bus, 9600 8E1):
//   a packet starts with a byte >= 0x80; the last byte is the XOR of the
//   preceding bytes with bit 7 cleared.
//   heating status reply: B0 7C <group> <on 0/1> <set C> <current C> FF <chk>
// The socket is only written by the command sender: the device commands built by
// the wallpad*() functions below, one at a time, on explicit request.

static bool lancapSendAny(const char* text);   // below: also RS| lines (bus commands from the builders only)
namespace {
// Board Ethernet (vendor ethernet example): IP101 PHY, MDC 31, MDIO 52, reset 51,
// RMII reference clock input on GPIO50.
constexpr int PHY_ADDR = 1, PHY_MDC = 31, PHY_MDIO = 52, PHY_RESET = 51;
constexpr uint32_t WIFI_RETRY_MS = 20000;   // re-issue WiFi.begin() while not associated
constexpr uint32_t SILENT_RECONNECT_MS = 30000;  // the bus talks every ~0.8 s; silence = dead TCP
constexpr uint32_t ZONE_STALE_MS = 15000;   // drop heating values not refreshed for this long
constexpr uint32_t DEVICE_STALE_MS = 30000; // other devices: drop state not refreshed for this long
constexpr uint32_t DOORBELL_REPEAT_MS = 15000;  // the same ring is repeated to every intercom header
constexpr uint32_t RSSI_PERIOD_MS = 5000;   // RSSI is a request to the C6: keep it rare
constexpr uint8_t REASON_ASSOC_LEAVE = 8;   // our own WiFi.disconnect()

portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
WallpadSnapshot shared = {};
const char* targetHost = nullptr;
uint16_t targetPort = 0;
bool useWifi = false;
char wifiSsid[33] = "";              // the profile in use (Preferences "wifi" or local_config.h); link task only
char wifiPassword[65] = "";
char wifiPrevSsid[33] = "", wifiPrevPassword[65] = "";   // kept while a new profile is tried
volatile uint8_t wifiReason = 0;     // last disconnect reason reported by the AP / driver
volatile bool ownDisconnect = false;
volatile uint32_t wifiAttempts = 0;
uint32_t wifiStartedAt = 0;
volatile uint32_t wifiGotIpAt = 0;   // millis() of the last "got IP" event (a change counts only one after it began)
// Settings screen <-> link task (under lock): the request, the scan and the change result.
WifiSetup wifiShared = {};
bool wifiScanWanted = false;
bool wifiRequest = false; char wifiReqSsid[33], wifiReqPassword[65];
uint32_t wifiTryAt = 0;              // millis() the new profile was begun (link task)

uint8_t buf[64];
int len = 0;
uint32_t packets = 0, badBytes = 0;
// Last wallpad -> device packet: a device reply (B0 ..) is interpreted in its context.
uint8_t queryHead = 0, queryCmd = 0, queryArg = 0;
uint32_t lastRingAt[3] = {};

// Pending device command (one at a time). Sent in a free bus slot, retried until the
// addressed device answers with the expected reply command.
constexpr uint8_t CMD_MAX_ATTEMPTS = 5;
constexpr uint32_t CMD_REPLY_MS = 1500;
constexpr uint32_t CMD_TOTAL_MS = 15000;   // no free bus slot or no reply: give up
uint8_t cmdPacket[10];
int cmdLength = 0;
uint8_t expectReply1 = 0, expectReply2 = 0, expectGroup = 0xFF;  // 0xFF: any group
volatile bool cmdRequested = false;
uint32_t cmdSentAt = 0;
bool justSent = false;   // our packet went out and no wallpad packet followed yet: the next reply is ours
bool sendSlot = false;  // the wallpad just polled a device that does not answer: the bus is free

// Queued commands (shared.queue holds kind/target/value; the packets are kept here, same order).
struct QueuedPacket { uint8_t bytes[10]; uint8_t length, reply1, reply2, group; };
QueuedPacket queuedPackets[COMMAND_QUEUE];
// Pacing per device: no device gets commands back to back or without limit (toggle loops).
constexpr uint32_t CMD_SPACING_MS = 1000;
constexpr uint32_t CMD_WINDOW_MS = 60000;
constexpr uint8_t CMD_PER_WINDOW = 8;
struct Pace { CommandKind kind; uint8_t target; uint32_t lastAt, windowAt; uint8_t count; };
Pace paces[12] = {};
void startQueuedLocked();

// The bus through LANcap (lancap_proto.h "RS485 bus"): while LANcap's CAPS lists "rs" the EW11 socket stays closed,
// the lancap task feeds RS|P pairs to the parser below and the link task sends commands as RS|C lines.
constexpr uint32_t RS_SILENT_MS = 45000;      // RS|S comes every 30 s
constexpr uint32_t RS_RESULT_MS = 20000;      // LANcap answers a command within 15 s
volatile bool rsMode = false;                 // subscribed (set by the lancap task)
volatile bool rsActive = false;               // the link task took the bus from LANcap (below); else the EW11
volatile uint8_t rsState = RS_OFF;
volatile uint32_t rsSeenAt = 0;               // millis() of the last RS|S or RS|P
volatile bool rsTx = false;                   // LANcap sends commands (RSBUS_TX)
uint32_t rsCmdId = 0, rsWantId = 0;           // link task
uint32_t rsResultId = 0; uint8_t rsResult = 0;   // under lock: 1 ok, 2 fail
char rsWhy[12] = "";                          // under lock: the last failure's reason

void startWifi() {
  ownDisconnect = true;  // the reason-8 event this causes is not the failure we want to see
  WiFi.disconnect();
  WiFi.begin(wifiSsid, *wifiPassword ? wifiPassword : nullptr);   // no password: an open network
  // No modem sleep: mains powered, and with sleep the lobby camera stream arrived at about 1 picture/s (the radio
  // wakes only at beacons while lwIP's TCP window is small); EW11 and LANcap replies also come back sooner.
  WiFi.setSleep(false);
  wifiStartedAt = millis();
  ++wifiAttempts;
}

// Publish state only when it changes (called from the loop every few ms).
void setState(WallpadLinkState s, uint32_t ip) {
  portENTER_CRITICAL(&lock);
  shared.state = s;
  shared.ip = ip;
  shared.wifi = useWifi;
  if(s < WALLPAD_NO_IP) shared.rssi = 0;
  portEXIT_CRITICAL(&lock);
}

void updateRssi() {
  static uint32_t last = 0;
  if(!useWifi || millis() - last < RSSI_PERIOD_MS) return;
  last = millis();
  const int8_t rssi = int8_t(WiFi.RSSI());
  portENTER_CRITICAL(&lock);
  shared.rssi = rssi;
  portEXIT_CRITICAL(&lock);
}

// Forget heating values that are no longer refreshed (also avoids millis() wrap
// making a 49.7-day-old value look fresh).
void expireZones() {
  static uint32_t last = 0;
  const uint32_t now = millis();
  if(now - last < 1000) return;
  last = now;
  auto stale = [now](bool& seen, uint32_t at, uint32_t limit) { if(seen && now - at > limit) seen = false; };
  portENTER_CRITICAL(&lock);
  for(HeatZone& z : shared.zones) stale(z.seen, z.at, ZONE_STALE_MS);
  stale(shared.gas.seen, shared.gas.at, DEVICE_STALE_MS);
  for(LightGroup& l : shared.lights) stale(l.seen, l.at, DEVICE_STALE_MS);
  for(OutletState& o : shared.outlets) stale(o.seen, o.at, DEVICE_STALE_MS);
  stale(shared.vent.seen, shared.vent.at, DEVICE_STALE_MS);
  for(EnergyState& e : shared.energy) stale(e.seen, e.at, DEVICE_STALE_MS);
  stale(shared.intercom.seen, shared.intercom.seenAt, DEVICE_STALE_MS);
  stale(shared.entrance.seen, shared.entrance.at, DEVICE_STALE_MS);
  // A ring or call that is no longer refreshed by the wallpad is over.
  if(shared.intercom.phase != INTERCOM_IDLE && now - shared.intercom.at > 60000) shared.intercom.phase = INTERCOM_IDLE;
  portEXIT_CRITICAL(&lock);
}

bool linkUp() { return useWifi ? WiFi.status() == WL_CONNECTED : ETH.linkUp(); }
IPAddress localIp() { return useWifi ? WiFi.localIP() : ETH.localIP(); }

bool checksumOk(const uint8_t* p, int n) {
  uint8_t x = 0;
  for(int i=0; i<n-1; ++i) x ^= p[i];
  return (x & 0x7F) == p[n-1];
}

uint32_t bcd3(const uint8_t* d) {
  uint32_t v = 0;
  for(int i=0; i<3; ++i) v = v*100 + (d[i]>>4)*10 + (d[i]&15);
  return v;
}

bool isIntercom(uint8_t head) { return head >= 0xA1 && head <= 0xA6; }

// Wallpad -> device packet. Records the query context and the events the wallpad
// announces to intercoms and entrance switches.
void wallpadPacket(const uint8_t* p, int n, uint32_t now) {
  justSent = false;   // the wallpad spoke after our packet: a later reply answers its query
  queryHead = p[0]; queryCmd = p[1]; queryArg = n > 2 ? p[2] : 0;
  const uint8_t head = p[0], cmd = p[1];
  sendSlot = cmd == 0x5A && head != 0xAE;

  if(isIntercom(head) && n == 4) {
    IntercomState& ic = shared.intercom;
    switch(cmd) {
      case 0x31: case 0x32: {  // doorbell: 31 home door, 32 common door (repeated to every intercom)
        const uint8_t door = cmd == 0x31 ? 1 : 2;
        if(!lastRingAt[door] || now - lastRingAt[door] > DOORBELL_REPEAT_MS) {
          ++shared.doorbells;
          shared.lastDoorbell = door;
        }
        lastRingAt[door] = now;
        ic.phase = INTERCOM_RINGING; ic.ringDoor = door; ic.at = now;
        break;
      }
      case 0x3E: ic.phase = INTERCOM_IDLE; ic.at = now; break;                         // bell off
      case 0x42: if(ic.phase != INTERCOM_CALL) { ic.phase = INTERCOM_BUSY; ic.at = now; } break;  // other intercom busy
      case 0x35: case 0x36: case 0x38: ic.phase = INTERCOM_CALL; ic.at = now; break;   // video / accepted / video call
      case 0x3B:                                                                        // door opened (GY 00 home, 01 common)
        ++shared.doorOpens;
        shared.lastDoorOpen = p[2] == 0 ? 1 : 2;
        break;
    }
    return;
  }

  EntranceState& en = shared.entrance;
  if(head == 0xAD) {  // old entrance switch
    if(cmd == 0x56 && n == 4 && p[2] <= 1) en.gasClosed = p[2];           // gas state pushed to the switch
    else if(cmd == 0x55 && n == 4) en.gasClosed = 1;                       // gas close confirmed
    else if(cmd == 0x2F && n == 4) ++shared.elevatorCalls;                 // elevator call confirmed
    else if(cmd == 0x54 && n == 4) en.lightsAllOff = p[2] == 0;            // batch light switch confirmed
    return;
  }
  if(head == 0xCC) {  // new entrance switch
    if(cmd == 0x01 && n >= 10 && p[2] == 0x16) {                           // clock push: YY MM DD HH NN SS
      if(p[4] >= 1 && p[4] <= 12 && p[5] >= 1 && p[5] <= 31 && p[6] < 24 && p[7] < 60 && p[8] < 60)
        shared.clock = {true, p[3], p[4], p[5], p[6], p[7], p[8], now};
    }
    else if(cmd == 0x0B && n >= 5 && p[3] <= 1) en.gasClosed = p[3] == 0 ? 1 : 0;  // CC 0B 04 YY: 00 closed
    else if(cmd == 0x12) ++shared.elevatorArrivals;                        // elevator arrived
    else if(cmd == 0x10) ++shared.elevatorCalls;                           // elevator call confirmed
    else if(cmd == 0x08 && n >= 5 && p[3] <= 1) en.away = p[3] == 0;       // away mode: 00 set, 01 released
    else if(cmd == 0x13 || cmd == 0x02) en.gasClosed = 1;                  // gas close confirmed
  }
}

// Device -> wallpad reply (B0 ..), read in the context of the preceding query.
void deviceReply(const uint8_t* p, int n, uint32_t now) {
  sendSlot = false;
  CommandStatus& cmd = shared.command;
  // Only a reply that directly follows our own packet counts (an ordinary poll reply has the
  // same shape and must not mark the command done before it was sent).
  const bool ours = justSent && cmd.attempts > 0;
  justSent = false;
  if(cmd.state == CMD_SENDING && ours && n >= 3 && (p[1] == expectReply1 || p[1] == expectReply2) &&
     (expectGroup == 0xFF || p[2] == expectGroup)) {
    cmd.state = CMD_DONE;
    cmd.at = now;
    if(cmd.kind == CMD_GAS_CLOSE) { shared.gas.seen = true; shared.gas.at = now; shared.gas.closedAt = uint64_t(esp_timer_get_time() / 1000); return; }
    // Our own command is not echoed back, so read the reply in its context.
    queryHead = cmdPacket[0]; queryCmd = cmdPacket[1]; queryArg = cmdPacket[2];
  }
  // Heating: B0 7C|7D|7F GR TG SET CUR FF PT (carries its own group id)
  if(n==8 && (p[1]==0x7C || p[1]==0x7D || p[1]==0x7F) && p[2]>=1 && p[2]<=HEAT_ZONES && p[3]<=1) {
    HeatZone& z = shared.zones[p[2]-1];
    z.seen = true; z.on = p[3]==1; z.set = p[4]; z.current = p[5]; z.at = now;
    return;
  }
  if(isIntercom(queryHead)) {  // an intercom answers
    IntercomState& ic = shared.intercom;
    ic.seen = true; ic.seenAt = now;
    if(p[1] == 0x42 || p[1] == 0x36) { ic.phase = INTERCOM_CALL; ic.at = now; }
    return;
  }
  switch(queryHead) {
    case 0xAD: case 0xCC: {  // an entrance switch answers
      EntranceState& en = shared.entrance;
      en.seen = true; en.at = now;
      if(queryHead == 0xAD && queryCmd == 0x52 && p[1] == 0x52 && n == 4) en.lightsAllOff = p[2] == 0;
      break;
    }
    case 0xAB:  // gas valve: AB 41 00 -> B0 41 XX (00 open, 01 closed); AB 78 (close) -> B0 78
      // AB 41 -> B0 41 XX: the controller is present (XX did not follow the valve here)
      if(n==4 && queryCmd==0x41 && p[1]==0x41) { shared.gas.seen = true; shared.gas.at = now; }
      else if(n==4 && queryCmd==0x78 && p[1]==0x78) { shared.gas.seen = true; shared.gas.at = now; shared.gas.closedAt = uint64_t(esp_timer_get_time() / 1000); }
      break;
    case 0xAC:  // lights
      if(n==5 && queryCmd==0x79 && p[1]==0x79) {
        // AC 79 00 GR -> B0 79 RN BM (RN = count<<4 | room); older: AC 79 GR 00 -> B0 79 GR TG
        int index; uint8_t count, bits;
        if(queryArg == 0) { index = (p[2] & 15) - 1; count = p[2] >> 4; bits = p[3]; }
        else { index = p[2] - 1; count = 1; bits = p[3] ? 1 : 0; }
        if(index >= 0 && index < LIGHT_GROUPS && count >= 1 && count <= 8) shared.lights[index] = {true, count, bits, now};
      } else if(n==5 && queryCmd==0x7A && (p[1]==0x79 || p[1]==0x7A)) {
        // reply to a light command AC 7A GR TG: GR 00 = all lights
        if(p[2] == 0 && p[3] == 0) {
          for(LightGroup& l : shared.lights) if(l.seen) { l.bits = 0; l.at = now; }
        } else if(p[2] >= 1 && p[2] <= LIGHT_GROUPS) {
          LightGroup& l = shared.lights[p[2]-1];
          if(!l.seen || l.count == 1) l = {true, 1, uint8_t(p[3] ? 1 : 0), now};
        }
      }
      break;
    case 0xC6:  // outlets: C6 4A GR .. -> B0 4A GR XX WW WW 00 ZZ 00 PT (XX 01 on, 11 standby-cut armed, 10 cut)
      if(n==10 && p[2]>=1 && p[2]<=OUTLETS) {
        OutletState& o = shared.outlets[p[2]-1];
        if(queryCmd==0x4A && p[1]==0x4A) o = {true, p[3], uint16_t(p[4]<<8 | p[5]), now};
        else if(queryCmd==0x6E && p[1]==0x6E && o.seen) { o.mode = p[3] ? 0x01 : 0x10; o.at = now; }    // power on/off
        else if(queryCmd==0x4B && p[1]==0x4B && o.seen) { o.mode = p[3] ? 0x11 : 0x01; o.at = now; }    // standby cut
      }
      break;
    case 0xC2:  // ventilation
      if(n==6 && queryCmd==0x4E && p[1]==0x4E && p[2]<=3) {
        // B0 4E XX MM YY: XX 03/02/01 = speed 1/2/3, 00 off; MM 01 auto/night; YY 00 = on
        const uint8_t speed = p[2] ? uint8_t(4 - p[2]) : 0;
        shared.vent = {true, p[4]==0, speed, p[3]==1, now};
      } else if(n==6 && queryCmd==0x4F && p[1]==0x4F && shared.vent.seen) {
        // command reply B0 4F ZZ: 06 off, 05 on, 04 auto, 03/02/01 speed 1/2/3
        VentState& v = shared.vent;
        switch(p[2]) {
          case 0x06: v.on = false; break;
          case 0x05: v.on = true; break;
          case 0x04: v.on = true; v.automatic = true; break;
          case 0x01: case 0x02: case 0x03: v.on = true; v.automatic = false; v.speed = uint8_t(4 - p[2]); break;
        }
        v.at = now;
      }
      break;
    case 0xAA:  // energy meter: AA 6F YY -> B0 6F YY ZZ ZZ ZZ (decimal digits; 00 power W, 01 gas, 02 water)
      if(n==7 && queryCmd==0x6F && p[1]==0x6F && p[2]<=2) shared.energy[p[2]] = {true, bcd3(p+3), now};
      break;
  }
}

void handlePacket(const uint8_t* p, int n) {
  const uint32_t now = millis();
  portENTER_CRITICAL(&lock);
  ++packets;
  shared.packets = packets;
  shared.lastPacketAt = now;
  if(p[0] == 0xB0) deviceReply(p, n, now); else wallpadPacket(p, n, now);
  portEXIT_CRITICAL(&lock);
}

// Packet length expected from context (outlet packets are 10 bytes, fan 6, meter 7).
int expectedLength() {
  if(len < 2) return 0;
  const uint8_t head = buf[0], cmd = buf[1];
  if(head == 0xC6 && (cmd == 0x4A || cmd == 0x4B || cmd == 0x6E)) return 10;
  if(head == 0xC2 && (cmd == 0x4E || cmd == 0x4F)) return 6;
  if(head == 0xAA && cmd == 0x6F) return 4;
  if(head == 0xCC && cmd == 0x01) return 23;      // clock push: CC 01 16 YY MM DD HH NN SS U1 00x15... PT
  if(head == 0xB0) {
    if(queryHead == 0xC6 && (cmd == 0x4A || cmd == 0x4B || cmd == 0x6E)) return 10;
    if(queryHead == 0xC2 && (cmd == 0x4E || cmd == 0x4F)) return 6;
    if(queryHead == 0xAA && cmd == 0x6F) return 7;
  }
  return 0;
}

void drop(int n) {
  memmove(buf, buf+n, len-n);
  len -= n;
}

void countBad(int n) {
  badBytes += n;
  portENTER_CRITICAL(&lock);
  shared.badBytes = badBytes;
  portEXIT_CRITICAL(&lock);
}

// Split the byte stream. A packet is accepted when its checksum is valid and the
// next byte starts a new packet (or the line went idle, see flushIdle()).
const int LENGTHS[] = {4, 5, 8, 6, 7, 9, 10};

void parse() {
  while(len > 0) {
    if(buf[0] < 0x80) { drop(1); countBad(1); continue; }
    const int hint = expectedLength();
    if(hint && len < hint+1) return;  // wait: a shorter prefix could pass the checksum by chance
    if(hint && buf[hint] >= 0x80 && checksumOk(buf, hint)) { handlePacket(buf, hint); drop(hint); continue; }
    bool found = false;
    for(int L : LENGTHS) {
      if(len >= L+1 && buf[L] >= 0x80 && checksumOk(buf, L)) { handlePacket(buf, L); drop(L); found = true; break; }
    }
    if(found) continue;
    if(len >= (hint > 12 ? hint + 1 : 13)) { drop(1); countBad(1); continue; }
    return;  // wait for more bytes
  }
}

// The last packet of a burst has no following header byte; accept it on idle.
void flushIdle() {
  const int hint = expectedLength();
  if(hint && len == hint && buf[0] >= 0x80 && checksumOk(buf, hint)) { handlePacket(buf, hint); len = 0; return; }
  for(int L : LENGTHS)
    if(len == L && buf[0] >= 0x80 && checksumOk(buf, L)) { handlePacket(buf, L); len = 0; return; }
  if(len >= 24) { countBad(len); len = 0; }
}

void feed(uint8_t b) {
  if(len == sizeof(buf)) { countBad(1); drop(1); }
  buf[len++] = b;
  parse();
}

// ---- Wi-Fi settings (link task, core 0): scan, try a new profile, fall back ----
void wifiStore(const char* ssid, const char* password) {   // "" = forget (local_config.h again after a restart)
  Preferences p;
  if(!p.begin("wifi", false)) return;
  if(*ssid) { p.putString("ssid", ssid); p.putString("pass", password); } else p.clear();
  p.end();
}
void wifiScanNow() {
  portENTER_CRITICAL(&lock); wifiShared.scanning = true; portEXIT_CRITICAL(&lock);
  const int n = WiFi.scanNetworks();   // blocking, a few seconds; the bus link is TCP and catches up
  WifiNet found[WIFI_SCAN_MAX] = {};
  int count = 0;
  for(int i = 0; i < n; ++i) {
    const String name = WiFi.SSID(i);
    if(!name.length() || name.length() > 32) continue;   // hidden networks: type the name instead
    const int8_t rssi = int8_t(WiFi.RSSI(i));
    const bool open = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
    int at = -1;
    for(int k = 0; k < count; ++k) if(!strcmp(found[k].ssid, name.c_str())) { at = k; break; }
    if(at >= 0) { if(rssi > found[at].rssi) { found[at].rssi = rssi; found[at].open = open; } continue; }
    if(count < WIFI_SCAN_MAX) at = count++;
    else {   // full: replace the weakest if this one is stronger
      int weakest = 0;
      for(int k = 1; k < count; ++k) if(found[k].rssi < found[weakest].rssi) weakest = k;
      if(rssi <= found[weakest].rssi) continue;
      at = weakest;
    }
    snprintf(found[at].ssid, sizeof(found[at].ssid), "%s", name.c_str()); found[at].rssi = rssi; found[at].open = open;
  }
  WiFi.scanDelete();
  std::sort(found, found + count, [](const WifiNet& a, const WifiNet& b) { return a.rssi > b.rssi; });
  portENTER_CRITICAL(&lock);
  memcpy(wifiShared.nets, found, sizeof(found)); wifiShared.count = count;
  wifiShared.scanning = false; ++wifiShared.scanSeq;
  portEXIT_CRITICAL(&lock);
}
void wifiService() {
  if(!useWifi) return;
  portENTER_CRITICAL(&lock);
  const bool scan = wifiScanWanted; wifiScanWanted = false;
  const bool req = wifiRequest; wifiRequest = false;
  char ssid[33], pass[65];
  if(req) { memcpy(ssid, wifiReqSsid, sizeof(ssid)); memcpy(pass, wifiReqPassword, sizeof(pass)); }
  portEXIT_CRITICAL(&lock);
  if(scan) wifiScanNow();
  if(req) {   // try the new profile; the old one is kept until the new one works
    memcpy(wifiPrevSsid, wifiSsid, sizeof(wifiPrevSsid)); memcpy(wifiPrevPassword, wifiPassword, sizeof(wifiPrevPassword));
    memcpy(wifiSsid, ssid, sizeof(wifiSsid)); memcpy(wifiPassword, pass, sizeof(wifiPassword));
    memset(pass, 0, sizeof(pass));
    wifiTryAt = millis() | 1;
    wifiReason = 0;   // the failure reported must be this attempt's
    startWifi();
  }
  if(!wifiTryAt) return;
  // Kept: an address on the new network after it was begun (a stale "connected" from the old one does not count).
  const bool fresh = wifiGotIpAt && int32_t(wifiGotIpAt - wifiTryAt) >= 0;
  if(fresh && WiFi.status() == WL_CONNECTED && WiFi.SSID() == wifiSsid) {
    wifiTryAt = 0;
    wifiStore(wifiSsid, wifiPassword);
    memset(wifiPrevPassword, 0, sizeof(wifiPrevPassword));
    portENTER_CRITICAL(&lock);
    wifiShared.change = WIFI_CHANGE_OK; wifiShared.fromSettings = true;
    memcpy(wifiShared.ssid, wifiSsid, sizeof(wifiShared.ssid));
    portEXIT_CRITICAL(&lock);
  } else if(millis() - wifiTryAt > WIFI_TRY_MS) {   // not within the time: back to the previous profile
    wifiTryAt = 0;
    const uint8_t reason = wifiReason;
    memcpy(wifiSsid, wifiPrevSsid, sizeof(wifiSsid)); memcpy(wifiPassword, wifiPrevPassword, sizeof(wifiPassword));
    memset(wifiPrevPassword, 0, sizeof(wifiPrevPassword));
    startWifi();
    portENTER_CRITICAL(&lock);
    wifiShared.change = WIFI_CHANGE_FAILED; wifiShared.reason = reason;
    portEXIT_CRITICAL(&lock);
  }
}

// RS mode: the running command goes out once as RS|C (LANcap retries on the bus), then its RS|R is awaited.
void rsCommandStep() {
  if(!cmdRequested && shared.queued) {
    portENTER_CRITICAL(&lock);
    if(!cmdRequested) startQueuedLocked();
    portEXIT_CRITICAL(&lock);
  }
  if(!cmdRequested) return;
  portENTER_CRITICAL(&lock);
  const bool waiting = shared.command.state == CMD_SENDING;
  const uint8_t attempts = shared.command.attempts;
  const uint32_t startedAt = shared.command.at;
  const uint8_t result = rsResultId == rsWantId ? rsResult : 0;
  if(!waiting) cmdRequested = false;
  portEXIT_CRITICAL(&lock);
  if(!waiting) return;
  const uint32_t now = millis();
  auto finish = [&](bool ok) {
    portENTER_CRITICAL(&lock);
    CommandStatus& cmd = shared.command;
    cmd.state = ok ? CMD_DONE : CMD_FAILED; cmd.at = now;
    if(ok && cmd.kind == CMD_GAS_CLOSE) { shared.gas.seen = true; shared.gas.at = now; shared.gas.closedAt = uint64_t(esp_timer_get_time() / 1000); }
    cmdRequested = false;
    portEXIT_CRITICAL(&lock);
  };
  if(attempts == 0 && !rsTx) {   // LANcap reads only (RSBUS_TX=0, kill switch): it would answer fail|tx
    portENTER_CRITICAL(&lock); memcpy(rsWhy, "tx", 3); portEXIT_CRITICAL(&lock);
    finish(false); return;
  }
  if(attempts == 0) {   // not sent yet (LANcap's command queue may be full for a moment)
    if(now - startedAt > CMD_TOTAL_MS) { finish(false); return; }
    char line[2 * LANCAP_RS_PACKET_MAX + 24];
    rsCmdId = rsCmdId % 99999999u + 1;
    const size_t n = lancapRsCommand(rsCmdId, cmdPacket, size_t(cmdLength - 1), line, sizeof(line));   // without the checksum
    if(!n) { finish(false); return; }
    portENTER_CRITICAL(&lock);
    rsWantId = rsCmdId; rsResult = 0; rsResultId = 0;
    portEXIT_CRITICAL(&lock);
    if(lancapSendAny(line)) {   // the one path for bus commands
      cmdSentAt = now;
      portENTER_CRITICAL(&lock);
      ++shared.command.attempts;
      portEXIT_CRITICAL(&lock);
    }
    return;
  }
  if(result) finish(result == 1);
  else if(now - cmdSentAt > RS_RESULT_MS) finish(false);   // no RS|R: the outcome is unknown, shown as failed
}

void linkTask(void*) {
  NetworkClient client;
  uint32_t lastByte = 0;
  bool wasRs = false;
  WallpadLinkState state = WALLPAD_NOT_CONFIGURED;
  uint32_t stateIp = 0;
  auto publish = [&](WallpadLinkState s, uint32_t ip) {
    if(s != state || ip != stateIp) { state = s; stateIp = ip; setState(s, ip); }
  };
  auto failPending = []() {
    portENTER_CRITICAL(&lock);
    if(shared.command.state == CMD_SENDING) { shared.command.state = CMD_FAILED; shared.command.at = millis(); }
    cmdRequested = false;
    shared.queued = 0;   // nothing waits across a link drop
    portEXIT_CRITICAL(&lock);
  };
  for(;;) {
    expireZones();
    wifiService();
    if(!linkUp()) {
      failPending();
      client.stop();
      publish(useWifi ? WALLPAD_NO_WIFI : WALLPAD_NO_CABLE, 0);
      // A single WiFi.begin() at boot can be lost (coprocessor link still starting,
      // AP busy). Retry periodically until associated.
      if(useWifi && !wifiTryAt && millis() - wifiStartedAt > WIFI_RETRY_MS) startWifi();   // a profile on trial has its own time
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    const IPAddress ip = localIp();
    if(ip == IPAddress(0,0,0,0)) { failPending(); client.stop(); publish(WALLPAD_NO_IP, 0); vTaskDelay(pdMS_TO_TICKS(500)); continue; }
    updateRssi();
    // LANcap carries the bus only while its port is open (RS|S up or quiet) and its lines keep coming; a port that
    // is down or off, or 45 s of silence: the EW11 again (CAPS is not sent again when the port goes mid-connection).
    const uint8_t rsNow = rsState;
    if(rsMode && (rsNow == RS_UP || rsNow == RS_QUIET) && millis() - rsSeenAt < RS_SILENT_MS) {
      if(!wasRs) {
        rsActive = true;
        wasRs = true;
        failPending(); client.stop(); len = 0;
        portENTER_CRITICAL(&lock);
        sendSlot = false; justSent = false; queryHead = 0; shared.viaLancap = true;
        portEXIT_CRITICAL(&lock);
      }
      const bool up = rsNow == RS_UP;
      publish(up ? WALLPAD_CONNECTED : WALLPAD_CONNECTING, uint32_t(ip));
      if(up) rsCommandStep(); else failPending();
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }
    if(wasRs) {   // LANcap no longer carries the bus (link lost, or its CAPS dropped "rs"): the EW11 again
      wasRs = false; rsActive = false;
      failPending();
      portENTER_CRITICAL(&lock);
      shared.viaLancap = false; queryHead = 0;
      portEXIT_CRITICAL(&lock);
    }
    if(!targetHost || !*targetHost) {   // no EW11 configured: wait for LANcap's bus
      publish(WALLPAD_NOT_CONFIGURED, uint32_t(ip));
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    if(client.connected() && millis() - lastByte > SILENT_RECONNECT_MS) client.stop();  // EW11 gone
    if(!client.connected()) {
      publish(WALLPAD_CONNECTING, uint32_t(ip));
      client.stop();
      len = 0;
      // An EW11 that is gone must not hold this loop long (the switch to LANcap's bus, Wi-Fi service, stale values):
      // a short connect, and the pause between tries is spent looping.
      static uint32_t connectTriedAt = 0;
      if(connectTriedAt && millis() - connectTriedAt < 3000) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
      connectTriedAt = millis() | 1;
      if(!client.connect(targetHost, targetPort, 1500)) { failPending(); continue; }
      connectTriedAt = 0;
      client.setNoDelay(true);
      sendSlot = false; justSent = false; queryHead = 0;   // nothing from before the reconnect counts
      lastByte = millis();
    }
    publish(WALLPAD_CONNECTED, uint32_t(ip));
    if(!cmdRequested && shared.queued) {
      portENTER_CRITICAL(&lock);
      if(!cmdRequested) startQueuedLocked();   // checked again: the UI may have started one since the check above
      portEXIT_CRITICAL(&lock);
    }
    if(cmdRequested) {
      // Read the state and clear the request in one critical section: a new command
      // queued by the UI in between must not be dropped.
      portENTER_CRITICAL(&lock);
      const bool waiting = shared.command.state == CMD_SENDING;
      const uint8_t attempts = shared.command.attempts;
      const uint32_t startedAt = shared.command.at;
      if(!waiting) cmdRequested = false;  // answered (done) by the parser
      portEXIT_CRITICAL(&lock);
      if(waiting && (attempts == 0 || millis() - cmdSentAt > CMD_REPLY_MS)) {
        if(attempts >= CMD_MAX_ATTEMPTS || millis() - startedAt > CMD_TOTAL_MS) {
          portENTER_CRITICAL(&lock);
          shared.command.state = CMD_FAILED;
          shared.command.at = millis();
          cmdRequested = false;
          portEXIT_CRITICAL(&lock);
        } else if(sendSlot && len == 0 && millis() - lastByte >= 30) {
          client.write(cmdPacket, cmdLength);
          justSent = true;
          cmdSentAt = millis();
          sendSlot = false;
          portENTER_CRITICAL(&lock);
          ++shared.command.attempts;
          portEXIT_CRITICAL(&lock);
        }
      }
    }
    const int available = client.available();
    if(available > 0) {
      uint8_t chunk[128];
      const int n = client.read(chunk, std::min(available, int(sizeof(chunk))));
      for(int i=0; i<n; ++i) feed(chunk[i]);
      lastByte = millis();
    } else {
      if(len && millis()-lastByte > 30) flushIdle();
      vTaskDelay(pdMS_TO_TICKS(5));
    }
  }
}
}

// ---- LANcap event link ---------------------------------------------------------------
// Protocol (canonical: LANcap/ebyte/rootfs/overlay/usr/local/sbin/lancap-events, top comment):
//   LANcap broadcasts "LANCAP|1|<tcp port>" on UDP <beacon port> while no pad is connected; the panel
//   connects to the sender. LANcap: HELLO|LANcap|<nL>; panel: AUTH|<nP>|<mac("P|" nL nP)>; LANcap:
//   OK|<mac("L|" nP nL)>, checked here. Then every line is E|<seq>|<ciphertext hex>|<tag hex>: seq 1,2,3..,
//   tag = HMAC(kmac, "L2P|" seq ciphertext) checked before anything else, plaintext = ciphertext XOR
//   HMAC(kenc, seq block) blocks. kenc/kmac = HMAC(key, "enc|"/"mac|" nL nP). MACs are HMAC-SHA256 cut to
//   16 bytes; nonces 8 random bytes; hex lowercase. After AUTH the panel sends only commands (lancapSend):
//   C|<seq>|<ciphertext hex>|<tag hex>, seq 1,2,3.. per connection, tag = HMAC(kmac, "P2L|" seq ciphertext),
//   keystream block = HMAC(kenc, "P" seq block) (9-byte input). Commands: CALL|D / CALL|U (elevator down / up),
//   SET|key|value (a shared setting; LANcap also sends SET lines, applied by app.cpp), and for a lobby call (stage 2,
//   user 2026-12-08, no voice on the P4): ANSWER|<station>, OPEN, HANGUP (results RES|ANSWER|.., RES|OPEN|..).
//   A command is sent only on a live, authenticated link and dropped at once if the link breaks: never later.
namespace {
constexpr int LANCAP_LINE = 64;               // plaintext event line, NUL included (<= 63 bytes)
constexpr uint32_t LANCAP_STEP_MS = 5000;     // HELLO and OK must each arrive within this
constexpr uint32_t LANCAP_SILENT_MS = 30000;  // LANcap pings every 10 s: drop after 30 s without a frame
constexpr uint32_t LANCAP_RETRY_MS = 5000;    // after a failed or dropped connection
uint16_t beaconPort = 0;
uint8_t lancapKey[32];
volatile bool lancapRedialFlag = false;       // set by lancapRedial(), read by lancapTask
QueueHandle_t lancapQueue = nullptr;
QueueHandle_t lancapCmdQueue = nullptr;       // commands for LANcap (UI -> lancapTask), small and flushed on every connect
struct LancapTx { NetworkClient* c; uint32_t seq; const uint8_t* kenc; const uint8_t* kmac; };
LancapTx* lancapTx = nullptr;                 // set only while a session is authenticated
LancapStatus lancap = {};
struct LancapLine { char text[LANCAP_LINE]; };
uint32_t trustedPeer = 0, trustedAt = 0;      // lancapTask: the LANcap that last authenticated, when its session ended
struct BadSource { uint32_t ip; uint32_t at; };
BadSource badSources[4] = {};                 // lancapTask: sources whose handshake failed lately
int badNext = 0;

void lancapSet(bool connected, uint32_t peer) {
  portENTER_CRITICAL(&lock);
  lancap.connected = connected; lancap.peer = peer;
  if(connected) ++lancap.sessions;
  portEXIT_CRITICAL(&lock);
}
void lancapCount(bool accepted, const char* why = "", const char* text = nullptr) {
  portENTER_CRITICAL(&lock);
  if(accepted) { ++lancap.lines; lancap.lastAt = millis(); }
  else {
    ++lancap.rejected; lancap.rejAt = millis() | 1;
    if(text) snprintf(lancap.rej, sizeof(lancap.rej), "%s:%.32s", why, text);
    else snprintf(lancap.rej, sizeof(lancap.rej), "%s", why);
    for(char* c = lancap.rej; *c; ++c) if(*c == '|' || uint8_t(*c) < 32) *c = '_';   // one field on the NET line
  }
  portEXIT_CRITICAL(&lock);
}

void hmac256(const uint8_t* key, size_t keyLen, const uint8_t* data, size_t n, uint8_t out[32]) {
  // On failure (out of memory) the output would be stale stack bytes, possibly a MAC that matches: fill it with
  // random bytes instead, so a failed MAC never verifies and the link drops.
  if(mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, keyLen, data, n, out) != 0)
    esp_fill_random(out, 32);
}
int hexDigit(char c) {
  if(c >= '0' && c <= '9') return c - '0';
  if(c >= 'a' && c <= 'f') return c - 'a' + 10;
  if(c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
bool fromHex(const char* s, size_t hexLen, uint8_t* out) {
  if(hexLen % 2) return false;
  for(size_t i = 0; i < hexLen / 2; ++i) {
    const int hi = hexDigit(s[2*i]), lo = hexDigit(s[2*i+1]);
    if(hi < 0 || lo < 0) return false;
    out[i] = uint8_t(hi << 4 | lo);
  }
  return true;
}
void putBE(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

// An RS|.. line (lancap task): a status, a packet pair for the bus parser, or a command's result.
void rsLine(const char* s) {
  uint8_t q[LANCAP_RS_PACKET_MAX], r[LANCAP_RS_PACKET_MAX];
  int qn = 0, rn = 0;
  LancapRsState st; uint32_t n1, n2, id; bool flag; char why[12];
  if(lancapRsPair(s, q, qn, r, rn)) {
    rsSeenAt = millis();
    if(!rsActive) return;
    handlePacket(q, qn);            // the wallpad's packet first: the reply is read in its context
    if(rn) handlePacket(r, rn);
  } else if(lancapRsStatus(s, st, n1, n2, flag)) {
    rsState = st; rsTx = flag; rsSeenAt = millis();
  } else if(lancapRsResult(s, id, flag, why, sizeof(why))) {
    portENTER_CRITICAL(&lock);
    rsResultId = id; rsResult = flag ? 1 : 2;
    if(!flag) { why[sizeof(why) - 1] = 0; memset(rsWhy, 0, sizeof(rsWhy)); memcpy(rsWhy, why, strlen(why)); }
    portEXIT_CRITICAL(&lock);
  }
}

// One pad -> LANcap command frame (see the protocol comment). false: not sent.
bool sendCommand(LancapTx& t, const char* text) {
  char out[2 * LANCAP_TEXT_MAX + 48];
  const size_t len = lancapSeal(text, ++t.seq, t.kenc, t.kmac, out, sizeof(out));
  return len && t.c->write(reinterpret_cast<const uint8_t*>(out), len) == len;
}
// Called while waiting for LANcap's lines: send a queued command, if any.
void lancapPump() {
  char cmd[LANCAP_LINE];
  if(!lancapTx || !lancapCmdQueue || xQueueReceive(lancapCmdQueue, cmd, 0) != pdTRUE) return;
  sendCommand(*lancapTx, cmd);
}

// A link's reader: TCP data in whatever chunks it comes, lines out (LancapLines). Bytes after a line stay in buf for
// the next call, or for readExact() on the video link, whose binary records may come in the same chunk as its OK line.
struct LineReader {
  LancapLines lines;
  uint8_t buf[256];
  int pos = 0, len = 0;
  void reset() { lines.reset(); pos = len = 0; }
};
LineReader eventReader, videoReader;   // the lancap task's, the video task's
enum ReadResult : uint8_t { READ_LINE, READ_TOO_LONG, READ_FAIL };
// One line (r.lines.line()) within timeoutMs. pump: the event link's reader also sends queued commands meanwhile
// (only the lancap task may: that client is its own).
ReadResult readLine(NetworkClient& c, LineReader& r, uint32_t timeoutMs, bool pump) {
  const uint32_t start = millis();
  for(;;) {
    while(r.pos < r.len) {
      const LancapLines::Got g = r.lines.feed(char(r.buf[r.pos++]));
      if(g == LancapLines::LINE) return READ_LINE;
      if(g == LancapLines::LINE_TOO_LONG) return READ_TOO_LONG;
    }
    if(pump) lancapPump();
    if(millis() - start >= timeoutMs) return READ_FAIL;
    const int a = c.available();
    if(a > 0) {
      const int got = c.read(r.buf, std::min(a, int(sizeof(r.buf))));
      r.pos = 0; r.len = got > 0 ? got : 0;
      continue;
    }
    if(!c.connected()) return READ_FAIL;
    if(pump && (!linkUp() || lancapRedialFlag)) return READ_FAIL;   // not only at the next line (up to 30 s later)
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// HELLO -> AUTH -> OK (lancap_proto.h). On success the session keys are in kenc/kmac. video: the video link's labels,
// so neither session can stand in for the other.
bool handshake(NetworkClient& c, LineReader& r, uint8_t kenc[32], uint8_t kmac[32], bool video = false) {
  r.reset();
  uint8_t nl[8], np[8];
  if(readLine(c, r, LANCAP_STEP_MS, !video) != READ_LINE || !lancapHello(r.lines.line(), nl)) return false;
  esp_fill_random(np, sizeof(np));
  char out[64];
  const size_t n = lancapAuth(lancapKey, video, nl, np, out, sizeof(out));
  if(!n || c.write(reinterpret_cast<const uint8_t*>(out), n) != n) return false;
  if(readLine(c, r, LANCAP_STEP_MS, !video) != READ_LINE) return false;
  if(!lancapOkValid(r.lines.line(), lancapKey, video, nl, np)) return false;   // not the LANcap that holds our key
  lancapKeys(lancapKey, video, nl, np, kenc, kmac);
  return true;
}

void lancapTask(void*) {
  NetworkUDP udp;
  bool udpOn = false;
  uint32_t lastTry = 0; bool tried = false;
  for(;;) {
    if(!linkUp() || localIp() == IPAddress(0,0,0,0)) {
      if(udpOn) { udp.stop(); udpOn = false; }
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    if(!udpOn && !(udpOn = udp.begin(beaconPort))) { vTaskDelay(pdMS_TO_TICKS(1000)); continue; }
    if(udp.parsePacket() <= 0) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
    char beacon[32];
    const int got = udp.read(beacon, sizeof(beacon) - 1);
    udp.flush();   // drop the rest of a long packet: parsePacket() returns 0 while any of it is unread (core 3.3.7)
    beacon[got > 0 ? got : 0] = 0;
    const IPAddress from = udp.remoteIP();
    unsigned port = 0; char extra = 0;
    const int fields = sscanf(beacon, "LANCAP|1|%u%c", &port, &extra);
    if(!((fields == 1 || (fields == 2 && (extra == '\n' || extra == '\r'))) && port >= 1 && port <= 65535)) continue;
    // Anyone on the network can send a beacon. For 2 minutes after a session the LANcap that authenticated is the only
    // one answered, and a source whose handshake failed is not tried again for 60 s: beacons from someone else cannot
    // keep the panel away from the real LANcap.
    const uint32_t src = uint32_t(from);
    if(trustedPeer && src != trustedPeer && millis() - trustedAt < 120000) continue;
    bool blocked = false;
    for(const BadSource& b : badSources) if(b.ip == src && millis() - b.at < 60000) blocked = true;
    if(blocked) continue;
    if(tried && millis() - lastTry < LANCAP_RETRY_MS) continue;      // slow down after a failure or drop
    tried = true; lastTry = millis();
    NetworkClient c;
    if(!c.connect(from, uint16_t(port), 3000)) continue;
    c.setNoDelay(true);
    uint8_t kenc[32], kmac[32];
    lancapRedialFlag = false;   // asked of the session that just ended: this is the new one
    if(!handshake(c, eventReader, kenc, kmac)) {
      c.stop(); lancapCount(false, "auth"); lastTry = millis();
      badSources[badNext] = {src, millis() | 1}; badNext = (badNext + 1) % 4;
      continue;
    }
    trustedPeer = src;
    // Empty the command queue before "connected" is published: nothing queued earlier may go out in this
    // session, and a lancapSend() accepted from now on is not wiped.
    lancapRedialFlag = false;
    xQueueReset(lancapCmdQueue);
    {   // the UI learns of the new session in order: old lines go, then the marker, then this session's lines
      xQueueReset(lancapQueue);
      LancapLine marker = {}; snprintf(marker.text, sizeof(marker.text), "%s", LANCAP_NEW_SESSION);
      xQueueSend(lancapQueue, &marker, 0);
    }
    LancapTx tx = {&c, 0, kenc, kmac};
    lancapTx = &tx;
    lancapSet(true, uint32_t(from));
    uint32_t seq = 1;
    const uint32_t since = millis();
    char text[LANCAP_LINE];
    while(linkUp() && !lancapRedialFlag) {   // redial is noticed at the next line (PING every 10 s)
      const ReadResult rr = readLine(c, eventReader, LANCAP_SILENT_MS, true);
      if(rr == READ_FAIL) break;
      // A line too long to verify (a newer LANcap's): skipped, its number counts. Someone on the path who sends one
      // only makes the next genuine line fail its number, which drops the link (as cutting it would).
      if(rr == READ_TOO_LONG) { ++seq; lancapCount(false, "long"); continue; }
      const LancapFrame f = lancapOpen(eventReader.lines.line(), seq, kenc, kmac, text, sizeof(text));
      if(f == FRAME_BAD) { lancapCount(false, "bad"); break; }   // gap, replay, forgery
      ++seq;
      if(f == FRAME_SKIP) { lancapCount(false, "skip"); continue; }
      if(!lancapKnownEvent(text)) { lancapCount(false, "unknown", text); continue; }   // genuine, not for us
      if(!strncmp(text, "RS|", 3)) { rsLine(text); lancapCount(true); continue; }   // the bus: taken here, not by the UI
      if(!strncmp(text, "CAPS|", 5)) {   // (also passed on: the UI reads the other features)
        const bool rs = lancapCapsHas(text, "rs");
        if(rs && !rsMode) { rsState = RS_OFF; rsSeenAt = millis(); rsMode = sendCommand(tx, "RS|SUB|1"); }
        else if(!rs) rsMode = false;
      }
      LancapLine item; memcpy(item.text, text, sizeof(item.text));
      // The UI takes lines every 250 ms: when it is behind, wait for it (TCP holds LANcap back) rather than lose a ring.
      lancapCount(xQueueSend(lancapQueue, &item, pdMS_TO_TICKS(2000)) == pdTRUE);
    }
    rsMode = false; rsState = RS_OFF;   // the bus went with the link (the link task returns to the EW11)
    lancapSet(false, 0);       // first: lancapSend() refuses from here on
    trustedAt = millis();      // the same LANcap is expected back first
    lancapTx = nullptr;
    xQueueReset(lancapCmdQueue);   // a command that never got out is dropped, not sent later
    c.stop();
    memset(kenc, 0, sizeof(kenc)); memset(kmac, 0, sizeof(kmac));
    // A link that lasted 10 s or more and then dropped: connect again at the next beacon, not after LANCAP_RETRY_MS.
    // LANcap keeps a panel's lobby call only 5 s for a panel that comes back (stage 2). Short-lived links (and failed
    // handshakes above) keep the spacing, so a link that keeps breaking cannot loop.
    lastTry = millis() - (millis() - since >= 10000 ? LANCAP_RETRY_MS : 0);
  }
}

// ---- LANcap video (canonical: "Video" in the lancap-events header) ----
// After the handshake (video labels) LANcap sends binary records: length(4 BE, of what follows) seq(4 BE, 1, 2, ..)
// ciphertext tag(16). tag = HMAC(kmac, "VID|" seq ciphertext) cut to 16, checked first; keystream block b =
// HMAC(kenc, "V" seq b). Plaintext: S<station> (rings), F<flags><rtp ts 4><H.263 picture> (flags bit 0 intra),
// E<reason> (no more pictures for this call), K (keepalive every 10 s), A<G.723.1> (the caller's voice: recorded in the
// call's clip, clip.cpp; the panel has no speaker). The panel sends nothing after AUTH.
constexpr uint16_t VIDEO_PORT = 8893;
constexpr uint32_t VIDEO_SILENT_MS = 30000;   // K every 10 s
constexpr size_t VIDEO_RECORD_MAX = LANCAP_VIDEO_RECORD_MAX;
constexpr int VIDEO_BUFFERS = 3;              // shown, held by the UI, written: never the same one
portMUX_TYPE videoLock = portMUX_INITIALIZER_UNLOCKED;
volatile bool videoOn = false;
volatile bool videoHidden = false;            // videoStop() while a clip records: the link stays until the clip ends
volatile uint32_t videoGen = 0;               // a new start or stop: the running session ends
TaskHandle_t videoTaskHandle = nullptr;
H263Decoder videoDecoder;
uint16_t* videoPixels[VIDEO_BUFFERS] = {};
int videoShown = -1, videoHeld = -1;          // buffer indexes (under videoLock)
uint16_t videoW = 0, videoH = 0;
uint32_t videoPictureSeq = 0;
VideoStatus video = {};                       // under videoLock
uint32_t cryptoUsLeft = 0, pictureUsLeft = 0;  // video task: sub-millisecond rests of video.cryptoMs / pictureMs

// HMAC-SHA256 under one fixed 32-byte key: the key's inner and outer pads are hashed once (begin), each message then costs
// only its own blocks. A 32-byte keystream block takes 2 SHA-256 compressions instead of the 4 of mbedtls_md_hmac_reset/
// update/finish, and a record's tag needs no setup or allocation.
struct FastHmac {
  mbedtls_sha256_context in, out;
  bool ok = false;
  void begin(const uint8_t key[32]) {
    uint8_t pad[64];
    mbedtls_sha256_init(&in); mbedtls_sha256_init(&out);
    for(int i = 0; i < 64; ++i) pad[i] = uint8_t((i < 32 ? key[i] : 0) ^ 0x36);
    ok = mbedtls_sha256_starts(&in, 0) == 0 && mbedtls_sha256_update(&in, pad, 64) == 0;
    for(int i = 0; i < 64; ++i) pad[i] = uint8_t((i < 32 ? key[i] : 0) ^ 0x5c);
    ok = ok && mbedtls_sha256_starts(&out, 0) == 0 && mbedtls_sha256_update(&out, pad, 64) == 0;
    memset(pad, 0, sizeof(pad));
  }
  void end() { mbedtls_sha256_free(&in); mbedtls_sha256_free(&out); ok = false; }   // free also wipes the states
  bool mac(const uint8_t* a, size_t na, const uint8_t* b, size_t nb, uint8_t res[32]) const {   // HMAC(key, a || b)
    if(!ok) return false;
    mbedtls_sha256_context c;
    uint8_t inner[32];
    mbedtls_sha256_init(&c); mbedtls_sha256_clone(&c, &in);
    bool r = mbedtls_sha256_update(&c, a, na) == 0 && (!nb || mbedtls_sha256_update(&c, b, nb) == 0) &&
             mbedtls_sha256_finish(&c, inner) == 0;
    mbedtls_sha256_free(&c);
    mbedtls_sha256_init(&c); mbedtls_sha256_clone(&c, &out);
    r = r && mbedtls_sha256_update(&c, inner, 32) == 0 && mbedtls_sha256_finish(&c, res) == 0;
    mbedtls_sha256_free(&c);
    return r;
  }
};

// ---- LANcap recordings over the same link (WALLPAD_PROXY.md 7.5) ----
void videoTag(const FastHmac& kmac, const char* label, uint32_t seq, const uint8_t* ct, size_t n, uint8_t out[32]);
// The UI's wishes (under videoLock): the recording to play and from which second (serial: every start, seek or stop),
// and the recordings whose first picture is wanted. Panel -> LANcap records: P<id>|<s>, T<id>, X.
struct PlayWish { uint32_t id, startSec, serial; bool want; };
PlayWish playWish = {};
RecPlayStatus playStat = {};                  // under videoLock
bool playShowing = false;                     // under videoLock: playback pictures go to the screen
constexpr int THUMB_QUEUE = 8;
uint32_t thumbQueue[THUMB_QUEUE]; int thumbCount = 0;   // under videoLock
uint32_t thumbAsked = 0;                      // the T on the link, waiting for its Z (written under videoLock)
uint32_t thumbAskedAt = 0;
bool thumbGot = false;                        // its picture is in thumbPixels
uint16_t* thumbPixels = nullptr;              // the finished thumbnail until the UI takes it (PSRAM)
uint32_t thumbDoneId = 0; uint8_t thumbDoneHow = 0;   // under videoLock (see recThumbTake)
volatile uint32_t linkLingerUntil = 0;        // millis() | 1: a recordings link stays up until then (0: none)
uint32_t playAskedMs = 0;                     // under videoLock: when the UI asked to play (an answer is due within 15 s)
int playPending = 0;                          // video task: P records sent and not answered yet (R, or a Z other than stop/end)
uint32_t thumbModeId = 0;                     // video task: the recording the R of the thumbnail being received named
void* voiceDec[2] = {};                       // G.723.1 decoders for a playback's two voices (PSRAM)
int16_t voicePcm[G723_PCM_SAMPLES];
// The session's sending side (video task only; set while a session is up).
NetworkClient* vClient = nullptr;
const FastHmac* vKs = nullptr;                // keyed with kenc
const FastHmac* vKmac = nullptr;              // keyed with kmac
uint32_t vUpSeq = 0, playSentSerial = 0, playAskedAt = 0;
bool playOpen = false;                        // a P went out since the last X or end

// ---- the complex CCTV over the same link (WALLPAD_PROXY.md 7.7): panel -> LANcap C<ch> (0: stop), LANcap -> panel
// J<ch>|<JPEG> and Q<ch>|<why> ----
struct CctvWish { uint8_t ch; uint32_t serial; };
CctvWish cctvWish = {};                       // under videoLock: the channel the UI wants (serial: every start, change, stop)
CctvStatus cctvStat = {};                     // under videoLock
bool cctvShowing = false;                     // under videoLock: CCTV pictures go to the screen
uint32_t cctvSentSerial = 0, cctvSentAt = 0;  // video task
bool cctvOpen = false;                        // video task: LANcap is sending (a C<ch> went out, no Q or C0 since)
int cctvBadRun = 0;                           // video task: pictures in a row that did not decode
uint8_t* cctvTestBuf = nullptr;               // serial CCTV TEST: a JPEG for the video task to show (PSRAM)
volatile size_t cctvTestLen = 0;
constexpr uint32_t CCTV_REPEAT_MS = 30000;    // LANcap ends a view after 120 s without C
constexpr int CCTV_MAX_W = 704, CCTV_MAX_H = 576;   // larger pictures are refused (halved, these fill the video box)

// Connect for: a call, a playback, thumbnails, the CCTV. Stay connected also for a thumbnail on the way and for the linger.
bool linkWanted(bool connected) {
  portENTER_CRITICAL(&videoLock);
  bool w = videoOn || playWish.want || thumbCount > 0 || (connected && thumbAsked) || cctvWish.ch != 0;
  portEXIT_CRITICAL(&videoLock);
  if(w || otaWantsLink()) return true;   // ... and an update being fetched (ota.cpp)
  const uint32_t until = linkLingerUntil;
  if(until && int32_t(until - millis()) > 0) return connected;
  linkLingerUntil = 0;
  return false;
}
// A play asked for and not answered (no link, a refused connect, LANcap silent): it ends after 15 s.
void playTimeout() {
  portENTER_CRITICAL(&videoLock);
  if(playStat.state == RECPLAY_ASKING && playWish.want && millis() - playAskedMs > 15000) {
    playStat.state = RECPLAY_ENDED; snprintf(playStat.end, sizeof(playStat.end), "noanswer"); playWish.want = false;
  }
  portEXIT_CRITICAL(&videoLock);
}
// One panel -> LANcap record (text, at most 48 bytes): length(4) seq(4) ciphertext tag(16); keystream block b =
// HMAC(kenc, "U" seq b), tag = HMAC(kmac, "VUP|" seq ciphertext) cut to 16 (LANcap video.c vconn_read).
bool videoUp(const char* text) {
  const size_t n = strlen(text);
  if(!vClient || !vKs || !vKmac || n < 1 || n > 48) return false;
  uint8_t out[8 + 48 + 16];
  const uint32_t s = ++vUpSeq;
  putBE(out, uint32_t(4 + n + 16)); putBE(out + 4, s);
  for(size_t b = 0; b * 32 < n; ++b) {
    uint8_t in[9], k[32];
    in[0] = 'U'; putBE(in + 1, s); putBE(in + 5, uint32_t(b));
    if(!vKs->mac(in, 9, nullptr, 0, k)) return false;
    for(size_t i = b * 32; i < n && i < b * 32 + 32; ++i) out[8 + i] = uint8_t(text[i]) ^ k[i - b * 32];
  }
  uint8_t tag[32];
  videoTag(*vKmac, "VUP|", s, out + 8, n, tag);
  memcpy(out + 8 + n, tag, 16);
  return vClient->write(out, 8 + n + 16) == 8 + n + 16;
}
void thumbFinish(uint8_t how) {   // the T on the link is answered (or given up): its result waits for the UI
  portENTER_CRITICAL(&videoLock);
  if(!thumbDoneId) { thumbDoneId = thumbAsked; thumbDoneHow = how; }
  thumbAsked = 0;
  portEXIT_CRITICAL(&videoLock);
  thumbGot = false;
}
void cctvTestStep();
// Requests from the UI go out from here (the video task owns the socket): between records and while waiting.
void videoPump() {
  cctvTestStep();
  otaStep();   // an update ready and the UI parked: write and restart
  if(!vClient) return;
  portENTER_CRITICAL(&videoLock);
  const PlayWish w = playWish;
  const CctvWish cw = cctvWish;
  const uint32_t next = thumbCount ? thumbQueue[0] : 0;
  const bool live = videoOn, resultWaiting = thumbDoneId != 0;
  portEXIT_CRITICAL(&videoLock);
  playTimeout();
  // Update pieces only while nothing else uses the link (a call, a playback, a thumbnail, the CCTV come first).
  otaPump(live || w.want || playOpen || cw.ch != 0 || next != 0 || thumbAsked != 0, videoUp);
  // CCTV: a start, change or stop at once; while LANcap sends, C<ch> again every CCTV_REPEAT_MS (not after its Q: a view
  // that ended starts again only when the UI asks).
  if(cw.serial != cctvSentSerial || (cw.ch && cctvOpen && millis() - cctvSentAt > CCTV_REPEAT_MS)) {
    cctvSentSerial = cw.serial;
    if(cw.ch || cctvOpen) {
      char t[8]; snprintf(t, sizeof(t), "C%u", unsigned(cw.ch));
      videoUp(t);   // a failed write: the read fails next and the session ends
      cctvSentAt = millis(); cctvOpen = cw.ch != 0;
    }
  }
  if(w.serial != playSentSerial) {
    playSentSerial = w.serial;
    char t[32];
    if(w.want) snprintf(t, sizeof(t), "P%lu|%lu", (unsigned long)w.id, (unsigned long)w.startSec);
    else snprintf(t, sizeof(t), "X");
    if(w.want || playOpen) videoUp(t);   // a failed write: the read fails next and the session ends
    if(w.want) { ++playPending; playOpen = true; playAskedAt = millis(); }
    else playOpen = false;
    return;
  }
  if(thumbAsked) {
    if(millis() - thumbAskedAt > 10000) thumbFinish(2);   // no answer: ask again later
    return;
  }
  if(!next || w.want || live || resultWaiting) return;   // one at a time, after the UI took the last one
  portENTER_CRITICAL(&videoLock);
  if(thumbCount && thumbQueue[0] == next) { memmove(thumbQueue, thumbQueue + 1, size_t(thumbCount - 1) * 4); --thumbCount; }
  thumbAsked = next;
  portEXIT_CRITICAL(&videoLock);
  thumbAskedAt = millis(); thumbGot = false;
  char t[16]; snprintf(t, sizeof(t), "T%lu", (unsigned long)next);
  videoUp(t);
}

void* psramAlloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
void psramFree(void* p) { heap_caps_free(p); }
void videoError(const char* e) {
  portENTER_CRITICAL(&videoLock);
  snprintf(video.error, sizeof(video.error), "%s", e);
  portEXIT_CRITICAL(&videoLock);
}
// Exactly n bytes within timeoutMs; false on timeout, close, or when this session is no longer wanted. Bytes the
// handshake's reader already took from the socket come first.
volatile bool videoCutWanted = false;
bool readExact(NetworkClient& c, LineReader& r, uint8_t* buf, size_t n, uint32_t timeoutMs, uint32_t gen) {
  if(videoCutWanted) { videoCutWanted = false; return false; }   // test: as if the link dropped
  size_t got = 0;
  if(r.pos < r.len) {
    const size_t k = std::min(size_t(r.len - r.pos), n);
    memcpy(buf, r.buf + r.pos, k); r.pos += int(k); got = k;
  }
  const uint32_t start = millis();
  while(got < n) {
    if(!linkWanted(true) || gen != videoGen || millis() - start > timeoutMs) return false;
    const int a = c.available();
    if(a <= 0) {
      if(!c.connected()) return false;
      videoPump();
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }
    const int r = c.read(buf + got, std::min(size_t(a), n - got));
    if(r > 0) got += size_t(r);
  }
  return true;
}
// HMAC(kmac, label seq ciphertext) without copying the ciphertext; label "VID|" (LANcap -> panel) or "VUP|" (panel ->
// LANcap). On an error: random bytes (never verifies).
void videoTag(const FastHmac& kmac, const char* label, uint32_t seq, const uint8_t* ct, size_t n, uint8_t out[32]) {
  uint8_t head[8]; memcpy(head, label, 4); putBE(head + 4, seq);
  if(!kmac.mac(head, 8, ct, n, out)) esp_fill_random(out, 32);
}
struct VideoKeys { const FastHmac* tag; const FastHmac* ks; };   // a session's keyed tag and keystream HMACs
void videoTagFn(void* ctx, uint32_t seq, const uint8_t* ct, size_t n, uint8_t out[32]) {
  videoTag(*static_cast<VideoKeys*>(ctx)->tag, "VID|", seq, ct, n, out);
}
void videoKeystreamFn(void* ctx, uint32_t seq, uint32_t block, uint8_t out[32]) {
  uint8_t in[9];
  lancapVideoBlockInput(seq, block, in);
  if(!static_cast<VideoKeys*>(ctx)->ks->mac(in, 9, nullptr, 0, out)) esp_fill_random(out, 32);   // garbage, never a picture
}
// One decoded picture -> a free RGB565 buffer -> shown.
void videoPublish(uint32_t gen, bool play) {
  const int w = videoDecoder.width(), h = videoDecoder.height();
  const int num = w <= 176 ? 2 : 1, den = w > 352 ? 2 : 1;
  int target = -1;
  portENTER_CRITICAL(&videoLock);
  for(int i = 0; i < VIDEO_BUFFERS; ++i) if(i != videoShown && i != videoHeld) { target = i; break; }
  portEXIT_CRITICAL(&videoLock);
  if(target < 0) return;
  videoDecoder.toRgb565(videoPixels[target], VIDEO_BOX_W, num, den);
  portENTER_CRITICAL(&videoLock);
  // not after a stop, a hide or a newer call's start; a playback's only while it is wanted on screen (never over a call)
  if(play ? playShowing && !videoOn : gen == videoGen && videoOn && !videoHidden) {
    videoShown = target; videoW = uint16_t(w * num / den); videoH = uint16_t(h * num / den);
    if(++videoPictureSeq == 0) videoPictureSeq = 1;
    video.w = uint16_t(w); video.h = uint16_t(h);
  }
  portEXIT_CRITICAL(&videoLock);
}
bool videoMemory() {
  if(!thumbPixels) thumbPixels = static_cast<uint16_t*>(psramAlloc(size_t(REC_THUMB_W) * REC_THUMB_H * 2));
  for(int i = 0; i < 2; ++i) if(!voiceDec[i]) voiceDec[i] = psramAlloc(g723_pcm_size());
  if(!thumbPixels || !voiceDec[0] || !voiceDec[1]) return false;
  if(videoPixels[0]) return true;
  if(!videoDecoder.begin(psramAlloc, psramFree)) return false;
  for(int i = 0; i < VIDEO_BUFFERS; ++i) {
    videoPixels[i] = static_cast<uint16_t*>(psramAlloc(size_t(VIDEO_BOX_W) * VIDEO_BOX_H * 2));
    if(!videoPixels[i]) {
      for(int j = 0; j < i; ++j) { psramFree(videoPixels[j]); videoPixels[j] = nullptr; }
      videoDecoder.end();
      return false;
    }
  }
  return true;
}

// Breadcrumbs (debug, see wallpad_link.h): RTC memory keeps them through a panic restart.
RTC_NOINIT_ATTR uint32_t crumbVideoStage, crumbUiStage, crumbMagic;
constexpr uint32_t CRUMB_MAGIC = 0x48504352;   // "HPCR": the values are ours (not power-on garbage)
inline void crumbVideo(uint32_t stage) { crumbVideoStage = stage; }

// The thumbnail of the picture just decoded (CIF / 4, QCIF / 2) into thumbPixels, through a free picture buffer.
bool makeThumb() {
  const int w = videoDecoder.width(), h = videoDecoder.height();
  if(w <= 0 || h <= 0 || !thumbPixels) return false;
  const int den = std::max(1, w / REC_THUMB_W);
  int target = -1;
  portENTER_CRITICAL(&videoLock);
  for(int i = 0; i < VIDEO_BUFFERS; ++i) if(i != videoShown && i != videoHeld) { target = i; break; }
  portEXIT_CRITICAL(&videoLock);
  if(target < 0) return false;
  videoDecoder.toRgb565(videoPixels[target], VIDEO_BOX_W, 1, den);
  const int tw = std::min(REC_THUMB_W, w / den), th = std::min(REC_THUMB_H, h / den);
  for(int y = 0; y < REC_THUMB_H; ++y)
    for(int x = 0; x < REC_THUMB_W; ++x)
      thumbPixels[y * REC_THUMB_W + x] = x < tw && y < th ? videoPixels[target][y * VIDEO_BOX_W + x] : 0;
  return true;
}
// ---- CCTV pictures: the P4's JPEG engine (the driver takes turns with the map's and the clip viewer's engines) ----
jpeg_decoder_handle_t cctvEng = nullptr;
uint8_t* cctvIn = nullptr; size_t cctvInCap = 0;     // the engine reads aligned DMA memory
uint8_t* cctvOut = nullptr; size_t cctvOutCap = 0;   // RGB888, grown to the largest picture seen
// The engine expands Y'CbCr as limited range while a JFIF file is full range (measured for clip.cpp's viewer): each
// channel is taken back by c * 219 / 255 + 16.
uint8_t cctvBack[256];
bool cctvBackReady = false;
// One JPEG -> a free picture buffer (halved when larger than the video box) -> shown while the CCTV is on screen and
// this is the channel wanted (ch 0: the serial test's picture).
bool cctvShow(const uint8_t* jpg, size_t n, int ch) {
  const uint32_t t0 = micros();
  int w = 0, h = 0, stride = 0;
  bool ok = false;
  do {
    if(!cctvEng) {
      jpeg_decode_engine_cfg_t ec = {}; ec.timeout_ms = 200;
      if(jpeg_new_decoder_engine(&ec, &cctvEng) != ESP_OK) { cctvEng = nullptr; break; }
    }
    if(!cctvIn) {
      jpeg_decode_memory_alloc_cfg_t mi = {}; mi.buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER;
      cctvIn = static_cast<uint8_t*>(jpeg_alloc_decoder_mem(VIDEO_RECORD_MAX, &mi, &cctvInCap));
      if(!cctvIn) { cctvInCap = 0; break; }
    }
    if(n < 4 || n > cctvInCap) break;
    memcpy(cctvIn, jpg, n);
    jpeg_decode_picture_info_t info = {};
    if(jpeg_decoder_get_info(cctvIn, uint32_t(n), &info) != ESP_OK) break;
    w = int(info.width); h = int(info.height);
    if(w < 16 || h < 16 || w > CCTV_MAX_W || h > CCTV_MAX_H) break;
    // Rows are read packed (stride w): only a width of whole blocks is taken, so padding can never skew the picture.
    const int mcuW = info.sample_method == JPEG_DOWN_SAMPLING_YUV420 || info.sample_method == JPEG_DOWN_SAMPLING_YUV422 ? 16 : 8;
    if(w % mcuW) break;
    const int aw = (w + 15) / 16 * 16, ah = (h + 15) / 16 * 16;
    const size_t need = size_t(aw) * ah * 3;
    if(need > cctvOutCap) {
      if(cctvOut) heap_caps_free(cctvOut);
      jpeg_decode_memory_alloc_cfg_t mo = {}; mo.buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER;
      cctvOut = static_cast<uint8_t*>(jpeg_alloc_decoder_mem(need, &mo, &cctvOutCap));
      if(!cctvOut) { cctvOutCap = 0; break; }
    }
    jpeg_decode_cfg_t cfg = {};
    cfg.output_format = JPEG_DECODE_OUT_FORMAT_RGB888; cfg.rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR;
    cfg.conv_std = JPEG_YUV_RGB_CONV_STD_BT601;
    uint32_t got = 0;
    if(jpeg_decoder_process(cctvEng, &cfg, cctvIn, uint32_t(n), cctvOut, uint32_t(cctvOutCap), &got) != ESP_OK) break;
    stride = w;   // a whole number of blocks wide (checked above): padded and packed rows are the same
    (void)got;
    ok = true;
  } while(false);
  int target = -1;
  if(ok) {
    portENTER_CRITICAL(&videoLock);
    for(int i = 0; i < VIDEO_BUFFERS; ++i) if(i != videoShown && i != videoHeld) { target = i; break; }
    portEXIT_CRITICAL(&videoLock);
  }
  if(ok && target >= 0 && videoPixels[target]) {
    if(!cctvBackReady) { for(int c = 0; c < 256; ++c) cctvBack[c] = uint8_t((c * 219 + 127) / 255 + 16); cctvBackReady = true; }
    const int den = w > VIDEO_BOX_W || h > VIDEO_BOX_H ? 2 : 1, ow = w / den, oh = h / den;
    uint16_t* o = videoPixels[target];
    for(int y = 0; y < oh; ++y) {
      const uint8_t* s = cctvOut + size_t(y * den) * stride * 3;
      uint16_t* d = o + y * VIDEO_BOX_W;
      for(int x = 0; x < ow; ++x, s += 3 * den) {   // BGR order: blue first
        const uint8_t r = cctvBack[s[2]], g = cctvBack[s[1]], b = cctvBack[s[0]];
        d[x] = uint16_t((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
      }
    }
    const uint32_t us = micros() - t0;
    portENTER_CRITICAL(&videoLock);
    if(cctvShowing && !videoOn && (ch == 0 || (ch == cctvWish.ch && cctvStat.state != CCTV_ENDED))) {
      videoShown = target; videoW = uint16_t(ow); videoH = uint16_t(oh);
      if(++videoPictureSeq == 0) videoPictureSeq = 1;
      cctvStat.state = CCTV_SHOWING; cctvStat.lastAt = millis() | 1;
    }
    ++cctvStat.pictures; cctvStat.w = uint16_t(w); cctvStat.h = uint16_t(h);
    cctvStat.decodeUs = us; if(us > cctvStat.decodeMaxUs) cctvStat.decodeMaxUs = us;
    portEXIT_CRITICAL(&videoLock);
    cctvBadRun = 0;
    return true;
  }
  bool stop = false;
  portENTER_CRITICAL(&videoLock);
  ++cctvStat.bad;
  if(ok) {}   // decoded, but every buffer was busy (the UI holds one, one is shown): this picture is skipped
  else if(++cctvBadRun >= 5 && ch && ch == cctvWish.ch && cctvStat.state != CCTV_ENDED) {   // nothing decodes: stop asking
    cctvStat.state = CCTV_ENDED; snprintf(cctvStat.end, sizeof(cctvStat.end), "bad");
    cctvWish.ch = 0; ++cctvWish.serial; stop = true;
  }
  portEXIT_CRITICAL(&videoLock);
  if(stop) cctvBadRun = 0;
  return false;
}
void cctvTestStep() {   // video task
  if(!cctvTestLen) return;
  if(videoMemory()) cctvShow(cctvTestBuf, cctvTestLen, 0);
  cctvTestLen = 0;
}
void playVoice(int side, const uint8_t* p, size_t n) {   // a playback's A (caller) or B (home) record
  if(!voiceDec[side]) return;
  const uint32_t t0 = micros();
  uint32_t frames = 0;
  while(n > 0) {
    const int used = g723_pcm_decode(voiceDec[side], p, int(n), voicePcm);
    if(used <= 0) break;
    p += used; n -= size_t(used); ++frames;
    soundVoicePush(side, voicePcm, G723_PCM_SAMPLES);
  }
  static uint32_t usLeft = 0;   // sub-millisecond rest carried over
  usLeft += micros() - t0;
  portENTER_CRITICAL(&videoLock);
  video.voiceFrames += frames; video.voiceMs += usLeft / 1000;
  portEXIT_CRITICAL(&videoLock);
  usLeft %= 1000;
}

void videoTask(void*) {
  uint8_t* rec = nullptr;
  for(;;) {
    crumbVideo(1);
    playTimeout();
    cctvTestStep();
    otaStep();
    if(!linkWanted(false)) { ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000)); continue; }
    const uint32_t gen = videoGen;
    // Kept only for the recording (the popup was closed) and the clip is over: nothing to reconnect for.
    if(videoOn && videoHidden && !clipRecording()) {
      portENTER_CRITICAL(&videoLock); if(gen == videoGen) videoOn = false; portEXIT_CRITICAL(&videoLock);
      continue;
    }
    portENTER_CRITICAL(&lock);
    const uint32_t peer = lancap.connected ? lancap.peer : 0;
    portEXIT_CRITICAL(&lock);
    if(!peer || !linkUp()) { vTaskDelay(pdMS_TO_TICKS(500)); continue; }
    crumbVideo(2);
    if(!rec) rec = static_cast<uint8_t*>(psramAlloc(VIDEO_RECORD_MAX));
    if(!rec || !videoMemory()) {
      videoError("no memory");
      portENTER_CRITICAL(&videoLock);
      if(gen == videoGen) videoOn = false;   // not a newer call's
      playWish.want = false; thumbCount = 0;
      if(playStat.state == RECPLAY_ASKING) { playStat.state = RECPLAY_ENDED; snprintf(playStat.end, sizeof(playStat.end), "err"); }
      portEXIT_CRITICAL(&videoLock);
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    crumbVideo(3);
    NetworkClient c;
    if(!c.connect(IPAddress(peer), VIDEO_PORT, 3000)) { videoError("connect failed"); vTaskDelay(pdMS_TO_TICKS(2000)); continue; }
    c.setNoDelay(true);
    uint8_t kenc[32], kmac[32];
    crumbVideo(4);
    if(!handshake(c, videoReader, kenc, kmac, true)) { c.stop(); videoError("handshake failed"); vTaskDelay(pdMS_TO_TICKS(2000)); continue; }
    portENTER_CRITICAL(&videoLock);
    video.connected = true; video.error[0] = 0;
    playSentSerial = playWish.want ? playWish.serial - 1 : playWish.serial;   // a wish from before the link: sent now
    cctvSentSerial = cctvWish.ch && cctvStat.state != CCTV_ENDED ? cctvWish.serial - 1 : cctvWish.serial;   // the same
    portEXIT_CRITICAL(&videoLock);
    cctvOpen = false; cctvBadRun = 0;
    videoDecoder.reset();   // a new call: wait for its intra picture
    // Keystream and tags: the session's two keys with their pads hashed once (FastHmac; a 70 KB record is ~2200
    // keystream blocks). Both directions use them (the video task only).
    FastHmac encH, macH;
    encH.begin(kenc); macH.begin(kmac);
    const bool ksOk = encH.ok && macH.ok;
    VideoKeys vk = {&macH, &encH};
    const LancapVideoCrypto crypto = {&vk, videoTagFn, videoKeystreamFn};
    vClient = ksOk ? &c : nullptr; vKs = &encH; vKmac = &macH; vUpSeq = 0; playOpen = false; playPending = 0; thumbModeId = 0;
    // What the pictures and voices on the link are: a call's (after S), a playback's (after R of the recording asked
    // for), a thumbnail's (after R of the T on the link), or nothing wanted (after an R or Z nobody waits for).
    enum { M_NONE, M_LIVE, M_PLAY, M_THUMB } mode = M_NONE;
    uint32_t seq = 0;
    bool ended = false;
    const char* why = "link closed";
    for(;;) {
      uint8_t head[8];
      crumbVideo(5);
      videoPump();
      const uint32_t tWait = micros();
      if(!readExact(c, videoReader, head, 8, VIDEO_SILENT_MS, gen)) {
        why = linkWanted(true) && gen == videoGen ? "silent or closed" : ""; break;
      }
      uint32_t ctLen = 0, s = 0;
      if(!lancapVideoHead(head, ctLen, s)) { why = "bad record length"; break; }
      const size_t n = ctLen;
      if(!readExact(c, videoReader, rec, n + 16, VIDEO_SILENT_MS, gen)) { why = linkWanted(true) && gen == videoGen ? "cut off" : ""; break; }
      if(s != seq + 1) { why = "sequence gap"; break; }
      seq = s;
      crumbVideo(6);
      const uint32_t tCrypto = micros();
      if(!ksOk) { why = "no memory"; break; }
      if(!lancapVideoOpen(rec, n, s, crypto)) { why = "bad tag"; break; }
      const uint32_t tDone = micros();
      portENTER_CRITICAL(&videoLock);
      ++video.records; video.bytes += n;
      video.waitUs = tCrypto - tWait; video.cryptoUs = tDone - tCrypto;
      cryptoUsLeft += tDone - tCrypto; video.cryptoMs += cryptoUsLeft / 1000; cryptoUsLeft %= 1000;
      portEXIT_CRITICAL(&videoLock);
      const char t = char(rec[0]);
      if((t == 'K' || t == 'Y') && otaRecord(t, rec, n)) continue;   // update pieces (7.8)
      if(t == 'S') {   // a call rings (LANcap ends a playback first with Zcall; this is in case it did not)
        if(mode == M_PLAY) soundVoice(false);
        portENTER_CRITICAL(&videoLock);
        if(playStat.state == RECPLAY_ASKING || playStat.state == RECPLAY_PLAYING) {
          playStat.state = RECPLAY_ENDED; snprintf(playStat.end, sizeof(playStat.end), "call"); playWish.want = false;
        }
        portEXIT_CRITICAL(&videoLock);
        mode = M_LIVE; playPending = 0; playOpen = false;
        continue;
      }
      if(t == 'E') {   // a call's pictures are over
        if(videoOn) { ended = true; why = ""; break; }
        if(mode == M_LIVE) mode = M_NONE;
        continue;
      }
      if(videoOn && videoHidden && !clipRecording()) { ended = true; why = ""; break; }   // closed here and the clip is done
      if(t == 'J') {   // J<ch>|<JPEG>: a CCTV picture
        if(n < 4 || rec[2] != '|') continue;
        const int ch = rec[1] - '0';
        portENTER_CRITICAL(&videoLock);
        const bool want = cctvShowing && !videoOn && ch >= 1 && ch == cctvWish.ch && cctvStat.state != CCTV_ENDED;
        portEXIT_CRITICAL(&videoLock);
        if(want) { crumbVideo(11); cctvShow(rec + 3, n - 3, ch); crumbVideo(12); vTaskDelay(1); }
        continue;
      }
      if(t == 'Q') {   // Q<ch>|<why>: LANcap no longer sends that channel ("stop" answers our own C0 or change)
        char q[16]; const size_t k = std::min(n - 1, sizeof(q) - 1); memcpy(q, rec + 1, k); q[k] = 0;
        int ch = -1; char why[10] = "";
        if(sscanf(q, "%d|%9s", &ch, why) < 1) continue;
        portENTER_CRITICAL(&videoLock);
        const bool current = ch == cctvWish.ch;
        if(current && strcmp(why, "stop") && cctvStat.state != CCTV_ENDED) {
          cctvStat.state = CCTV_ENDED; snprintf(cctvStat.end, sizeof(cctvStat.end), "%s", *why ? why : "?");
        }
        portEXIT_CRITICAL(&videoLock);
        if(current && strcmp(why, "stop")) cctvOpen = false;   // no more C for it until the UI asks again
        continue;
      }
      if(t == 'R' && n >= 2 && n < 64) {   // R<id>|<total s>|<station>|<start s>
        char r[64]; memcpy(r, rec + 1, n - 1); r[n - 1] = 0;
        unsigned long id = 0, total = 0, start = 0; char st[16] = "";
        if(sscanf(r, "%lu|%lu|%15[^|]|%lu", &id, &total, st, &start) != 4) { mode = M_NONE; continue; }
        if(thumbAsked && id == thumbAsked) { mode = M_THUMB; thumbModeId = uint32_t(id); videoDecoder.reset(); continue; }
        // Each P is answered by one R (or a refusing Z): only the answer to the last P sent plays.
        if(playPending > 0) --playPending;
        portENTER_CRITICAL(&videoLock);
        const bool mine = playPending == 0 && playWish.want && playWish.id == id;
        if(mine) {
          playStat.id = uint32_t(id); playStat.state = RECPLAY_PLAYING; playStat.totalSec = uint32_t(total);
          playStat.posMs = uint32_t(start) * 1000; playStat.end[0] = 0;
        }
        portEXIT_CRITICAL(&videoLock);
        if(mine) {
          mode = M_PLAY; videoDecoder.reset();
          for(int i = 0; i < 2; ++i) g723_pcm_init(voiceDec[i]);
          soundVoice(true);
        } else { if(mode == M_PLAY) soundVoice(false); mode = M_NONE; }
        continue;
      }
      if(t == 'Z') {   // Z<why>
        char z[9] = ""; memcpy(z, rec + 1, std::min(n - 1, sizeof(z) - 1)); z[std::min(n - 1, sizeof(z) - 1)] = 0;
        const bool oldOnesEnd = !strcmp(z, "stop") || !strcmp(z, "end");   // never the answer to a T or a P
        if(mode == M_THUMB && thumbModeId != thumbAsked) { mode = M_NONE; continue; }   // a late answer to a T given up
        if(thumbAsked && !oldOnesEnd && (mode == M_THUMB || playPending == 0)) {
          thumbFinish(thumbGot && mode == M_THUMB ? 0 : !strcmp(z, "gone") || !strcmp(z, "thumb") ? 1 : 2);
          if(mode == M_THUMB) mode = M_NONE;
          continue;
        }
        if(!oldOnesEnd && playPending > 0) --playPending;   // a P refused (gone, busy, call, err)
        // A "stop" or "end" while a P is still out is the playback before it (a seek ends that one first).
        const bool last = playPending == 0 && (!oldOnesEnd || mode == M_PLAY);
        if(last) {
          portENTER_CRITICAL(&videoLock);
          if(playStat.state == RECPLAY_ASKING || playStat.state == RECPLAY_PLAYING) {
            playStat.state = RECPLAY_ENDED; snprintf(playStat.end, sizeof(playStat.end), "%s", z);
            playWish.want = false;
          }
          portEXIT_CRITICAL(&videoLock);
          playOpen = false;
        }
        if(mode == M_PLAY) { soundVoice(false); mode = M_NONE; }
        continue;
      }
      if(t == 'A' || t == 'B') {
        if(mode == M_PLAY && n > 1) playVoice(t == 'B', rec + 1, n - 1);
        else if(t == 'A' && videoOn && mode != M_THUMB && n > 1) clipVoice(rec + 1, n - 1);   // the call's caller
        continue;
      }
      if(t != 'F' || n < 7) continue;    // K
      const bool play = mode == M_PLAY, thumb = mode == M_THUMB && thumbModeId == thumbAsked;
      if(mode == M_THUMB && !thumb) continue;   // the picture of a T given up
      if(!play && !thumb && !videoOn) continue;   // a call this panel does not show yet (videoStart reconnects)
      if(thumb && thumbGot) continue;
      const uint32_t t0 = micros();
      crumbVideo(7);
      const H263Result r = videoDecoder.decode(rec + 6, n - 6);
      crumbVideo(8);
      const bool ok = r == H263_OK || r == H263_DAMAGED;
      if(ok && thumb) thumbGot = makeThumb();
      else if(ok && play) {
        videoPublish(gen, true);
        const uint32_t ts = uint32_t(rec[2]) << 24 | uint32_t(rec[3]) << 16 | uint32_t(rec[4]) << 8 | rec[5];   // 90 kHz from the start
        portENTER_CRITICAL(&videoLock);
        if(playStat.state == RECPLAY_PLAYING) playStat.posMs = ts / 90;
        portEXIT_CRITICAL(&videoLock);
      } else if(ok) { if(!videoHidden) videoPublish(gen, false); clipPicture(videoDecoder); }
      crumbVideo(9);
      const uint32_t us = micros() - t0;
      portENTER_CRITICAL(&videoLock);
      if(ok) { ++video.pictures; video.decodeUs = us; if(us > video.decodeMaxUs) video.decodeMaxUs = us; }
      pictureUsLeft += us; video.pictureMs += pictureUsLeft / 1000; pictureUsLeft %= 1000;
      if(r == H263_DAMAGED) ++video.damaged;
      if(r == H263_NEED_INTRA) ++video.waitedIntra;
      if(r == H263_UNSUPPORTED) snprintf(video.error, sizeof(video.error), "unsupported %s", videoDecoder.unsupportedWhat());
      else if(r == H263_BAD) snprintf(video.error, sizeof(video.error), "bad picture");
      portEXIT_CRITICAL(&videoLock);
      vTaskDelay(1);   // let the other core-0 tasks run between pictures
    }
    crumbVideo(10);
    vClient = nullptr; vKs = nullptr; vKmac = nullptr;
    otaLinkLost();
    if(mode == M_PLAY) soundVoice(false);
    if(thumbAsked) thumbFinish(2);
    portENTER_CRITICAL(&videoLock);
    if(playStat.state == RECPLAY_ASKING || playStat.state == RECPLAY_PLAYING) {   // the link dropped under it
      playStat.state = RECPLAY_ENDED; snprintf(playStat.end, sizeof(playStat.end), "link");
    }
    playWish.want = false;
    portEXIT_CRITICAL(&videoLock);
    playOpen = false; cctvOpen = false;   // a CCTV view still wanted is asked again on the next link
    clipSessionEnd();          // the clip (if any) ends with the session
    encH.end(); macH.end();   // also wipes the keyed states
    c.stop();
    memset(kenc, 0, sizeof(kenc)); memset(kmac, 0, sizeof(kmac));
    portENTER_CRITICAL(&videoLock);
    video.connected = false;
    if(*why) snprintf(video.error, sizeof(video.error), "%s", why);
    const bool current = gen == videoGen;
    if(ended && current) videoOn = false;             // this call has no more pictures (a newer call's flag stays)
    portEXIT_CRITICAL(&videoLock);
    if(!ended && videoOn && current) vTaskDelay(pdMS_TO_TICKS(1000));   // dropped mid-call: try again
  }
}
}  // namespace

void crumbUi(uint8_t stage) { crumbUiStage = stage; }
void crumbsBefore(uint32_t& v, uint32_t& u) {
  static bool read = false; static uint32_t pv = 0, pu = 0;
  if(!read) {
    read = true;
    if(crumbMagic == CRUMB_MAGIC) { pv = crumbVideoStage; pu = crumbUiStage; }
    crumbMagic = CRUMB_MAGIC; crumbVideoStage = crumbUiStage = 0;
  }
  v = pv; u = pu;
}

void videoStart() {
  portENTER_CRITICAL(&videoLock);
  ++videoGen; videoOn = true; videoHidden = false; video.on = true; videoShown = -1; playShowing = false;
  video.pictures = video.damaged = video.waitedIntra = video.records = video.bytes = 0;
  video.decodeUs = video.decodeMaxUs = video.waitUs = video.cryptoUs = 0; video.error[0] = 0;
  portEXIT_CRITICAL(&videoLock);
  if(videoTaskHandle) xTaskNotifyGive(videoTaskHandle);
}
void videoStop() {
  portENTER_CRITICAL(&videoLock);
  // A clip still recording keeps the link (pictures no longer shown) until it reaches CLIP_MS or LANcap ends the call.
  if(clipRecording() && videoOn) videoHidden = true;
  else { ++videoGen; videoOn = false; }
  video.on = false; videoShown = -1;
  portEXIT_CRITICAL(&videoLock);
}
uint32_t videoSeq() {
  portENTER_CRITICAL(&videoLock);
  const uint32_t s = videoShown >= 0 ? videoPictureSeq : 0;
  portEXIT_CRITICAL(&videoLock);
  return s;
}
const uint16_t* videoAcquire(int& w, int& h) {
  portENTER_CRITICAL(&videoLock);
  const int i = videoShown;
  if(i >= 0) { videoHeld = i; w = videoW; h = videoH; }
  portEXIT_CRITICAL(&videoLock);
  return i >= 0 ? videoPixels[i] : nullptr;
}
void videoRelease() {
  portENTER_CRITICAL(&videoLock);
  videoHeld = -1;
  portEXIT_CRITICAL(&videoLock);
}
void recPlayStart(uint32_t id, uint32_t startSec) {
  portENTER_CRITICAL(&videoLock);
  if(!videoOn) {
    playWish.id = id; playWish.startSec = startSec; playWish.want = true; ++playWish.serial;
    if(playStat.id != id) { videoShown = -1; playStat.totalSec = 0; }   // another recording: no old picture
    playStat.id = id; playStat.state = RECPLAY_ASKING; playStat.end[0] = 0; playStat.posMs = startSec * 1000;
    playShowing = true; playAskedMs = millis();
  } else {   // a call's pictures are on the link: no playback now
    playStat.id = id; playStat.state = RECPLAY_ENDED; snprintf(playStat.end, sizeof(playStat.end), "call");
  }
  portEXIT_CRITICAL(&videoLock);
  linkLingerUntil = (millis() + 20000) | 1;
  if(videoTaskHandle) xTaskNotifyGive(videoTaskHandle);
}
void recPlayStop(bool keepPicture) {
  portENTER_CRITICAL(&videoLock);
  if(playWish.want) { playWish.want = false; ++playWish.serial; }
  if(playStat.state == RECPLAY_ASKING || playStat.state == RECPLAY_PLAYING) {
    playStat.state = RECPLAY_ENDED; snprintf(playStat.end, sizeof(playStat.end), "stop");
  }
  if(!keepPicture) {
    // the playback's picture goes, also the one a pause kept (playShowing is already false then)
    if((playShowing || playStat.id) && !videoOn) videoShown = -1;
    playStat = RecPlayStatus{};
  }
  playShowing = false;   // pictures still on the way are not shown (a pause keeps the last one)
  portEXIT_CRITICAL(&videoLock);
  linkLingerUntil = (millis() + 20000) | 1;
}
RecPlayStatus recPlayStatus() {
  portENTER_CRITICAL(&videoLock);
  const RecPlayStatus s = playStat;
  portEXIT_CRITICAL(&videoLock);
  return s;
}
bool recThumbAsk(uint32_t id) {
  if(!id) return false;
  bool have = false, added = false;
  portENTER_CRITICAL(&videoLock);
  have = thumbAsked == id || thumbDoneId == id;
  for(int i = 0; i < thumbCount && !have; ++i) have = thumbQueue[i] == id;
  if(!have && thumbCount < THUMB_QUEUE) { thumbQueue[thumbCount++] = id; added = true; }
  portEXIT_CRITICAL(&videoLock);
  if(added) { linkLingerUntil = (millis() + 20000) | 1; if(videoTaskHandle) xTaskNotifyGive(videoTaskHandle); }
  return have || added;
}
uint32_t recThumbTake(uint16_t* out, uint8_t& how) {
  portENTER_CRITICAL(&videoLock);
  const uint32_t id = thumbDoneId; how = thumbDoneHow;
  portEXIT_CRITICAL(&videoLock);
  if(!id) return 0;
  if(how == 0) { if(thumbPixels) memcpy(out, thumbPixels, size_t(REC_THUMB_W) * REC_THUMB_H * 2); else how = 2; }
  portENTER_CRITICAL(&videoLock);
  thumbDoneId = 0;   // the next T may go (it writes thumbPixels only after this)
  portEXIT_CRITICAL(&videoLock);
  return id;
}
void recThumbForget() {
  portENTER_CRITICAL(&videoLock);
  thumbCount = 0;
  portEXIT_CRITICAL(&videoLock);
}
VideoStatus videoStatus() {
  portENTER_CRITICAL(&videoLock);
  VideoStatus copy = video;
  copy.on = videoOn;
  portEXIT_CRITICAL(&videoLock);
  return copy;
}
void cctvView(int ch) {
  if(ch < 0 || ch > CCTV_CHANNELS) return;
  portENTER_CRITICAL(&videoLock);
  if(ch) {
    if(ch != cctvWish.ch || cctvStat.state == CCTV_ENDED || cctvStat.state == CCTV_IDLE) {
      // another camera, or the CCTV just opened: not the old picture (a paused playback's stays in videoShown)
      if((ch != cctvWish.ch || !cctvShowing) && !videoOn) videoShown = -1;
      cctvWish.ch = uint8_t(ch); ++cctvWish.serial;
      cctvStat.ch = uint8_t(ch); cctvStat.state = CCTV_ASKING; cctvStat.end[0] = 0;
      cctvStat.askedAt = millis(); cctvStat.lastAt = 0;
    }
    cctvShowing = true;
  } else {
    if(cctvWish.ch) { cctvWish.ch = 0; ++cctvWish.serial; }
    if(cctvShowing && !videoOn) videoShown = -1;
    cctvShowing = false;
    cctvStat.ch = 0; cctvStat.state = CCTV_IDLE; cctvStat.end[0] = 0;
  }
  portEXIT_CRITICAL(&videoLock);
  linkLingerUntil = (millis() + 20000) | 1;   // a C0 still goes out; a quick reopen finds the link up
  if(videoTaskHandle) xTaskNotifyGive(videoTaskHandle);
}
void videoCutTest() { videoCutWanted = true; }
CctvStatus cctvStatus() {
  portENTER_CRITICAL(&videoLock);
  const CctvStatus s = cctvStat;
  portEXIT_CRITICAL(&videoLock);
  return s;
}
bool cctvTestJpeg(const uint8_t* jpeg, size_t n) {
  if(!videoTaskHandle || !jpeg || n < 4 || n > VIDEO_RECORD_MAX || cctvTestLen) return false;
  if(!cctvTestBuf) cctvTestBuf = static_cast<uint8_t*>(psramAlloc(VIDEO_RECORD_MAX));
  if(!cctvTestBuf) return false;
  memcpy(cctvTestBuf, jpeg, n);
  portENTER_CRITICAL(&videoLock);
  if(videoOn) { portEXIT_CRITICAL(&videoLock); return false; }   // never over a call's pictures
  videoShown = -1;   // not a playback's last picture while the test picture is decoded
  cctvShowing = true; cctvStat.state = CCTV_ASKING; cctvStat.askedAt = millis(); cctvStat.lastAt = 0;
  portEXIT_CRITICAL(&videoLock);
  cctvTestLen = n;
  xTaskNotifyGive(videoTaskHandle);
  return true;
}

void lancapBegin(uint16_t port, const char* keyHex) {
  if(!keyHex || strlen(keyHex) != 64 || port == 0 || lancapQueue) return;
  if(!fromHex(keyHex, 64, lancapKey)) return;
  beaconPort = port;
  lancapProtoInit(hmac256);
  QueueHandle_t events = xQueueCreate(32, sizeof(LancapLine)), commands = xQueueCreate(2, LANCAP_LINE);
  if(!events || !commands) {   // out of memory: stay off, keep nothing half made
    if(events) vQueueDelete(events);
    if(commands) vQueueDelete(commands);
    return;
  }
  lancapQueue = events; lancapCmdQueue = commands;
  lancap.enabled = true;
  xTaskCreatePinnedToCore(lancapTask, "lancap", 6144, nullptr, 1, nullptr, 0);   // core 0, with the network
  // Video: idle until a lobby call rings; its memory (about 2 MB PSRAM) is taken on the first call.
  xTaskCreatePinnedToCore(videoTask, "video", 8192, nullptr, 1, &videoTaskHandle, 0);
}
bool lancapPop(char* line, size_t n) {
  LancapLine item;
  if(!lancapQueue || n == 0 || xQueueReceive(lancapQueue, &item, 0) != pdTRUE) return false;
  snprintf(line, n, "%s", item.text);
  return true;
}
void lancapRedial() { lancapRedialFlag = true; }
// Commands for LANcap from the UI. Bus commands (RS|) go only through the builders (rsCommandStep -> lancapSendAny).
bool lancapSend(const char* text) {
  if(text && !strncmp(text, "RS|", 3)) return false;
  return lancapSendAny(text);
}
static bool lancapSendAny(const char* text) {
  if(!lancapCmdQueue || !text || !*text || strlen(text) >= size_t(LANCAP_LINE)) return false;
  portENTER_CRITICAL(&lock);
  const bool live = lancap.connected;
  portEXIT_CRITICAL(&lock);
  if(!live) return false;
  char item[LANCAP_LINE] = {};
  snprintf(item, sizeof(item), "%s", text);
  return xQueueSend(lancapCmdQueue, item, 0) == pdTRUE;
}
LancapStatus lancapStatus() {
  portENTER_CRITICAL(&lock);
  const LancapStatus copy = lancap;
  portEXIT_CRITICAL(&lock);
  return copy;
}

void wallpadBegin(const char* host, uint16_t port, const char* ssid, const char* password) {
  targetHost = host;
  targetPort = port;
  // A profile saved on the settings screen comes before the build's (local_config.h).
  bool fromSettings = false;
  {
    Preferences p;
    if(p.begin("wifi", true)) {
      const String s = p.getString("ssid", ""), w = p.getString("pass", "");
      if(s.length() && s.length() <= 32 && w.length() <= 64) {
        snprintf(wifiSsid, sizeof(wifiSsid), "%s", s.c_str()); snprintf(wifiPassword, sizeof(wifiPassword), "%s", w.c_str());
        fromSettings = true;
      }
      p.end();
    }
  }
  if(!fromSettings && ssid && strlen(ssid) <= 32 && (!password || strlen(password) <= 64)) {
    snprintf(wifiSsid, sizeof(wifiSsid), "%s", ssid); snprintf(wifiPassword, sizeof(wifiPassword), "%s", password ? password : "");
  }
  useWifi = *wifiSsid != 0;
  wifiShared.wifi = useWifi; wifiShared.fromSettings = fromSettings;
  memcpy(wifiShared.ssid, wifiSsid, sizeof(wifiShared.ssid));
  shared.entrance.gasClosed = shared.entrance.away = shared.entrance.lightsAllOff = -1;  // unknown until announced
  if(!host || !*host) setState(WALLPAD_NOT_CONFIGURED, 0);   // no EW11: the bus can still come through LANcap
  if(useWifi) {
    // WiFi runs on the ESP32-C6 coprocessor (ESP-Hosted).
    WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t) { wifiGotIpAt = millis() | 1; ownDisconnect = false; }, ARDUINO_EVENT_WIFI_STA_GOT_IP);
    WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
      const uint8_t reason = info.wifi_sta_disconnected.reason;
      if(reason == REASON_ASSOC_LEAVE && ownDisconnect) { ownDisconnect = false; return; }
      wifiReason = reason;
    }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    startWifi();
    // The first begin() is usually lost while the ESP-Hosted link to the C6 is still
    // starting (seen on this board: the retry connected). Retry it after ~6 s.
    wifiStartedAt = millis() - (WIFI_RETRY_MS - 6000);
    setState(WALLPAD_NO_WIFI, 0);
  } else {
    if(!ETH.begin(ETH_PHY_IP101, PHY_ADDR, PHY_MDC, PHY_MDIO, PHY_RESET, EMAC_CLK_EXT_IN)) {
      setState(WALLPAD_NO_ETHERNET, 0);
      return;
    }
    setState(WALLPAD_NO_CABLE, 0);
  }
  xTaskCreatePinnedToCore(linkTask, "wallpad", 6144, nullptr, 4, nullptr, 0);   // core 0, next to the network stack
}

// ---- Wi-Fi settings screen API (UI side; the link task does the work) ----
WifiSetup wifiSetup() {
  portENTER_CRITICAL(&lock);
  WifiSetup s = wifiShared;
  portEXIT_CRITICAL(&lock);
  s.connected = useWifi && WiFi.status() == WL_CONNECTED;
  return s;
}

void wifiScan() {
  if(!useWifi) return;
  portENTER_CRITICAL(&lock);
  if(!wifiShared.scanning && wifiShared.change != WIFI_CHANGE_TRYING) { wifiScanWanted = true; wifiShared.scanning = true; }
  portEXIT_CRITICAL(&lock);
}

bool wifiUse(const char* ssid, const char* password) {
  if(!useWifi || !ssid || !password) return false;   // a wired panel keeps its cable
  const size_t n = strlen(ssid), p = strlen(password);
  if(n < 1 || n > 32) return false;
  if(p == 64) { for(size_t i = 0; i < p; ++i) if(!isxdigit((unsigned char)password[i])) return false; }
  else if(p && (p < 8 || p > 63)) return false;
  for(size_t i = 0; i < p; ++i) if(password[i] < 0x20 || password[i] > 0x7E) return false;
  portENTER_CRITICAL(&lock);
  const bool busy = wifiShared.change == WIFI_CHANGE_TRYING;
  if(!busy) {
    memcpy(wifiReqSsid, ssid, n + 1); memcpy(wifiReqPassword, password, p + 1);
    wifiRequest = true;
    wifiShared.change = WIFI_CHANGE_TRYING; wifiShared.reason = 0;
    memcpy(wifiShared.changeSsid, ssid, n + 1);
  }
  portEXIT_CRITICAL(&lock);
  return !busy;
}

bool wifiForget() {
  portENTER_CRITICAL(&lock);
  const bool busy = wifiShared.change == WIFI_CHANGE_TRYING;   // the trial may still save its profile: refuse
  portEXIT_CRITICAL(&lock);
  if(busy) return false;
  wifiStore("", "");
  portENTER_CRITICAL(&lock);
  wifiShared.change = WIFI_CHANGE_RESTART; wifiShared.fromSettings = false;
  portEXIT_CRITICAL(&lock);
  return true;
}

void wallpadDiagnose(Print& out, const char* targetSsid, bool scan) {
  const WallpadSnapshot s = wallpadSnapshot();
  out.printf("NET|mode|%s\n", useWifi ? "wifi" : "ethernet");
  const WifiSetup ws = wifiSetup();   // the SSID itself is never printed
  if(useWifi) out.printf("NET|wifi|profile|%s|change|%u|reason|%u\n", ws.fromSettings ? "settings" : "build",
                         unsigned(ws.change), unsigned(ws.reason));
  const LancapStatus lc = lancapStatus();
  out.printf("NET|lancap|enabled|%d|beacon|%u|connected|%d|peer|%s|lines|%lu|rejected|%lu|ago_ms|%lu\n",
             lc.enabled, beaconPort, lc.connected, IPAddress(lc.peer).toString().c_str(), (unsigned long)lc.lines,
             (unsigned long)lc.rejected, lc.lastAt ? (unsigned long)(millis() - lc.lastAt) : 0UL);
  out.printf("NET|lancap_rej|last|%s|ago_ms|%lu\n", lc.rej[0] ? lc.rej : "-",
             lc.rejAt ? (unsigned long)(millis() - lc.rejAt) : 0UL);
  out.printf("NET|state|%d|packets|%lu|bad|%lu\n", s.state, (unsigned long)s.packets, (unsigned long)s.badBytes);
  {   // the bus through LANcap: mode (CAPS has rs), its state (0 off 1 down 2 quiet 3 up), tx allowed, last failure
    char why[sizeof(rsWhy)];
    portENTER_CRITICAL(&lock); memcpy(why, rsWhy, sizeof(why)); portEXIT_CRITICAL(&lock);
    const uint32_t seen = rsSeenAt, nowMs = millis();   // seen first: a newer value must not come after the clock
    out.printf("NET|rs|mode|%d|state|%u|tx|%d|ago_ms|%lu|last_fail|%s\n", rsMode, unsigned(rsState), rsTx,
               seen ? (unsigned long)(nowMs - seen) : 0UL, *why ? why : "-");
  }
  if(!useWifi) {
    out.printf("NET|eth|link|%d|ip|%s\n", ETH.linkUp(), ETH.localIP().toString().c_str());
    out.println("NET|done");
    return;
  }
  out.printf("NET|wifi|status|%d|ip|%s|rssi|%d\n", int(WiFi.status()), WiFi.localIP().toString().c_str(), int(s.rssi));
  // Reason codes (esp_wifi_types.h): 15 4-way handshake timeout / 204 handshake timeout
  // usually mean a wrong password; 2 auth expired; 201 no AP found; 202 auth fail;
  // 203 association fail; 205 connection fail.
  out.printf("NET|wifi|attempts|%lu|last_disconnect_reason|%u\n", (unsigned long)wifiAttempts, unsigned(wifiReason));
  {
    // What the WiFi coprocessor reports (asked over ESP-Hosted): power save 0 none / 1 min modem / 2 max modem,
    // the PHY of the association (b/g/n/ax bits), and its firmware version (0 = could not ask).
    wifi_ps_type_t ps = WIFI_PS_NONE;
    const int psOk = esp_wifi_get_ps(&ps) == ESP_OK;
    wifi_ap_record_t ap = {};
    const int apOk = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    esp_hosted_coprocessor_fwver_t fw = {};
    esp_hosted_get_coprocessor_fwversion(&fw);
    out.printf("NET|wifi|ps|%d|phy|%s%s%s%s|channel|%d|cp_fw|%lu.%lu.%lu\n", psOk ? int(ps) : -1,
               apOk && ap.phy_11b ? "b" : "", apOk && ap.phy_11g ? "g" : "", apOk && ap.phy_11n ? "n" : "",
               apOk && ap.phy_11ax ? "ax" : "", apOk ? int(ap.primary) : 0,
               (unsigned long)fw.major1, (unsigned long)fw.minor1, (unsigned long)fw.patch1);
  }
  if(scan) {
    // The link task scans (the settings screen's scan: one scan at a time, the results buffer is shared); wait for
    // it here, a few seconds. Up to WIFI_SCAN_MAX networks, strongest first; the names are not printed.
    (void)targetSsid;
    if(ws.change == WIFI_CHANGE_TRYING) { out.println("NET|scan|busy|a_change_is_being_tried"); out.println("NET|done"); return; }
    const uint32_t before = ws.scanSeq, start = millis();
    wifiScan();
    WifiSetup r = wifiSetup();
    while(r.scanSeq == before && millis() - start < 15000) { delay(100); r = wifiSetup(); }
    if(r.scanSeq == before) out.println("NET|scan|failed");
    else {
      out.printf("NET|scan|found|%d\n", r.count);
      for(int i = 0; i < r.count; ++i)
        if(!strcmp(r.nets[i].ssid, r.ssid)) out.printf("NET|scan|target|rssi|%d|open|%d\n", int(r.nets[i].rssi), r.nets[i].open);
    }
  }
  out.println("NET|done");
}

namespace {
// Pacing record of a device (call with the lock held). Reuses the least recently used slot.
Pace& paceLocked(CommandKind kind, uint8_t target) {
  Pace* oldest = &paces[0];
  for(Pace& p : paces) {
    if(p.kind == kind && p.target == target) return p;
    if(p.kind == CMD_NONE || (oldest->kind != CMD_NONE && int32_t(p.lastAt - oldest->lastAt) < 0)) oldest = &p;
  }
  *oldest = {kind, target, 0, 0, 0};
  return *oldest;
}
bool paceAllowsLocked(CommandKind kind, uint8_t target, uint32_t now) {
  const Pace& p = paceLocked(kind, target);
  if(p.count == 0) return true;
  if(now - p.lastAt < CMD_SPACING_MS) return false;
  return now - p.windowAt >= CMD_WINDOW_MS || p.count < CMD_PER_WINDOW;
}
void dropQueuedLocked(int i) {
  for(int j = i; j + 1 < shared.queued; ++j) { shared.queue[j] = shared.queue[j+1]; queuedPackets[j] = queuedPackets[j+1]; }
  --shared.queued;
}
// Make queue entry i the running command (lock held, sender free).
void beginLocked(int i, uint32_t now) {
  const QueuedCommand q = shared.queue[i];
  const QueuedPacket& k = queuedPackets[i];
  memcpy(cmdPacket, k.bytes, k.length);
  cmdLength = k.length;
  expectReply1 = k.reply1; expectReply2 = k.reply2; expectGroup = k.group;
  shared.command = {CMD_SENDING, q.kind, q.target, 0, now, q.value};
  cmdRequested = true;
  Pace& p = paceLocked(q.kind, q.target);
  if(p.count == 0 || now - p.windowAt >= CMD_WINDOW_MS) { p.windowAt = now; p.count = 0; }
  ++p.count; p.lastAt = now;
  dropQueuedLocked(i);
}
// Start the oldest queued command its device's pacing allows (lock held, sender free).
void startQueuedLocked() {
  const uint32_t now = millis();
  for(int i = 0; i < shared.queued; ++i)
    if(paceAllowsLocked(shared.queue[i].kind, shared.queue[i].target, now)) { beginLocked(i, now); return; }
}
}  // namespace

// Queue one command packet (checksum appended). Only the builders below call this.
bool startCommand(CommandKind kind, uint8_t target, uint8_t value, std::initializer_list<uint8_t> body,
                  uint8_t reply1, uint8_t reply2, uint8_t group) {
  if(body.size() + 1 > sizeof(QueuedPacket::bytes)) return false;
  QueuedPacket k = {};
  uint8_t x = 0;
  for(uint8_t b : body) { k.bytes[k.length++] = b; x ^= b; }
  k.bytes[k.length++] = x & 0x7F;
  k.reply1 = reply1; k.reply2 = reply2; k.group = group;
  bool ok = false;
  portENTER_CRITICAL(&lock);
  if(shared.state == WALLPAD_CONNECTED) {
    int slot = -1;
    for(int i = 0; i < shared.queued; ++i)
      if(shared.queue[i].kind == kind && shared.queue[i].target == target) slot = i;
    const CommandStatus& c = shared.command;
    if(c.state == CMD_SENDING && c.kind == kind && c.target == target && c.value == value) {
      if(slot >= 0) dropQueuedLocked(slot);   // back to the value being sent: the queued change is cancelled
      ok = true;
    } else {
      if(slot < 0 && shared.queued < COMMAND_QUEUE) slot = shared.queued++;
      if(slot >= 0) {
        shared.queue[slot] = {kind, target, value};
        queuedPackets[slot] = k;
        if(c.state != CMD_SENDING) startQueuedLocked();   // sender free: send now if pacing allows
        ok = true;
      }
    }
  }
  portEXIT_CRITICAL(&lock);
  return ok;
}

bool wallpadCloseGas() {
  return startCommand(CMD_GAS_CLOSE, 0, 1, {0xAB, 0x78, 0x00}, 0x78, 0x78, 0xFF);
}
bool wallpadHeatingPower(uint8_t group, bool on) {
  if(group < 1 || group > HEAT_ZONES) return false;
  return startCommand(CMD_HEAT_POWER, group, uint8_t(on), {0xAE, 0x7D, group, uint8_t(on), 0, 0, 0}, 0x7D, 0x7D, group);
}
bool wallpadHeatingSet(uint8_t group, uint8_t celsius) {
  if(group < 1 || group > HEAT_ZONES || celsius < 10 || celsius > 30) return false;
  return startCommand(CMD_HEAT_SET, group, celsius, {0xAE, 0x7F, group, celsius, 0, 0, 0}, 0x7F, 0x7F, group);
}
bool wallpadLight(uint8_t group, bool on) {
  if(group > LIGHT_GROUPS || (group == 0 && on)) return false;
  return startCommand(CMD_LIGHT, group, uint8_t(on), {0xAC, 0x7A, group, uint8_t(on)}, 0x79, 0x7A, group);
}
bool wallpadOutletPower(uint8_t outlet, bool on) {
  if(outlet < 1 || outlet > OUTLETS) return false;
  return startCommand(CMD_OUTLET, outlet, uint8_t(on), {0xC6, 0x6E, outlet, uint8_t(on), 0, 0, 0, 0, 0}, 0x6E, 0x6E, outlet);
}
bool wallpadVent(uint8_t code) {
  if(code < 1 || code > 6) return false;
  return startCommand(CMD_VENT, 0, code, {0xC2, 0x4F, code, 0, 0}, 0x4F, 0x4F, 0xFF);
}

WallpadSnapshot wallpadSnapshot() {
  portENTER_CRITICAL(&lock);
  WallpadSnapshot copy = shared;
  portEXIT_CRITICAL(&lock);
  return copy;
}
