// LANcap link framing (canonical: LANcap/ebyte/events/crypto.c, padlink.c and the lancap-events header).
// No Arduino here: tools/test_lancap_proto.py builds this file on the PC with its own HMAC and checks it against a
// Python implementation of the protocol (frames, handshake, chunked streams, video records, bad input).
#pragma once
#include <stddef.h>
#include <stdint.h>

// HMAC-SHA256, all 32 bytes. On failure it must fill `out` with bytes that never verify (random).
typedef void (*LancapHmac)(const uint8_t* key, size_t keyLen, const uint8_t* data, size_t n, uint8_t out[32]);
void lancapProtoInit(LancapHmac hmac);

// Event lines. LANcap sends plaintext of at most 63 bytes (padlink.c send_to). The panel verifies up to
// LANCAP_ACCEPT_MAX, so a longer line from a newer LANcap is skipped, not taken as an attack; a frame longer than
// LANCAP_FRAME_MAX cannot be verified at all and is skipped too (its sequence number still counts).
constexpr size_t LANCAP_TEXT_MAX = 63;
constexpr size_t LANCAP_ACCEPT_MAX = 255;      // at least this much is verified whatever the sequence number's length
constexpr size_t LANCAP_FRAME_MAX = 2 + 10 + 1 + 2 * LANCAP_ACCEPT_MAX + 1 + 32;   // E|<seq>|<ct>|<tag>

enum LancapFrame : uint8_t {
  FRAME_OK,     // verified, printable ASCII or valid UTF-8 (NOTICE text), fits: in `out`
  FRAME_SKIP,   // verified but not for this panel (too long for `out`, control characters, broken UTF-8): ignore
  FRAME_BAD,    // malformed, wrong sequence number or tag: the link must drop
};
// E|<seq>|<ciphertext hex>|<tag hex>: tag = HMAC(kmac, "L2P|" seq ct)[:16], keystream block b = HMAC(kenc, seq b).
LancapFrame lancapOpen(const char* line, uint32_t seq, const uint8_t kenc[32], const uint8_t kmac[32], char* out, size_t cap);
// C|<seq>|<ct hex>|<tag hex>\n for a command: tag = HMAC(kmac, "P2L|" seq ct)[:16], keystream HMAC(kenc, 'P' seq b).
// Returns the length written (with the newline), 0 if the text is empty, too long or does not fit.
size_t lancapSeal(const char* text, uint32_t seq, const uint8_t kenc[32], const uint8_t kmac[32], char* out, size_t cap);

// Handshake: HELLO|LANcap|<nL hex16>, AUTH|<nP hex16>|<mac("P|" nL nP)>, OK|<mac("L|" nP nL)>; keys
// kenc/kmac = HMAC(key, "enc|"/"mac|" nL nP). The video link uses "VP|", "VL|", "venc|", "vmac|".
bool lancapHello(const char* line, uint8_t nl[8]);                         // HELLO line -> LANcap's nonce
size_t lancapAuth(const uint8_t key[32], bool video, const uint8_t nl[8], const uint8_t np[8], char* out, size_t cap);
bool lancapOkValid(const char* line, const uint8_t key[32], bool video, const uint8_t nl[8], const uint8_t np[8]);
void lancapKeys(const uint8_t key[32], bool video, const uint8_t nl[8], const uint8_t np[8], uint8_t kenc[32], uint8_t kmac[32]);

// Plaintext events this panel acts on (others are counted and ignored).
bool lancapKnownEvent(const char* text);

// Lines out of a byte stream, whatever the TCP chunks: '\r' is dropped, a line longer than LANCAP_FRAME_MAX is
// thrown away up to its newline and reported once as LINE_TOO_LONG.
class LancapLines {
 public:
  enum Got : uint8_t { NOTHING, LINE, LINE_TOO_LONG };
  Got feed(char ch);
  const char* line() const { return buf_; }   // valid after LINE, until the next feed
  void reset() { len_ = 0; skipping_ = false; }
 private:
  char buf_[LANCAP_FRAME_MAX + 1];
  size_t len_ = 0;
  bool skipping_ = false;
};

// Video records: length(4 BE: seq + ct + tag) seq(4 BE) ct tag(16); tag = HMAC(kmac, "VID|" seq ct)[:16],
// keystream block b = HMAC(kenc, 'V' seq b). LANcap's own limit for a record is 70000 bytes.
constexpr uint32_t LANCAP_VIDEO_RECORD_MAX = 70000;
// The 8-byte head -> ciphertext length. false: a length no record can have (the link must drop).
bool lancapVideoHead(const uint8_t head[8], uint32_t& ctLen, uint32_t& seq);
// Tag and keystream come from the caller (the panel keeps one keyed HMAC context per session for speed).
struct LancapVideoCrypto {
  void* ctx;
  void (*tag)(void* ctx, uint32_t seq, const uint8_t* ct, size_t n, uint8_t out[32]);
  void (*keystream)(void* ctx, uint32_t seq, uint32_t block, uint8_t out[32]);
};
// Checks the tag (rec + n holds it), then decrypts rec[0..n) in place. false: bad tag (the link must drop).
bool lancapVideoOpen(uint8_t* rec, size_t n, uint32_t seq, const LancapVideoCrypto& c);
// The keystream input for block b of record seq: 'V' seq(4 BE) b(4 BE).
void lancapVideoBlockInput(uint32_t seq, uint32_t block, uint8_t in[9]);

// RS485 bus through LANcap (LANcap/ebyte/WALLPAD_PROXY.md 7.4), when CAPS lists "rs": the panel sends RS|SUB|1 and gets
//   RS|S|<up|quiet|down|off>|<packets>|<dropped bytes>|<tx 0|1>     on RS|SUB, on a change, every 30 s
//   RS|P|<query hex>|<reply hex or ->                               a wallpad packet and the device's reply, checksums included
// Commands: RS|C|<id 1-8 digits>|<body hex, no checksum> -> RS|R|<id>|ok|<reply hex> or RS|R|<id>|fail|<reason>
// (LANcap does the timing, retries and pacing, and checks the body against the approved commands again).
constexpr int LANCAP_RS_PACKET_MAX = 24;
enum LancapRsState : uint8_t { RS_OFF, RS_DOWN, RS_QUIET, RS_UP };
bool lancapCapsHas(const char* capsLine, const char* name);   // CAPS|1|a,b,c
// false: not an RS|P line or a packet that is not one (hex, length, header byte, checksum). rn = 0: no reply ("-").
bool lancapRsPair(const char* line, uint8_t* q, int& qn, uint8_t* r, int& rn);
bool lancapRsStatus(const char* line, LancapRsState& state, uint32_t& packets, uint32_t& dropped, bool& tx);
bool lancapRsResult(const char* line, uint32_t& id, bool& ok, char* why, size_t cap);
// "RS|C|<id>|<hex>" (no newline) -> length, 0 if it does not fit or the body is not a command body.
size_t lancapRsCommand(uint32_t id, const uint8_t* body, size_t n, char* out, size_t cap);
