#!/bin/bash
# Make relay/ringback.h: the ring sound the broker sends to the lobby station while a call is not answered yet
# (INTERCOM_RELAY.md §12.5). The melody is relay/make_ring.py's (the pads play the same, from its 48 kHz master),
# here at 8 kHz as G.723.1 6.3 kbit/s frames of 24 bytes (30 ms), the codec the wallpad uses; one cycle, sent over
# and over. Needs python3 and ffmpeg (its g723_1 encoder).
# Run: bash relay/make-ringback.sh [PREVIEW.wav]   (in WSL or Linux; PREVIEW: the sound as the station decodes it)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
python3 "$HERE/make_ring.py" "$T/ring8k.wav" 8000 >/dev/null
ffmpeg -v error -i "$T/ring8k.wav" -ac 1 -ar 8000 -c:a g723_1 -b:a 6300 -f g723_1 "$T/ring.bit"
[ -n "${1:-}" ] && ffmpeg -v error -y -f g723_1 -i "$T/ring.bit" "$1"
python3 - "$T/ring.bit" "$HERE/ringback.h" <<'PY'
import sys
d = open(sys.argv[1], "rb").read()
assert len(d) % 24 == 0 and all(d[i] & 3 == 0 for i in range(0, len(d), 24)), "not 24-byte 6.3k frames"
n = len(d) // 24
with open(sys.argv[2], "w", newline="\n") as f:
    f.write("/* made by relay/make-ringback.sh from relay/make_ring.py: the ring melody, G.723.1 6.3k (24 B per 30 ms) */\n")
    f.write("#define RINGBACK_FRAMES %d\n" % n)
    f.write("static const unsigned char ringback[RINGBACK_FRAMES][24] = {\n")
    for i in range(n):
        f.write("\t{" + ",".join("0x%02x" % b for b in d[i * 24:i * 24 + 24]) + "},\n")
    f.write("};\n")
print("ringback.h:", n, "frames")
PY
