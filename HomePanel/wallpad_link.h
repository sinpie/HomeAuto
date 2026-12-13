#pragma once
#include <stdint.h>
#include <stddef.h>

// Link to the wallpad RS485 bus through an EW11 (RS485 -> TCP server), over WiFi
// (ESP32-C6 coprocessor) when an SSID is configured, otherwise over the board's
// Ethernet port. It listens all the time and sends only the device commands below
// (published Samsung SDS formats), one at a time, on explicit request.

constexpr int HEAT_ZONES = 8;  // the wallpad polls heating groups 1..8

struct HeatZone {
  bool seen;         // a status reply was received
  bool on;           // heating on
  uint8_t set;       // set temperature, degrees C
  uint8_t current;   // current temperature, degrees C
  uint32_t at;       // millis() of the last reply
};

enum WallpadLinkState : uint8_t {
  WALLPAD_NOT_CONFIGURED,  // no EW11 address set (local_config.h)
  WALLPAD_NO_ETHERNET,  // Ethernet driver failed to start
  WALLPAD_NO_CABLE,     // no Ethernet link
  WALLPAD_NO_WIFI,      // WiFi not (yet) associated
  WALLPAD_NO_IP,        // waiting for DHCP
  WALLPAD_CONNECTING,   // connecting to the EW11
  WALLPAD_CONNECTED,    // TCP connected (data may still be absent)
};

// Other wallpad devices (Samsung SDS packet formats, n-andflash/ha_addons DOCS_PACKETS).
// A device reply (B0 ...) is read in the context of the wallpad query just before it.
// "seen" = a reply arrived within the stale window; nothing is ever sent.
constexpr int LIGHT_GROUPS = 8, OUTLETS = 8;

// Gas valve controller. Its AB 41 reply (B0 41 01) did not change when the valve was opened
// by hand on this home's bus, so the valve position is treated as unknown; only a
// confirmed close command (B0 78) is recorded.
struct GasState { bool seen; uint32_t at; uint64_t closedAt; };  // closedAt: 64-bit ms since boot of the last confirmed close
struct LightGroup { bool seen; uint8_t count; uint8_t bits; uint32_t at; }; // AC 79 -> B0 79 RN BM / GR TG
struct OutletState { bool seen; uint8_t mode; uint16_t watts; uint32_t at; };  // C6 4A -> B0 4A GR XX WW WW ..
struct VentState { bool seen; bool on; uint8_t speed; bool automatic; uint32_t at; };  // C2 4E -> B0 4E XX MM YY
struct EnergyState { bool seen; uint32_t value; uint32_t at; };            // AA 6F YY -> B0 6F YY ZZ ZZ ZZ

// Intercom (headers A1..A6): what the wallpad tells the intercoms.
enum IntercomPhase : uint8_t { INTERCOM_IDLE, INTERCOM_RINGING, INTERCOM_CALL, INTERCOM_BUSY };
struct IntercomState {
  bool seen;            // the wallpad talks to an intercom that answers
  IntercomPhase phase;
  uint8_t ringDoor;     // 1 home door, 2 common door (while ringing)
  uint32_t at;          // last phase change
  uint32_t seenAt;      // last reply from an intercom (for "seen" expiry)
};
// Entrance switch (AD old / CC new): events the wallpad confirms to it.
struct EntranceState {
  bool seen;            // an entrance switch answers
  int8_t gasClosed;     // gas state pushed to the switch: -1 unknown, 0 open, 1 closed
  int8_t away;          // away mode: -1 unknown, 0 released, 1 set
  int8_t lightsAllOff;  // batch light switch: -1 unknown, 0 normal, 1 all off
  uint32_t at;
};
// Wallpad clock pushed to the new entrance switch: CC 01 16 YY MM DD HH NN SS ..
struct WallClock { bool valid; uint8_t year, month, day, hour, minute, second; uint32_t at; };

// Device command: idle -> sending (retries in free bus slots) -> done (the device
// answered this command) / failed (no answer after the retries).
enum CommandState : uint8_t { CMD_IDLE, CMD_SENDING, CMD_DONE, CMD_FAILED };
enum CommandKind : uint8_t { CMD_NONE, CMD_GAS_CLOSE, CMD_HEAT_POWER, CMD_HEAT_SET, CMD_LIGHT, CMD_OUTLET, CMD_VENT };
// value: what was asked (on/off, set temperature, vent code). Vent commands use target 0.
struct CommandStatus { CommandState state; CommandKind kind; uint8_t target; uint8_t attempts; uint32_t at; uint8_t value; };
// Commands waiting for the sender: at most one per device (kind, target), the newest value.
constexpr int COMMAND_QUEUE = 8;
struct QueuedCommand { CommandKind kind; uint8_t target, value; };

struct WallpadSnapshot {
  WallpadLinkState state;
  bool wifi;            // true: WiFi, false: Ethernet
  int8_t rssi;          // WiFi signal (dBm), 0 when unknown
  uint32_t ip;          // our IPv4 address (network byte order as IPAddress uses)
  uint32_t packets;     // checksum-valid packets
  uint32_t badBytes;    // bytes that did not form a valid packet
  uint32_t lastPacketAt;
  bool viaLancap;       // the bus comes through LANcap's RS|.. lines (its CAPS lists "rs"), not the EW11
  HeatZone zones[HEAT_ZONES];
  GasState gas;
  LightGroup lights[LIGHT_GROUPS];
  OutletState outlets[OUTLETS];
  VentState vent;
  EnergyState energy[3];     // 0 electricity (W), 1 gas, 2 water (meter digits, scale is home-specific)
  // Doorbell rings sent by the wallpad to intercom devices (An 31 = home door, An 32 = common door).
  uint32_t doorbells;        // increments once per ring
  uint8_t lastDoorbell;      // 1 home door, 2 common door
  uint32_t doorOpens;        // door opened during a call (An 3B GY confirmed by the wallpad)
  uint8_t lastDoorOpen;      // 1 home door, 2 common door
  IntercomState intercom;
  EntranceState entrance;
  CommandStatus command;     // the last device command
  QueuedCommand queue[COMMAND_QUEUE];  // waiting to be sent, oldest first
  uint8_t queued;
  uint32_t elevatorCalls;    // elevator call confirmed by the wallpad (AD 2F / CC 10)
  uint32_t elevatorArrivals; // elevator arrived (CC 12)
  WallClock clock;
};

// wifiSsid empty -> Ethernet. The password is only passed to the WiFi driver.
void wallpadBegin(const char* host, uint16_t port, const char* wifiSsid, const char* wifiPassword);
WallpadSnapshot wallpadSnapshot();

// Device commands. They never wait: a command is sent at once when the sender is free,
// otherwise queued (one entry per device, newest value wins; asking again for the value
// being sent drops the queued one). Commands to one device are spaced (1 s) and limited
// (8 per minute) so rapid on/off taps cannot flood the bus or the device. Returns false
// only when the link is not connected or the queue is full. Progress: WallpadSnapshot::command
// and ::queue.
bool wallpadCloseGas();                                  // AB 78 00 (RS485 cannot open the valve)
bool wallpadHeatingPower(uint8_t group, bool on);         // AE 7D GR TG 00 00 00
bool wallpadHeatingSet(uint8_t group, uint8_t celsius);   // AE 7F GR XX 00 00 00 (10..30)
bool wallpadLight(uint8_t group, bool on);                // AC 7A GR TG (group 0 + off = all lights off)
bool wallpadOutletPower(uint8_t outlet, bool on);         // C6 6E GR TG 00 00 00 00 00
bool wallpadVent(uint8_t code);                           // C2 4F ZZ 00 00: 06 off, 05 on, 04 auto, 03/02/01 speed 1/2/3

// Wi-Fi profile from the settings screen (Preferences "wifi"), used instead of local_config.h when set.
// Scanning and changing networks run on core 0 (the link task); the UI only asks and reads wifiSetup().
// A new profile is tried for WIFI_TRY_MS: kept (and stored) only once it gets an address on that network,
// otherwise the previous profile comes back. On Ethernet the profile is stored and used after a restart.
constexpr int WIFI_SCAN_MAX = 8;
constexpr uint32_t WIFI_TRY_MS = 30000;
struct WifiNet { char ssid[33]; int8_t rssi; bool open; };
enum WifiChange : uint8_t { WIFI_CHANGE_IDLE, WIFI_CHANGE_TRYING, WIFI_CHANGE_OK, WIFI_CHANGE_FAILED, WIFI_CHANGE_RESTART };
struct WifiSetup {
  bool wifi;                  // running on Wi-Fi (false: Ethernet)
  bool fromSettings;          // the profile in use came from the settings screen (not local_config.h)
  bool connected;             // associated and addressed
  char ssid[33];              // the profile in use ("" on Ethernet)
  bool scanning;
  uint32_t scanSeq;           // changes with every finished scan
  int count;                  // networks found (strongest first, one entry per name)
  WifiNet nets[WIFI_SCAN_MAX];
  WifiChange change;          // the last change asked for
  char changeSsid[33];
  uint8_t reason;             // FAILED: the driver's last disconnect reason
};
WifiSetup wifiSetup();
void wifiScan();                                       // Wi-Fi only; ignored while a scan or a change runs
// Checks the input (name 1..32 bytes; password empty, 8..63 printable ASCII, or 64 hex digits). false: refused.
bool wifiUse(const char* ssid, const char* password);
bool wifiForget();   // back to local_config.h after a restart; false: a change is being tried (nothing forgotten)

// Debug (serial "NET", "NET SCAN"): link details and the last WiFi disconnect reason.
// With scan, also reports how many networks are visible and whether the configured
// SSID is among them (other names are never printed). The scan blocks for seconds.
class Print;
void wallpadDiagnose(Print& out, const char* wifiSsid, bool scan);

// LANcap event link: the panel listens for LANcap's UDP beacon, connects to it over TCP, proves it holds
// the shared 32-byte key and checks that LANcap does too (HMAC-SHA256 handshake; the key is never sent),
// then receives authenticated, encrypted event lines. Only event lines (PING, ELEV|.., ELEVERR, RING|..,
// OFFICE|.., OFFICEERR, WALLPAD|.., SET|.., WIFI|.., DOOR|.., CAR|.., RES|ANSWER|.., RES|OPEN|..) are passed on;
// a bad tag or sequence drops the link. After the AUTH
// line the panel sends only commands (lancapSend).
struct LancapStatus {
  bool enabled;          // a valid key is configured
  bool connected;        // connected to LANcap and both sides authenticated
  uint32_t peer;         // its IPv4 address (IPAddress order), 0 when none
  uint32_t lines;        // event lines passed on
  uint32_t rejected;     // failed handshakes, bad frames, unknown lines
  uint32_t lastAt;       // millis() of the last accepted line
  uint32_t sessions;     // authenticated connections so far (a new one: what LANcap said before no longer holds)
  uint32_t rejAt;        // millis() of the last rejection (0: none)
  char rej[44];          // why: auth, long, bad, skip, or "unknown:" + the line's first 32 bytes (serial only)
};
void lancapBegin(uint16_t beaconPort, const char* keyHex);   // keyHex: 64 hex characters, else off
// lancapPop() gives this line first for every new authenticated connection, before any of its lines (lines of the
// connection before it are thrown away). LANcap cannot send it: it is not an event the link passes on.
constexpr char LANCAP_NEW_SESSION[] = "@NEW";
bool lancapPop(char* line, size_t n);   // next event line for the UI (non-blocking)
// Drop the LANcap link and connect again (within about 15 s). LANcap sends PING and the wallpad address right
// after every connect, so this is how the panel asks again for an address it is missing (the link is one-way).
void lancapRedial();
// Send one command line to LANcap (authenticated, encrypted, e.g. "CALL|D" = elevator down, "CALL|U" = up).
// true: queued on a live link; it goes out within about 10 ms, or is dropped if the link breaks first (never
// delivered later). The reply comes back as an event line (ELEV|.. or ELEVERR).
bool lancapSend(const char* text);
void videoCutTest();   // serial test: drop the video link once (it reconnects when still wanted)
LancapStatus lancapStatus();

// LANcap video (receive only): the lobby door station's H.263 pictures while a call rings, over TCP 8893 to the
// LANcap the event link is connected to (same key, its own handshake labels). Decoded on core 0 (h263.cpp) into
// RGB565 pictures of at most VIDEO_BOX_W x VIDEO_BOX_H (QCIF shown twice as large, 4CIF half).
constexpr int VIDEO_BOX_W = 352, VIDEO_BOX_H = 288;
void videoStart();   // a lobby call rings: connect and show its pictures (until videoStop() or LANcap's end record)
void videoStop();    // the call was answered, ended, or the popup closed: disconnect, forget the picture
uint32_t videoSeq(); // changes with every new picture (0 = none since videoStart)
// The newest picture, held until videoRelease() (the decoder writes another buffer meanwhile). nullptr: none.
const uint16_t* videoAcquire(int& w, int& h);
void videoRelease();
struct VideoStatus {
  bool on, connected;
  uint32_t pictures, damaged, waitedIntra, records, bytes;
  uint16_t w, h;
  uint32_t decodeUs, decodeMaxUs;   // last and longest picture (decode + colour conversion)
  uint32_t waitUs, cryptoUs;        // last record: waiting for its bytes, tag check + decryption
  uint32_t voiceFrames, voiceMs;    // since boot: G.723.1 frames decoded for playbacks, time spent on them (ms)
  uint32_t cryptoMs, pictureMs;     // since boot: time on tag checks + decryption, on pictures (decode + conversion)
  char error[32];                   // last connect/handshake/stream problem, or the annex not supported
};
VideoStatus videoStatus();

// Call recordings kept on LANcap (WALLPAD_PROXY.md 7.5), over the same video link: it is up while a recording plays,
// a thumbnail is wanted or a call rings (and 20 s after the last use). A lobby call always comes first (LANcap ends a
// playback with Zcall; the UI closes the player when a call rings). Pictures of a playback come like a call's
// (videoSeq / videoAcquire), its voices go to the speaker (sound.h soundVoice*).
enum RecPlayState : uint8_t { RECPLAY_NONE, RECPLAY_ASKING, RECPLAY_PLAYING, RECPLAY_ENDED };
struct RecPlayStatus {
  uint32_t id;
  RecPlayState state;
  uint32_t posMs;       // where the last picture is, from the recording's start
  uint32_t totalSec;    // its length (from LANcap's R record; 0 until then)
  char end[12];         // ENDED: end, stop, call, gone, busy, err, link (dropped), noanswer
};
void recPlayStart(uint32_t id, uint32_t startSec);   // play from that second (again while playing: a seek)
void recPlayStop(bool keepPicture);                 // stop (X); keepPicture: the last picture stays (pause)
RecPlayStatus recPlayStatus();
constexpr int REC_THUMB_W = 88, REC_THUMB_H = 72;   // a recording's first picture, small (CIF / 4)
bool recThumbAsk(uint32_t id);                       // queue a thumbnail request; false: the queue is full
// A thumbnail that came: its id (0: none waiting). how: 0 the picture is in out (REC_THUMB_W x REC_THUMB_H RGB565),
// 1 the recording has no picture, 2 no answer now (ask again later).
uint32_t recThumbTake(uint16_t* out, uint8_t& how);
void recThumbForget();                               // drop the queued requests (the page with the rows closed)

// The complex CCTV through LANcap (WALLPAD_PROXY.md 7.7), over the same video link: one channel's JPEG pictures
// (J<ch>|..) while the UI wants them, decoded by the P4's JPEG engine and shown like a call's (videoSeq / videoAcquire,
// at most VIDEO_BOX_W x VIDEO_BOX_H, larger pictures halved). LANcap never stores them. A lobby call comes first.
constexpr int CCTV_CHANNELS = 4;
enum CctvState : uint8_t { CCTV_IDLE, CCTV_ASKING, CCTV_SHOWING, CCTV_ENDED };
struct CctvStatus {
  uint8_t ch;            // the channel wanted (0: none)
  CctvState state;
  char end[10];          // ENDED: LANcap's Q reason (gone, off, call, timeout, busy) or "bad" (pictures do not decode)
  uint32_t askedAt;      // millis() of the last cctvView() that started or changed the channel
  uint32_t lastAt;       // millis() of the last picture shown (0: none since asked)
  uint32_t pictures, bad, decodeUs, decodeMaxUs;
  uint16_t w, h;         // the last picture's size as sent
};
// ch 1..CCTV_CHANNELS: view that channel (again for the same channel: keep viewing, or start again after an end);
// 0: stop. The link repeats C<ch> every 30 s while a channel is wanted (LANcap stops after 120 s without one).
void cctvView(int ch);
CctvStatus cctvStatus();
// Test (serial CCTV TEST <clip id>): decode a JPEG from memory and show it as the CCTV picture (no LANcap needed).
bool cctvTestJpeg(const uint8_t* jpeg, size_t n);

// Debug breadcrumbs kept across a panic restart (RTC memory, not cleared at boot): the video task's and the UI's last
// stage. crumbUi() is set by app.cpp; crumbsBefore() gives the values the previous run left (read once at the first call).
void crumbUi(uint8_t stage);
void crumbsBefore(uint32_t& video, uint32_t& ui);
