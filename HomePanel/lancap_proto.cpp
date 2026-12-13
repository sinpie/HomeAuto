#include "lancap_proto.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {
LancapHmac hmacFn = nullptr;

void hmac(const uint8_t* key, size_t keyLen, const uint8_t* data, size_t n, uint8_t out[32]) {
  if(hmacFn) { hmacFn(key, keyLen, data, n, out); return; }
  // Never set up: a value that changes on every call, so no tag can ever match (fails closed).
  static uint32_t calls = 0; ++calls;
  for(int i = 0; i < 32; ++i) out[i] = uint8_t((calls * 2654435761u) >> (i % 4 * 8)) ^ uint8_t(i * 37) ^ uint8_t(n);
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
    const int hi = hexDigit(s[2 * i]), lo = hexDigit(s[2 * i + 1]);
    if(hi < 0 || lo < 0) return false;
    out[i] = uint8_t(hi << 4 | lo);
  }
  return true;
}
void toHex(const uint8_t* b, size_t n, char* out) {
  static const char digits[] = "0123456789abcdef";
  for(size_t i = 0; i < n; ++i) { out[2 * i] = digits[b[i] >> 4]; out[2 * i + 1] = digits[b[i] & 15]; }
  out[2 * n] = 0;
}
bool sameBytes(const uint8_t* a, const uint8_t* b, size_t n) {   // constant time
  uint8_t d = 0;
  for(size_t i = 0; i < n; ++i) d |= a[i] ^ b[i];
  return d == 0;
}
// Printable ASCII or well-formed UTF-8 (no overlongs, surrogates or > U+10FFFF); no control characters.
bool textOk(const uint8_t* s, size_t n) {
  for(size_t i = 0; i < n;) {
    const uint8_t c = s[i];
    if(c < 0x80) { if(c < 0x20 || c == 0x7f) return false; ++i; continue; }
    size_t k; uint32_t cp, min;
    if((c & 0xe0) == 0xc0) { k = 1; cp = c & 0x1f; min = 0x80; }
    else if((c & 0xf0) == 0xe0) { k = 2; cp = c & 0x0f; min = 0x800; }
    else if((c & 0xf8) == 0xf0) { k = 3; cp = c & 0x07; min = 0x10000; }
    else return false;
    if(n - i < k + 1) return false;
    for(size_t j = 1; j <= k; ++j) {
      if((s[i + j] & 0xc0) != 0x80) return false;
      cp = cp << 6 | (s[i + j] & 0x3f);
    }
    if(cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) return false;
    i += k + 1;
  }
  return true;
}
void putBE(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
// label ("P|" ...; the video link prefixes 'V' to "P|"/"L|" and 'v' to "enc|"/"mac|") + a + b -> HMAC(key)
void labelled(const uint8_t key[32], bool video, const char* label, const uint8_t a[8], const uint8_t b[8], uint8_t out[32]) {
  uint8_t msg[8 + 16];
  size_t k = 0;
  if(video) msg[k++] = label[1] == '|' ? 'V' : 'v';
  const size_t l = strlen(label);
  memcpy(msg + k, label, l); k += l;
  memcpy(msg + k, a, 8); memcpy(msg + k + 8, b, 8);
  hmac(key, 32, msg, k + 16, out);
}
}  // namespace

void lancapProtoInit(LancapHmac fn) { hmacFn = fn; }

LancapFrame lancapOpen(const char* line, uint32_t seq, const uint8_t kenc[32], const uint8_t kmac[32], char* out, size_t cap) {
  if(strncmp(line, "E|", 2)) return FRAME_BAD;
  const char* p = line + 2;
  uint32_t s = 0; int digits = 0;
  while(*p >= '0' && *p <= '9' && digits < 10) { s = s * 10 + uint32_t(*p - '0'); ++p; ++digits; }   // LANcap: 32-bit seq
  if(!digits || *p != '|' || s != seq) return FRAME_BAD;
  const char* ct = p + 1;
  const char* bar = strchr(ct, '|');
  if(!bar || strlen(bar + 1) != 32) return FRAME_BAD;
  const size_t hexLen = size_t(bar - ct), n = hexLen / 2;
  // every ciphertext a LANCAP_FRAME_MAX line can hold is verified (with a 1-digit number: up to 259 bytes)
  constexpr size_t CT_MAX = (LANCAP_FRAME_MAX - 2 - 1 - 1 - 1 - 32) / 2;
  if(hexLen % 2 || n == 0 || n > CT_MAX) return FRAME_BAD;
  uint8_t msg[8 + CT_MAX], tag[16], mac[32];
  if(!fromHex(ct, hexLen, msg + 8) || !fromHex(bar + 1, 32, tag)) return FRAME_BAD;
  memcpy(msg, "L2P|", 4); putBE(msg + 4, seq);
  hmac(kmac, 32, msg, 8 + n, mac);
  if(!sameBytes(mac, tag, 16)) return FRAME_BAD;   // checked before decrypting
  if(n >= cap) return FRAME_SKIP;                   // genuine, but longer than this panel takes
  for(size_t b = 0; b * 32 < n; ++b) {
    uint8_t in[8], ks[32];
    putBE(in, seq); putBE(in + 4, uint32_t(b));
    hmac(kenc, 32, in, 8, ks);
    for(size_t i = b * 32; i < n && i < b * 32 + 32; ++i) out[i] = char(msg[8 + i] ^ ks[i - b * 32]);
  }
  out[n] = 0;
  if(!textOk(reinterpret_cast<const uint8_t*>(out), n)) { out[0] = 0; return FRAME_SKIP; }
  return FRAME_OK;
}

size_t lancapSeal(const char* text, uint32_t seq, const uint8_t kenc[32], const uint8_t kmac[32], char* out, size_t cap) {
  const size_t n = strlen(text);
  if(n == 0 || n > LANCAP_TEXT_MAX) return 0;   // LANcap takes 1..63 bytes (padlink.c)
  uint8_t msg[8 + LANCAP_TEXT_MAX], mac[32];
  for(size_t b = 0; b * 32 < n; ++b) {
    uint8_t in[9], ks[32];
    in[0] = 'P'; putBE(in + 1, seq); putBE(in + 5, uint32_t(b));
    hmac(kenc, 32, in, 9, ks);
    for(size_t i = b * 32; i < n && i < b * 32 + 32; ++i) msg[8 + i] = uint8_t(text[i]) ^ ks[i - b * 32];
  }
  memcpy(msg, "P2L|", 4); putBE(msg + 4, seq);
  hmac(kmac, 32, msg, 8 + n, mac);
  char hexCt[2 * LANCAP_TEXT_MAX + 1], hexTag[33];
  toHex(msg + 8, n, hexCt); toHex(mac, 16, hexTag);
  const int len = snprintf(out, cap, "C|%lu|%s|%s\n", (unsigned long)seq, hexCt, hexTag);
  return len > 0 && size_t(len) < cap ? size_t(len) : 0;
}

bool lancapHello(const char* line, uint8_t nl[8]) {
  return !strncmp(line, "HELLO|LANcap|", 13) && strlen(line + 13) == 16 && fromHex(line + 13, 16, nl);
}
size_t lancapAuth(const uint8_t key[32], bool video, const uint8_t nl[8], const uint8_t np[8], char* out, size_t cap) {
  uint8_t mac[32];
  labelled(key, video, "P|", nl, np, mac);
  char hexNp[17], hexMac[33];
  toHex(np, 8, hexNp); toHex(mac, 16, hexMac);
  const int len = snprintf(out, cap, "AUTH|%s|%s\n", hexNp, hexMac);
  return len > 0 && size_t(len) < cap ? size_t(len) : 0;
}
bool lancapOkValid(const char* line, const uint8_t key[32], bool video, const uint8_t nl[8], const uint8_t np[8]) {
  uint8_t got[16], mac[32];
  if(strncmp(line, "OK|", 3) || strlen(line + 3) != 32 || !fromHex(line + 3, 32, got)) return false;
  labelled(key, video, "L|", np, nl, mac);
  return sameBytes(mac, got, 16);
}
void lancapKeys(const uint8_t key[32], bool video, const uint8_t nl[8], const uint8_t np[8], uint8_t kenc[32], uint8_t kmac[32]) {
  labelled(key, video, "enc|", nl, np, kenc);
  labelled(key, video, "mac|", nl, np, kmac);
}

bool lancapKnownEvent(const char* s) {
  return !strcmp(s, "PING") || !strcmp(s, "ELEVERR") || !strcmp(s, "OFFICEERR") ||
         !strncmp(s, "ELEV|", 5) || !strncmp(s, "RING|", 5) || !strncmp(s, "OFFICE|", 7) ||
         !strncmp(s, "WALLPAD|", 8) || !strncmp(s, "SET|", 4) ||
         !strncmp(s, "WIFI|", 5) ||                               // WIFI|<dBm>: LANcap's own Wi-Fi signal
         !strncmp(s, "DOOR|", 5) || !strncmp(s, "CAR|", 4) ||    // lobby door calls, car alerts
         !strncmp(s, "RES|ANSWER|", 11) || !strncmp(s, "RES|OPEN|", 9) ||   // results of ANSWER / OPEN
         !strncmp(s, "CAPS|", 5) || !strncmp(s, "ELOG|", 5) || !strncmp(s, "EDAY|", 5) ||   // features, energy
         !strncmp(s, "ENERGY|", 7) || !strncmp(s, "NOTICE|", 7) || !strncmp(s, "STAT|", 5) ||
         !strncmp(s, "CALLER|", 7) || !strncmp(s, "HIST|", 5) ||
         !strncmp(s, "REC|", 4) || !strncmp(s, "ELEVLAST|", 9) ||   // recordings (7.5), the elevator's last move (7.6)
         !strncmp(s, "CCTV|", 5) ||   // the complex CCTV's live channels (7.7)
         !strncmp(s, "OTA|", 4) ||    // an update package LANcap holds (7.8)
         !strncmp(s, "RS|", 3);   // the RS485 bus through LANcap (taken by the link itself, not the UI)
}

LancapLines::Got LancapLines::feed(char ch) {
  if(ch == '\n') {
    if(skipping_) { skipping_ = false; len_ = 0; return NOTHING; }   // the end of a line already reported
    buf_[len_] = 0; len_ = 0;
    return LINE;
  }
  if(ch == '\r' || skipping_) return NOTHING;
  if(len_ >= LANCAP_FRAME_MAX) { skipping_ = true; len_ = 0; return LINE_TOO_LONG; }
  buf_[len_++] = ch;
  return NOTHING;
}

bool lancapVideoHead(const uint8_t head[8], uint32_t& ctLen, uint32_t& seq) {
  const uint32_t len = uint32_t(head[0]) << 24 | uint32_t(head[1]) << 16 | uint32_t(head[2]) << 8 | head[3];
  seq = uint32_t(head[4]) << 24 | uint32_t(head[5]) << 16 | uint32_t(head[6]) << 8 | head[7];
  if(len < 4 + 1 + 16 || len - 4 > LANCAP_VIDEO_RECORD_MAX) return false;   // at least a type byte; LANcap's limit
  ctLen = len - 4 - 16;
  return true;
}
void lancapVideoBlockInput(uint32_t seq, uint32_t block, uint8_t in[9]) { in[0] = 'V'; putBE(in + 1, seq); putBE(in + 5, block); }
bool lancapVideoOpen(uint8_t* rec, size_t n, uint32_t seq, const LancapVideoCrypto& c) {
  uint8_t mac[32];
  c.tag(c.ctx, seq, rec, n, mac);
  if(!sameBytes(mac, rec + n, 16)) return false;
  for(size_t b = 0; b * 32 < n; ++b) {
    uint8_t ks[32];
    c.keystream(c.ctx, seq, uint32_t(b), ks);
    for(size_t i = b * 32; i < n && i < b * 32 + 32; ++i) rec[i] ^= ks[i - b * 32];
  }
  return true;
}

// ---- RS485 bus lines ----
namespace {
// One packet from hex: 3..LANCAP_RS_PACKET_MAX bytes, a header byte (>= 0x80) first, XOR checksum. Bytes after the
// header may be anything (a heating reply carries FF, meter digits are BCD up to 99).
bool rsPacket(const char* hex, size_t hexLen, uint8_t* out, int& n) {
  if(hexLen % 2 || hexLen < 6 || hexLen > 2 * LANCAP_RS_PACKET_MAX || !fromHex(hex, hexLen, out)) return false;
  n = int(hexLen / 2);
  if(out[0] < 0x80) return false;
  uint8_t x = 0;
  for(int i = 0; i < n - 1; ++i) x ^= out[i];
  return (x & 0x7F) == out[n - 1];
}
bool decimal(const char* s, size_t n, size_t maxDigits, uint32_t& out) {
  if(!n || n > maxDigits) return false;
  uint32_t v = 0;
  for(size_t i = 0; i < n; ++i) { if(s[i] < '0' || s[i] > '9') return false; v = v * 10 + uint32_t(s[i] - '0'); }
  out = v;
  return true;
}
}  // namespace

bool lancapCapsHas(const char* line, const char* name) {
  if(strncmp(line, "CAPS|1|", 7)) return false;
  const size_t n = strlen(name);
  for(const char* p = line + 7; *p;) {
    const char* comma = strchr(p, ',');
    const size_t len = comma ? size_t(comma - p) : strlen(p);
    if(len == n && !memcmp(p, name, n)) return true;
    if(!comma) break;
    p = comma + 1;
  }
  return false;
}
bool lancapRsPair(const char* line, uint8_t* q, int& qn, uint8_t* r, int& rn) {
  if(strncmp(line, "RS|P|", 5)) return false;
  const char* a = line + 5;
  const char* bar = strchr(a, '|');
  if(!bar || strchr(bar + 1, '|')) return false;
  if(!rsPacket(a, size_t(bar - a), q, qn) || q[0] == 0xB0) return false;   // B0 is a device's reply, never a query
  rn = 0;
  if(!strcmp(bar + 1, "-")) return true;
  return rsPacket(bar + 1, strlen(bar + 1), r, rn) && r[0] == 0xB0;
}
bool lancapRsStatus(const char* line, LancapRsState& state, uint32_t& packets, uint32_t& dropped, bool& tx) {
  if(strncmp(line, "RS|S|", 5)) return false;
  const char* f[4]; size_t n[4];
  const char* p = line + 5;
  for(int i = 0; i < 4; ++i) {
    const char* bar = strchr(p, '|');
    if((i < 3) != (bar != nullptr)) return false;
    f[i] = p; n[i] = bar ? size_t(bar - p) : strlen(p);
    p = bar ? bar + 1 : p;
  }
  static const char* const NAMES[] = {"off", "down", "quiet", "up"};
  int st = -1;
  for(int i = 0; i < 4; ++i) if(strlen(NAMES[i]) == n[0] && !memcmp(f[0], NAMES[i], n[0])) st = i;
  if(st < 0 || !decimal(f[1], n[1], 9, packets) || !decimal(f[2], n[2], 9, dropped)) return false;
  if(n[3] != 1 || (f[3][0] != '0' && f[3][0] != '1')) return false;
  state = LancapRsState(st); tx = f[3][0] == '1';
  return true;
}
bool lancapRsResult(const char* line, uint32_t& id, bool& ok, char* why, size_t cap) {
  if(strncmp(line, "RS|R|", 5)) return false;
  const char* a = line + 5;
  const char* bar = strchr(a, '|');
  if(!bar || !decimal(a, size_t(bar - a), 8, id)) return false;
  const char* res = bar + 1;
  const char* bar2 = strchr(res, '|');
  if(!bar2) return false;
  const size_t n = size_t(bar2 - res);
  if(n == 2 && !memcmp(res, "ok", 2)) { ok = true; if(cap) why[0] = 0; return true; }
  if(n != 4 || memcmp(res, "fail", 4)) return false;
  ok = false;
  snprintf(why, cap, "%s", bar2 + 1);
  return true;
}
size_t lancapRsCommand(uint32_t id, const uint8_t* body, size_t n, char* out, size_t cap) {
  if(n < 2 || n >= size_t(LANCAP_RS_PACKET_MAX) || id == 0 || id > 99999999u || body[0] < 0x80) return 0;
  char hex[2 * LANCAP_RS_PACKET_MAX + 1];
  toHex(body, n, hex);
  const int len = snprintf(out, cap, "RS|C|%lu|%s", (unsigned long)id, hex);
  return len > 0 && size_t(len) < cap && size_t(len) <= LANCAP_TEXT_MAX ? size_t(len) : 0;
}
