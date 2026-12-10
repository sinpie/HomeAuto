// PC harness for HomePanel/lancap_proto.cpp (driven by tools/test_lancap_proto.py). One command per stdin line,
// one answer line each. Arguments are hex unless noted; the HMAC here is a plain SHA-256 HMAC (no mbedtls).
//   KEYS <kenc> <kmac> <master>          set the session keys and the shared key
//   OPEN <seq dec> <frame text>          -> OK <plaintext hex> | SKIP | BAD
//   SEAL <seq dec> <text hex>            -> <frame> | NONE
//   STREAM <bytes hex>                   -> one answer: the events, space separated: L:<line hex> or T (too long), or -
//   HELLO <line text>                    -> NL <nonce hex> | BAD
//   AUTH <video 0|1> <nl> <np>           -> <auth line>
//   OKV <video> <nl> <np> <line text>    -> 1 | 0
//   KEYD <video> <nl> <np>               -> <kenc> <kmac>
//   VHEAD <8 bytes>                      -> <ct len> <seq> | BAD
//   VOPEN <seq dec> <ct + tag>           -> OK <plaintext hex> | BAD
//   EVENT <text hex>                     -> 1 | 0
#include "../HomePanel/lancap_proto.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {
// ---- SHA-256 / HMAC (FIPS 180-4, RFC 2104) ----
const uint32_t K[64] = {
  0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,
  0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,
  0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,
  0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
  0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,0x19a4c116,0x1e376c08,
  0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
  0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
void sha256(const uint8_t* data, size_t n, uint8_t out[32]) {
  uint32_t h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
  std::vector<uint8_t> m(data, data + n);
  m.push_back(0x80);
  while(m.size() % 64 != 56) m.push_back(0);
  const uint64_t bits = uint64_t(n) * 8;
  for(int i = 7; i >= 0; --i) m.push_back(uint8_t(bits >> (8 * i)));
  for(size_t o = 0; o < m.size(); o += 64) {
    uint32_t w[64];
    for(int i = 0; i < 16; ++i) w[i] = uint32_t(m[o+4*i]) << 24 | uint32_t(m[o+4*i+1]) << 16 | uint32_t(m[o+4*i+2]) << 8 | m[o+4*i+3];
    for(int i = 16; i < 64; ++i) {
      const uint32_t s0 = rotr(w[i-15], 7) ^ rotr(w[i-15], 18) ^ (w[i-15] >> 3);
      const uint32_t s1 = rotr(w[i-2], 17) ^ rotr(w[i-2], 19) ^ (w[i-2] >> 10);
      w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for(int i = 0; i < 64; ++i) {
      const uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
      const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }
  for(int i = 0; i < 8; ++i) for(int j = 0; j < 4; ++j) out[4*i+j] = uint8_t(h[i] >> (24 - 8 * j));
}
void hmacSha256(const uint8_t* key, size_t keyLen, const uint8_t* data, size_t n, uint8_t out[32]) {
  uint8_t k[64] = {};
  if(keyLen > 64) sha256(key, keyLen, k); else memcpy(k, key, keyLen);
  std::vector<uint8_t> in(64 + n);
  for(int i = 0; i < 64; ++i) in[i] = k[i] ^ 0x36;
  memcpy(in.data() + 64, data, n);
  uint8_t inner[32]; sha256(in.data(), in.size(), inner);
  uint8_t outer[96];
  for(int i = 0; i < 64; ++i) outer[i] = k[i] ^ 0x5c;
  memcpy(outer + 64, inner, 32);
  sha256(outer, 96, out);
}

std::vector<uint8_t> unhex(const std::string& s) {
  std::vector<uint8_t> v;
  for(size_t i = 0; i + 1 < s.size(); i += 2) v.push_back(uint8_t(strtoul(s.substr(i, 2).c_str(), nullptr, 16)));
  return v;
}
std::string hex(const uint8_t* b, size_t n) {
  static const char d[] = "0123456789abcdef";
  std::string s;
  for(size_t i = 0; i < n; ++i) { s += d[b[i] >> 4]; s += d[b[i] & 15]; }
  return s;
}
uint8_t kenc[32], kmac[32], master[32];
void copy32(uint8_t* dst, const std::string& h) { const auto v = unhex(h); memcpy(dst, v.data(), std::min<size_t>(32, v.size())); }

void vtag(void*, uint32_t seq, const uint8_t* ct, size_t n, uint8_t out[32]) {
  std::vector<uint8_t> m = {'V', 'I', 'D', '|', uint8_t(seq >> 24), uint8_t(seq >> 16), uint8_t(seq >> 8), uint8_t(seq)};
  m.insert(m.end(), ct, ct + n);
  hmacSha256(kmac, 32, m.data(), m.size(), out);
}
void vks(void*, uint32_t seq, uint32_t block, uint8_t out[32]) {
  uint8_t in[9]; lancapVideoBlockInput(seq, block, in);
  hmacSha256(kenc, 32, in, 9, out);
}
}  // namespace

int main() {
  lancapProtoInit(hmacSha256);
  LancapLines lines;
  std::string raw;
  while(std::getline(std::cin, raw)) {
    std::istringstream in(raw);
    std::string cmd; in >> cmd;
    if(cmd == "KEYS") { std::string a, b, c; in >> a >> b >> c; copy32(kenc, a); copy32(kmac, b); copy32(master, c); std::cout << "ok\n"; }
    else if(cmd == "OPEN") {
      uint32_t seq; std::string frame; in >> seq >> frame;
      char out[64];
      const LancapFrame f = lancapOpen(frame.c_str(), seq, kenc, kmac, out, sizeof(out));
      if(f == FRAME_OK) std::cout << "OK " << hex(reinterpret_cast<uint8_t*>(out), strlen(out)) << "\n";
      else std::cout << (f == FRAME_SKIP ? "SKIP\n" : "BAD\n");
    } else if(cmd == "SEAL") {
      uint32_t seq; std::string t; in >> seq >> t;
      const auto v = unhex(t); std::string text(v.begin(), v.end());
      char out[256];
      const size_t n = lancapSeal(text.c_str(), seq, kenc, kmac, out, sizeof(out));
      std::cout << (n ? std::string(out, n - 1) : std::string("NONE")) << "\n";
    } else if(cmd == "STREAM") {
      std::string t; in >> t;
      std::string got;
      for(uint8_t b : unhex(t)) {
        const LancapLines::Got g = lines.feed(char(b));
        if(g == LancapLines::LINE) got += " L:" + hex(reinterpret_cast<const uint8_t*>(lines.line()), strlen(lines.line()));
        else if(g == LancapLines::LINE_TOO_LONG) got += " T";
      }
      std::cout << (got.empty() ? "-" : got.substr(1)) << "\n";
    } else if(cmd == "HELLO") {
      std::string l; in >> l; uint8_t nl[8];
      std::cout << (lancapHello(l.c_str(), nl) ? "NL " + hex(nl, 8) : std::string("BAD")) << "\n";
    } else if(cmd == "AUTH") {
      int video; std::string a, b; in >> video >> a >> b;
      const auto nl = unhex(a), np = unhex(b);
      char out[96];
      const size_t n = lancapAuth(master, video, nl.data(), np.data(), out, sizeof(out));
      std::cout << std::string(out, n ? n - 1 : 0) << "\n";
    } else if(cmd == "OKV") {
      int video; std::string a, b, l; in >> video >> a >> b >> l;
      const auto nl = unhex(a), np = unhex(b);
      std::cout << (lancapOkValid(l.c_str(), master, video, nl.data(), np.data()) ? "1" : "0") << "\n";
    } else if(cmd == "KEYD") {
      int video; std::string a, b; in >> video >> a >> b;
      const auto nl = unhex(a), np = unhex(b);
      uint8_t e[32], m[32];
      lancapKeys(master, video, nl.data(), np.data(), e, m);
      std::cout << hex(e, 32) << " " << hex(m, 32) << "\n";
    } else if(cmd == "VHEAD") {
      std::string h; in >> h; const auto v = unhex(h);
      uint32_t ct = 0, seq = 0;
      if(v.size() == 8 && lancapVideoHead(v.data(), ct, seq)) std::cout << ct << " " << seq << "\n"; else std::cout << "BAD\n";
    } else if(cmd == "VOPEN") {
      uint32_t seq; std::string h; in >> seq >> h;
      auto v = unhex(h);
      const LancapVideoCrypto c = {nullptr, vtag, vks};
      if(v.size() >= 16 && lancapVideoOpen(v.data(), v.size() - 16, seq, c)) std::cout << "OK " << hex(v.data(), v.size() - 16) << "\n";
      else std::cout << "BAD\n";
    } else if(cmd == "EVENT") {
      std::string t; in >> t; const auto v = unhex(t); std::string text(v.begin(), v.end());
      std::cout << (lancapKnownEvent(text.c_str()) ? "1" : "0") << "\n";
    } else if(cmd == "RSP") {
      std::string l; in >> l;
      uint8_t q[LANCAP_RS_PACKET_MAX], r[LANCAP_RS_PACKET_MAX]; int qn = 0, rn = 0;
      if(lancapRsPair(l.c_str(), q, qn, r, rn)) std::cout << "OK " << hex(q, qn) << " " << (rn ? hex(r, rn) : std::string("-")) << "\n";
      else std::cout << "BAD\n";
    } else if(cmd == "RSS") {
      std::string l; in >> l;
      LancapRsState st; uint32_t a, b; bool tx;
      if(lancapRsStatus(l.c_str(), st, a, b, tx)) std::cout << int(st) << " " << a << " " << b << " " << tx << "\n"; else std::cout << "BAD\n";
    } else if(cmd == "RSR") {
      std::string l; in >> l;
      uint32_t id; bool ok; char why[12];
      if(lancapRsResult(l.c_str(), id, ok, why, sizeof(why))) std::cout << id << " " << ok << " " << (*why ? why : "-") << "\n"; else std::cout << "BAD\n";
    } else if(cmd == "RSC") {
      unsigned long id; std::string h; in >> id >> h; const auto v = unhex(h);
      char out[96];
      const size_t n = lancapRsCommand(uint32_t(id), v.data(), v.size(), out, sizeof(out));
      std::cout << (n ? std::string(out, n) : std::string("NONE")) << "\n";
    } else if(cmd == "CAPSHAS") {
      std::string l, name; in >> l >> name;
      std::cout << (lancapCapsHas(l.c_str(), name.c_str()) ? "1" : "0") << "\n";
    } else std::cout << "?\n";
    std::cout.flush();
  }
  return 0;
}
