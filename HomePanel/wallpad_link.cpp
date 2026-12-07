#include "wallpad_link.h"
#include <Arduino.h>
#include <ETH.h>
#include <WiFi.h>
#include <NetworkClient.h>
#include <initializer_list>
#include <NetworkUdp.h>
#include <esp_random.h>
#include <mbedtls/md.h>
#include <freertos/queue.h>

// Samsung SDS wallpad packets (as observed on this home's bus, 9600 8E1):
//   a packet starts with a byte >= 0x80; the last byte is the XOR of the
//   preceding bytes with bit 7 cleared.
//   heating status reply: B0 7C <group> <on 0/1> <set C> <current C> FF <chk>
// The socket is only written by the command sender: the device commands built by
// the wallpad*() functions below, one at a time, on explicit request.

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
const char* wifiSsid = nullptr;
const char* wifiPassword = nullptr;
volatile uint8_t wifiReason = 0;     // last disconnect reason reported by the AP / driver
volatile bool ownDisconnect = false;
volatile uint32_t wifiAttempts = 0;
uint32_t wifiStartedAt = 0;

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

void startWifi() {
  ownDisconnect = true;  // the reason-8 event this causes is not the failure we want to see
  WiFi.disconnect();
  WiFi.begin(wifiSsid, wifiPassword);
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

void linkTask(void*) {
  NetworkClient client;
  uint32_t lastByte = 0;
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
    if(!linkUp()) {
      failPending();
      client.stop();
      publish(useWifi ? WALLPAD_NO_WIFI : WALLPAD_NO_CABLE, 0);
      // A single WiFi.begin() at boot can be lost (coprocessor link still starting,
      // AP busy). Retry periodically until associated.
      if(useWifi && millis() - wifiStartedAt > WIFI_RETRY_MS) startWifi();
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    const IPAddress ip = localIp();
    if(ip == IPAddress(0,0,0,0)) { failPending(); client.stop(); publish(WALLPAD_NO_IP, 0); vTaskDelay(pdMS_TO_TICKS(500)); continue; }
    updateRssi();
    if(client.connected() && millis() - lastByte > SILENT_RECONNECT_MS) client.stop();  // EW11 gone
    if(!client.connected()) {
      publish(WALLPAD_CONNECTING, uint32_t(ip));
      client.stop();
      len = 0;
      if(!client.connect(targetHost, targetPort, 3000)) { failPending(); vTaskDelay(pdMS_TO_TICKS(3000)); continue; }
      client.setNoDelay(true);
      sendSlot = false; justSent = false; queryHead = 0;   // nothing from before the reconnect counts
      lastByte = millis();
    }
    publish(WALLPAD_CONNECTED, uint32_t(ip));
    if(!cmdRequested && shared.queued) {
      portENTER_CRITICAL(&lock);
      startQueuedLocked();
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
//   SET|key|value (a shared setting; LANcap also sends SET lines, applied by app.cpp).
//   A command is sent only on a live, authenticated link and dropped at once if the link breaks: never later.
namespace {
constexpr int LANCAP_LINE = 64;               // plaintext event line, NUL included (<= 63 bytes)
constexpr int LANCAP_FRAME = 192;             // framed line, NUL included (<= 191 bytes; a 63-byte line frames to 172)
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

bool lancapEvent(const char* s) {
  return !strcmp(s, "PING") || !strcmp(s, "ELEVERR") || !strcmp(s, "OFFICEERR") ||
         !strncmp(s, "ELEV|", 5) || !strncmp(s, "RING|", 5) || !strncmp(s, "OFFICE|", 7) ||
         !strncmp(s, "WALLPAD|", 8) || !strncmp(s, "SET|", 4) ||
         !strncmp(s, "WIFI|", 5) ||                               // WIFI|<dBm>: LANcap's own Wi-Fi signal
         !strncmp(s, "DOOR|", 5) || !strncmp(s, "CAR|", 4);       // lobby door calls, car alerts
}
void lancapSet(bool connected, uint32_t peer) {
  portENTER_CRITICAL(&lock);
  lancap.connected = connected; lancap.peer = peer;
  portEXIT_CRITICAL(&lock);
}
void lancapCount(bool accepted) {
  portENTER_CRITICAL(&lock);
  if(accepted) { ++lancap.lines; lancap.lastAt = millis(); } else ++lancap.rejected;
  portEXIT_CRITICAL(&lock);
}

void hmac256(const uint8_t* key, size_t keyLen, const uint8_t* data, size_t n, uint8_t out[32]) {
  mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, keyLen, data, n, out);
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
void toHex(const uint8_t* b, size_t n, char* out) {
  static const char digits[] = "0123456789abcdef";
  for(size_t i = 0; i < n; ++i) { out[2*i] = digits[b[i] >> 4]; out[2*i+1] = digits[b[i] & 15]; }
  out[2*n] = 0;
}
bool sameBytes(const uint8_t* a, const uint8_t* b, size_t n) {   // constant time
  uint8_t d = 0;
  for(size_t i = 0; i < n; ++i) d |= a[i] ^ b[i];
  return d == 0;
}
void putBE(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

// One pad -> LANcap command frame (see the protocol comment). false: not sent.
bool sendCommand(LancapTx& t, const char* text) {
  const size_t n = strlen(text);
  if(n == 0 || n >= size_t(LANCAP_LINE)) return false;
  const uint32_t seq = ++t.seq;
  uint8_t ct[LANCAP_LINE], msg[8 + LANCAP_LINE], mac[32];
  for(size_t b = 0; b * 32 < n; ++b) {
    uint8_t in[9], ks[32];
    in[0] = 'P'; putBE(in + 1, seq); putBE(in + 5, uint32_t(b));
    hmac256(t.kenc, 32, in, 9, ks);
    for(size_t i = b * 32; i < n && i < b * 32 + 32; ++i) ct[i] = uint8_t(text[i]) ^ ks[i - b * 32];
  }
  memcpy(msg, "P2L|", 4); putBE(msg + 4, seq); memcpy(msg + 8, ct, n);
  hmac256(t.kmac, 32, msg, 8 + n, mac);
  char hexCt[2 * LANCAP_LINE + 1], hexTag[33], out[2 * LANCAP_LINE + 64];
  toHex(ct, n, hexCt); toHex(mac, 16, hexTag);
  const int len = snprintf(out, sizeof(out), "C|%lu|%s|%s\n", (unsigned long)seq, hexCt, hexTag);
  return t.c->write(reinterpret_cast<const uint8_t*>(out), len) == size_t(len);
}
// Called while waiting for LANcap's lines: send a queued command, if any.
void lancapPump() {
  char cmd[LANCAP_LINE];
  if(!lancapTx || !lancapCmdQueue || xQueueReceive(lancapCmdQueue, cmd, 0) != pdTRUE) return;
  sendCommand(*lancapTx, cmd);
}

// One line (without \r\n) within timeoutMs. false: timeout, closed, or longer than cap-1.
bool readLine(NetworkClient& c, char* buf, int cap, uint32_t timeoutMs) {
  int len = 0;
  const uint32_t start = millis();
  while(millis() - start < timeoutMs) {
    const int ch = c.read();
    if(ch < 0) {
      if(!c.connected()) return false;
      lancapPump();
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }
    if(ch == '\r') continue;
    if(ch == '\n') { buf[len] = 0; return true; }
    if(len >= cap - 1) return false;
    buf[len++] = char(ch);
  }
  return false;
}

// HELLO -> AUTH -> OK. On success the session keys are in kenc/kmac.
bool handshake(NetworkClient& c, uint8_t kenc[32], uint8_t kmac[32]) {
  char line[LANCAP_FRAME];
  if(!readLine(c, line, sizeof(line), LANCAP_STEP_MS)) return false;
  if(strncmp(line, "HELLO|LANcap|", 13) || strlen(line + 13) != 16) return false;
  uint8_t nl[8], np[8], msg[4 + 16], mac[32];
  if(!fromHex(line + 13, 16, nl)) return false;
  esp_fill_random(np, sizeof(np));
  memcpy(msg, "P|", 2); memcpy(msg + 2, nl, 8); memcpy(msg + 10, np, 8);
  hmac256(lancapKey, 32, msg, 18, mac);
  char hexNp[17], hexMac[33], out[64];
  toHex(np, 8, hexNp); toHex(mac, 16, hexMac);
  const int n = snprintf(out, sizeof(out), "AUTH|%s|%s\n", hexNp, hexMac);
  if(c.write(reinterpret_cast<const uint8_t*>(out), n) != size_t(n)) return false;
  if(!readLine(c, line, sizeof(line), LANCAP_STEP_MS)) return false;
  uint8_t got[16];
  if(strncmp(line, "OK|", 3) || strlen(line + 3) != 32 || !fromHex(line + 3, 32, got)) return false;
  memcpy(msg, "L|", 2); memcpy(msg + 2, np, 8); memcpy(msg + 10, nl, 8);
  hmac256(lancapKey, 32, msg, 18, mac);
  if(!sameBytes(mac, got, 16)) return false;                  // not the LANcap that holds our key
  memcpy(msg, "enc|", 4); memcpy(msg + 4, nl, 8); memcpy(msg + 12, np, 8);
  hmac256(lancapKey, 32, msg, 20, kenc);
  memcpy(msg, "mac|", 4);
  hmac256(lancapKey, 32, msg, 20, kmac);
  return true;
}

// E|<seq>|<ct>|<tag> -> plaintext in out. false: wrong seq, bad tag, malformed or not printable.
bool openFrame(const char* line, uint32_t seq, const uint8_t kenc[32], const uint8_t kmac[32], char* out, size_t cap) {
  if(strncmp(line, "E|", 2)) return false;
  char* end = nullptr;
  const unsigned long s = strtoul(line + 2, &end, 10);
  if(end == line + 2 || *end != '|' || s != seq) return false;
  const char* ct = end + 1;
  const char* bar = strchr(ct, '|');
  if(!bar || strlen(bar + 1) != 32) return false;
  const size_t n = size_t(bar - ct) / 2;
  if(size_t(bar - ct) % 2 || n == 0 || n >= cap) return false;
  uint8_t msg[8 + LANCAP_LINE], tag[16], mac[32];
  if(!fromHex(ct, n * 2, msg + 8) || !fromHex(bar + 1, 32, tag)) return false;
  memcpy(msg, "L2P|", 4); putBE(msg + 4, seq);
  hmac256(kmac, 32, msg, 8 + n, mac);
  if(!sameBytes(mac, tag, 16)) return false;                  // checked before decrypting
  for(size_t b = 0; b * 32 < n; ++b) {
    uint8_t in[8], ks[32];
    putBE(in, seq); putBE(in + 4, uint32_t(b));
    hmac256(kenc, 32, in, 8, ks);
    for(size_t i = b * 32; i < n && i < b * 32 + 32; ++i) out[i] = char(msg[8 + i] ^ ks[i - b * 32]);
  }
  out[n] = 0;
  for(size_t i = 0; i < n; ++i) if(out[i] < 0x20 || out[i] > 0x7e) return false;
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
    if(tried && millis() - lastTry < LANCAP_RETRY_MS) continue;      // slow down after a failure or drop
    tried = true; lastTry = millis();
    NetworkClient c;
    if(!c.connect(from, uint16_t(port), 3000)) continue;
    c.setNoDelay(true);
    uint8_t kenc[32], kmac[32];
    if(!handshake(c, kenc, kmac)) { c.stop(); lancapCount(false); lastTry = millis(); continue; }
    // Empty the command queue before "connected" is published: nothing queued earlier may go out in this
    // session, and a lancapSend() accepted from now on is not wiped.
    lancapRedialFlag = false;
    xQueueReset(lancapCmdQueue);
    LancapTx tx = {&c, 0, kenc, kmac};
    lancapTx = &tx;
    lancapSet(true, uint32_t(from));
    uint32_t seq = 1;
    char line[LANCAP_FRAME], text[LANCAP_LINE];
    while(linkUp() && !lancapRedialFlag && readLine(c, line, sizeof(line), LANCAP_SILENT_MS)) {   // redial is noticed at the next line (PING every 10 s)
      if(!openFrame(line, seq, kenc, kmac, text, sizeof(text))) { lancapCount(false); break; }   // gap, replay, forgery
      ++seq;
      if(!lancapEvent(text)) { lancapCount(false); continue; }
      LancapLine item; memcpy(item.text, text, sizeof(item.text));
      lancapCount(xQueueSend(lancapQueue, &item, 0) == pdTRUE);
    }
    lancapSet(false, 0);       // first: lancapSend() refuses from here on
    lancapTx = nullptr;
    xQueueReset(lancapCmdQueue);   // a command that never got out is dropped, not sent later
    c.stop();
    memset(kenc, 0, sizeof(kenc)); memset(kmac, 0, sizeof(kmac));
    lastTry = millis();
  }
}
}  // namespace

void lancapBegin(uint16_t port, const char* keyHex) {
  if(!keyHex || strlen(keyHex) != 64 || port == 0 || lancapQueue) return;
  if(!fromHex(keyHex, 64, lancapKey)) return;
  beaconPort = port;
  QueueHandle_t events = xQueueCreate(16, sizeof(LancapLine)), commands = xQueueCreate(2, LANCAP_LINE);
  if(!events || !commands) {   // out of memory: stay off, keep nothing half made
    if(events) vQueueDelete(events);
    if(commands) vQueueDelete(commands);
    return;
  }
  lancapQueue = events; lancapCmdQueue = commands;
  lancap.enabled = true;
  xTaskCreatePinnedToCore(lancapTask, "lancap", 6144, nullptr, 1, nullptr, 0);   // core 0, with the network
}
bool lancapPop(char* line, size_t n) {
  LancapLine item;
  if(!lancapQueue || n == 0 || xQueueReceive(lancapQueue, &item, 0) != pdTRUE) return false;
  snprintf(line, n, "%s", item.text);
  return true;
}
void lancapRedial() { lancapRedialFlag = true; }
bool lancapSend(const char* text) {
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
  useWifi = ssid && *ssid;
  shared.entrance.gasClosed = shared.entrance.away = shared.entrance.lightsAllOff = -1;  // unknown until announced
  if(!host || !*host) { setState(WALLPAD_NOT_CONFIGURED, 0); return; }
  if(useWifi) {
    // WiFi runs on the ESP32-C6 coprocessor (ESP-Hosted).
    wifiSsid = ssid;
    wifiPassword = password;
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

void wallpadDiagnose(Print& out, const char* targetSsid, bool scan) {
  const WallpadSnapshot s = wallpadSnapshot();
  out.printf("NET|mode|%s\n", useWifi ? "wifi" : "ethernet");
  const LancapStatus lc = lancapStatus();
  out.printf("NET|lancap|enabled|%d|beacon|%u|connected|%d|peer|%s|lines|%lu|rejected|%lu|ago_ms|%lu\n",
             lc.enabled, beaconPort, lc.connected, IPAddress(lc.peer).toString().c_str(), (unsigned long)lc.lines,
             (unsigned long)lc.rejected, lc.lastAt ? (unsigned long)(millis() - lc.lastAt) : 0UL);
  out.printf("NET|state|%d|packets|%lu|bad|%lu\n", s.state, (unsigned long)s.packets, (unsigned long)s.badBytes);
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
  if(scan) {
    // Blocking scan; may abort a connection attempt in progress. Use only for diagnosis.
    const int n = WiFi.scanNetworks();
    out.printf("NET|scan|count|%d\n", n);
    for(int i=0; i<n; ++i)
      if(WiFi.SSID(i) == targetSsid)
        out.printf("NET|scan|target|rssi|%d|channel|%d|auth|%d\n", int(WiFi.RSSI(i)), int(WiFi.channel(i)), int(WiFi.encryptionType(i)));
    WiFi.scanDelete();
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
