#!/bin/bash
# Test the lobby door call alerts, the video relay and the car alert of lancap-events (stage 1, receive only, 2026-12-07)
# on the build host without the board (network namespaces).
#
#   [ic_srv] srv0 ──veth── wan0 [ic_box: lancap-bridge + lancap-events] lan0 ──veth── wp0 [ic_wp]
#   fake lobby door station 10.99.0.163, fake car server 10.99.0.1          fake wallpad 10.99.0.2 (tcp 1720, 7001)
# Test numbers only ("101*9003#"): no real building, station or plate data.
# Checks:
#   1. SETUP split over two TCP segments -> RING|1 (INTERCOM_DOORS=9003:1), DOOR|ring|9003, v2 ST|door|ring,9003;
#      the building number never appears in the log or the panel lines;
#   2. H.263 pictures (RFC 2190, packets split inside a byte, ignored bits filled with garbage, audio packets mixed in,
#      one packet lost) reach a viewer bit-exact, the damaged picture is not sent, the first one is intra;
#   3. a viewer that connects mid-call gets the call (S) and starts with the intra picture;
#   4. INFORMATION "CONNECT" from the wallpad -> DOOR|talk|9003|wallpad and the video ends (E) for the viewers: pictures
#      sent after that never reach them; INFORMATION "OPEN" -> DOOR|open; RELEASE COMPLETE -> DOOR|end, door idle;
#   5. car alert on port 7001 -> CAR|in|18:32|4684 once (a repeated alert within 10 min is not passed on twice),
#      v2 ST|car|in,2026-12-07T18:32,4684;
#   6. a viewer with a wrong key is refused; the box sends nothing on either wired port (no frame with a box MAC).
# Namespaces ic_* (not lc_*): it can run beside the other netns tests. /run/lancap-poll-filter is shared with them.
# Run: sudo scripts/test-intercom-netns.sh     (needs iproute2 with tc, tcpdump, perl with Digest::SHA, python3)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
for t in ip tc tcpdump perl python3; do command -v $t >/dev/null || { echo "missing: $t" >&2; exit 1; }; done

T="$(mktemp -d)"
PIDS=()
RC=0
fail() { echo "FAIL $*"; RC=1; }
pass() { echo "PASS $*"; }
cleanup() {
	for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
	wait 2>/dev/null || true
	for n in ic_srv ic_wp ic_box; do ip netns del $n 2>/dev/null || true; done
	rm -rf "$T"
}
trap cleanup EXIT
for n in ic_srv ic_wp ic_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
ip link add srv0 netns ic_srv type veth peer name wan0 netns ic_box
ip link add wp0 netns ic_wp type veth peer name lan0 netns ic_box
ip -n ic_srv addr add 10.99.0.1/24 dev srv0; ip -n ic_srv addr add 10.99.0.163/24 dev srv0; ip -n ic_srv link set srv0 up
ip -n ic_wp addr add 10.99.0.2/24 dev wp0; ip -n ic_wp link set wp0 up

cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
ELEV_POLL=0
INTERCOM_DOORS=9003:1
LEARN_FILE=$T/learned.conf
LEARN_REMOUNT=0
SETTINGS_FILE=$T/settings.conf
CTL_SOCKET=$T/ctl.sock
EOF
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
echo 'PANEL_KEY=ff112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/wrong.env"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_LOCAL_CONF="$T/none.conf" LANCAP_SIDES="$T/sides"

# fake wallpad: answers SETUP with Q.931 CONNECT at once (as the real one), then on cue the text commands
cat > "$T/wallpad.py" <<'EOF'
import os, socket, sys, threading, time
T = sys.argv[1]
tpkt = lambda m: bytes([3, 0]) + (len(m) + 4).to_bytes(2, "big") + m
def info(text):   # INFORMATION from the wallpad, the text inside the user-user element (as seen on the wire)
    uu = bytes.fromhex("05348006000891") + bytes([0x10, len(text)]) + text.encode() + bytes.fromhex("06800180")
    return tpkt(bytes.fromhex("0802f5277b7e") + len(uu).to_bytes(2, "big") + uu)
def wait(name):
    while not os.path.exists(f"{T}/{name}"): time.sleep(0.05)
def car():
    s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("10.99.0.2", 7001)); s.listen(4)
    while True:
        c, _ = s.accept(); c.recv(64); c.close()
threading.Thread(target=car, daemon=True).start()
u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.bind(("10.99.0.2", 40002))   # RTP sink
u2 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u2.bind(("10.99.0.2", 40000))
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("10.99.0.2", 1720)); s.listen(2)
open(f"{T}/wp_ready", "w").close()
c, _ = s.accept(); c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
buf = b""
while len(buf) < 4 or len(buf) < int.from_bytes(buf[2:4], "big"): buf += c.recv(4096)
c.sendall(tpkt(bytes.fromhex("0802f527077e0003052200")))   # Q.931 CONNECT (video starts while it rings)
wait("pics_done"); c.sendall(info("CONNECT")); time.sleep(1); open(f"{T}/answered", "w").close()
wait("late_done"); c.sendall(info("OPEN")); time.sleep(1); open(f"{T}/opened", "w").close()
c.settimeout(10)
try:
    while c.recv(4096): pass
except OSError: pass
time.sleep(60)   # the car port stays open
EOF

# fake lobby door station: SETUP (split in two segments), H.263 pictures over RTP, RELEASE COMPLETE
cat > "$T/lobby.py" <<'EOF'
import hashlib, os, random, socket, struct, sys, time
T = sys.argv[1]
random.seed(7)
tpkt = lambda m: bytes([3, 0]) + (len(m) + 4).to_bytes(2, "big") + m
def wait(name):
    while not os.path.exists(f"{T}/{name}"): time.sleep(0.05)
def picture(n, intra):   # PSC, TR, PTYPE (QCIF, intra/inter), then random bits; a whole number of bytes
    bits = "0000000000000000100000" + format(n & 255, "08b") + "10" + "000" + "010" + ("0" if intra else "1")
    bits += "".join(random.choice("01") for _ in range(8 * random.randint(300, 2500) - len(bits) % 8))
    return int(bits, 2).to_bytes(len(bits) // 8, "big"), len(bits)
seq, rts = {34: 1000, 4: 5000}, 90000   # one sequence counter per stream (video, audio)
def rtp(payload, mark, pt=34):
    seq[pt] += 1
    return struct.pack(">BBHII", 0x80, (0x80 if mark else 0) | pt, seq[pt] & 0xffff, rts, 0x1234 + pt) + payload
def packets(pic, nbits):   # RFC 2190 mode A, cut at bit positions inside bytes; ignored bits are garbage
    cuts = [0]
    while cuts[-1] + 3000 < nbits: cuts.append(cuts[-1] + random.randint(1500, 3000))
    cuts.append(nbits)
    out = []
    for a, b in zip(cuts, cuts[1:]):
        sbit, ebit = a % 8, (8 - b % 8) % 8
        d = bytearray(pic[a // 8:(b + 7) // 8])
        if sbit: d[0] = (d[0] & (0xff >> sbit)) | (random.randrange(256) & ~(0xff >> sbit) & 0xff)
        if ebit: d[-1] = (d[-1] & ((0xff << ebit) & 0xff)) | random.randrange(1 << ebit)
        out.append(bytes([(sbit << 3) | ebit, 0x40, 0, 0]) + bytes(d))
    return out
u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.bind(("10.99.0.163", 40002))
def send_pics(first, count, lose=None, log=None):
    global rts
    for n in range(first, first + count):
        pic, nb = picture(n, n % 10 == 0)
        ps = packets(pic, nb)
        for i, p in enumerate(ps):
            if lose == n and i == 1 and len(ps) > 2: continue   # one packet lost: this picture must not be shown
            u.sendto(rtp(p, i == len(ps) - 1), ("10.99.0.2", 40002))
            u.sendto(rtp(os.urandom(24), False, 4), ("10.99.0.2", 40000))   # G.723.1 audio: ignored
            time.sleep(0.002)
        if log and lose != n: log.write(f"{n} {'I' if n % 10 == 0 else 'P'} {len(pic)} {hashlib.sha256(pic).hexdigest()[:16]}\n"); log.flush()
        rts += 3003
        time.sleep(0.08)
while not os.path.exists(f"{T}/wp_ready"): time.sleep(0.05)
s = socket.socket(); s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1); s.bind(("10.99.0.163", 8721))
s.connect(("10.99.0.2", 1720))
cpn = b"101*9003#"; called = b"101*0101#"
setup = tpkt(bytes.fromhex("08027527050404038818886c") + bytes([len(cpn) + 1, 0x81]) + cpn + b"\x70" + bytes([len(called) + 1, 0x81])
             + called + bytes.fromhex("7e0003052000"))
s.sendall(setup[:20]); time.sleep(0.3); s.sendall(setup[20:])   # two TCP segments
s.recv(4096)   # the wallpad's Q.931 CONNECT
time.sleep(1.5)  # the video capture starts at the ring
with open(f"{T}/sent.txt", "w") as log:
    send_pics(0, 9, lose=4, log=log)
    open(f"{T}/half", "w").close(); time.sleep(1.5)   # the second viewer connects now
    send_pics(9, 6, log=log)
time.sleep(1)   # the last pictures are read before the answer stops the video
open(f"{T}/pics_done", "w").close()
wait("answered")
send_pics(15, 5)   # after the answer on the wallpad: must not reach the panels
open(f"{T}/late_done", "w").close()
wait("opened")
s.sendall(tpkt(bytes.fromhex("080275275a08028090")))   # RELEASE COMPLETE
time.sleep(0.5); s.close()
EOF

cat > "$T/car.py" <<'EOF'
import socket, time
m = bytes.fromhex("00000000021201010014000002000001") + b"2026120718324684"
for i in range(2):   # the same alert twice (a retransmission or a repeat): passed on once
    s = socket.socket(); s.bind(("10.99.0.1", 0)); s.connect(("10.99.0.2", 7001)); s.sendall(m); time.sleep(0.3); s.close()
    time.sleep(0.5)
EOF

ip netns exec ic_box sh "$SBIN/lancap-bridge" start
# LANCAP_TEST_RELAY=1: the same test with lancap-relay forwarding instead of the kernel bridge (WALLPAD_PROXY.md)
if [ "${LANCAP_TEST_RELAY:-0}" = 1 ]; then
	# broker links on (as on the board): lancap-events reads the relay's state file from the same config
	printf 'WIRE_RELAY=1\nRELAY_STATE=%s\n' "$T/relay.state" >> "${LANCAP_CONF:-$T/lancap.conf}"
	# veth leaves TCP/UDP checksums to the NIC; a packet socket would forward them unfinished (real NICs finish them)
	ip netns exec ic_srv ethtool -K srv0 tx off >/dev/null; ip netns exec ic_wp ethtool -K wp0 tx off >/dev/null
	ip netns exec ic_box env LANCAP_CONF="${LANCAP_CONF:-$T/lancap.conf}" LANCAP_RELAY_BIN="$HERE/work/relay-build/lancap-relay-host" sh "$SBIN/lancap-relay-run" >"$T/relay.log" 2>&1 & PIDS+=($!)
	for i in $(seq 50); do grep -q forwarding "$T/relay.log" && break; sleep 0.1; done
	grep -q forwarding "$T/relay.log" && echo "(lancap-relay forwards instead of the bridge)" || { echo "FAIL lancap-relay did not start: $(cat "$T/relay.log")"; RC=1; }
fi
BOX_MACS=$(for i in lan0 wan0 br0; do ip -n ic_box -br link show $i 2>/dev/null | awk '{print $3}'; done)
ip netns exec ic_wp tcpdump -n -e -i wp0 -U -l >"$T/wp.txt" 2>/dev/null & PIDS+=($!)
ip netns exec ic_srv tcpdump -n -e -i srv0 -U -l >"$T/srv.txt" 2>/dev/null & PIDS+=($!)
sleep 1
ip netns exec ic_box ${EVENTS_CMD:-perl $SBIN/lancap-events} >"$T/ev.log" 2>&1 & PIDS+=($!)
sleep 2
ip netns exec ic_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 >"$T/pad1.txt" 2>&1 & PIDS+=($!)
ip netns exec ic_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.2 --bind 127.0.0.2 --send 'SUB@0.5' >"$T/pad2.txt" 2>&1 & PIDS+=($!)
ip netns exec ic_box python3 "$HERE/tests/fake_viewer.py" --connect 127.0.0.1 --hashes --seconds 40 >"$T/va.txt" 2>&1 & PIDS+=($!)
ip netns exec ic_box python3 "$HERE/tests/fake_viewer.py" --connect 127.0.0.1 --bind 127.0.0.3 --keyfile "$T/wrong.env" --seconds 5 >"$T/vbad.txt" 2>&1 & PIDS+=($!)
sleep 2

echo "== call"
ip netns exec ic_wp python3 "$T/wallpad.py" "$T" >"$T/wp.log" 2>&1 & WPP=$!; PIDS+=($WPP)
ip netns exec ic_srv python3 "$T/lobby.py" "$T" >"$T/lobby.log" 2>&1 & LOB=$!; PIDS+=($LOB)
while [ ! -e "$T/half" ]; do sleep 0.1; done
ip netns exec ic_box python3 "$HERE/tests/fake_viewer.py" --connect 127.0.0.1 --bind 127.0.0.2 --hashes --seconds 30 >"$T/vb.txt" 2>&1 & PIDS+=($!)
wait $LOB || fail "lobby script failed: $(cat "$T/lobby.log")"
sleep 2
echo "== car"
ip netns exec ic_srv python3 "$T/car.py" || fail "car script failed"
sleep 2

set +e +o pipefail   # the checks below report, they do not stop the script
got() { grep -c -- "seq [0-9]*: $1\(|[0-9]*\)\{0,1\}\$" "$T/$2" || true; }   # the call's id may follow DOOR lines
[ "$(got 'RING|1' pad1.txt)" = 1 ] && pass "RING|1 for station 9003" || fail "RING|1 count $(got 'RING|1' pad1.txt)"
[ "$(got 'DOOR|ring|9003' pad1.txt)" = 1 ] && pass "DOOR|ring|9003" || fail "no DOOR|ring|9003"
grep -q 'seq [0-9]*: ST|door|ring,9003|' "$T/pad2.txt" && pass "v2 ST|door|ring,9003" || fail "no v2 ring"
if grep -q '101\*\|101\b' "$T/ev.log" "$T/pad1.txt" "$T/pad2.txt"; then fail "building number appears"; else pass "building number never shown"; fi

# pictures: what the caller sent before the answer (damaged one left out) == what the viewer got, in order
awk '{print $4}' "$T/sent.txt" > "$T/sent.h"
grep -o 'picture [IP] ts [0-9]* [0-9]* B [0-9a-f]*' "$T/va.txt" | awk '{print $7}' > "$T/va.h"
cmp -s "$T/sent.h" "$T/va.h" && pass "viewer A got all $(wc -l <"$T/va.h") whole pictures bit-exact, damaged one left out" ||
	{ fail "viewer A pictures differ"; diff "$T/sent.h" "$T/va.h" | head; }
[ "$(grep -o 'picture [IP]' "$T/va.txt" | head -1)" = "picture I" ] && pass "first picture is intra" || fail "first picture not intra"
grep -q ' S 9003$' "$T/vb.txt" && pass "late viewer told about the call" || fail "late viewer got no S"
[ "$(grep -o 'picture [IP]' "$T/vb.txt" | head -1)" = "picture I" ] && pass "late viewer starts with an intra picture" || fail "late viewer first picture not intra"
tail -n +1 "$T/sent.h" | tail -n 6 > "$T/last6.h"; grep -o 'picture [IP] ts [0-9]* [0-9]* B [0-9a-f]*' "$T/vb.txt" | awk '{print $7}' | tail -n 6 > "$T/vb6.h"
cmp -s "$T/last6.h" "$T/vb6.h" && pass "late viewer got the live pictures too" || fail "late viewer live pictures differ"
grep -q ' E answered on the wallpad$' "$T/va.txt" && pass "video ended for the panels when the wallpad answered" || fail "no E for the answer"
[ "$(grep -c 'picture ' "$T/va.txt")" = "$(wc -l <"$T/sent.h")" ] && pass "no picture after the answer" || fail "pictures after the answer reached a viewer"
[ "$(got 'DOOR|talk|9003|wallpad' pad1.txt)" = 1 ] && pass "DOOR|talk|9003|wallpad" || fail "no talk"
[ "$(got 'DOOR|open|9003|wallpad' pad1.txt)" = 1 ] && pass "DOOR|open|9003|wallpad" || fail "no open"
[ "$(got 'DOOR|end|9003' pad1.txt)" = 1 ] && pass "DOOR|end|9003" || fail "no end"
grep -q 'seq [0-9]*: ST|door|idle|' "$T/pad2.txt" && pass "v2 door idle at the end" || fail "v2 door not idle"
grep -q 'released by the caller' "$T/ev.log" && pass "end from RELEASE COMPLETE" || fail "end reason: $(grep 'door: call' "$T/ev.log" | tail -1)"

[ "$(got 'CAR|in|18:32|4684' pad1.txt)" = 1 ] && pass "CAR|in|18:32|4684 once" || fail "CAR count $(got 'CAR|in|18:32|4684' pad1.txt)"
grep -q 'seq [0-9]*: ST|car|in,2026-12-07T18:32,4684|' "$T/pad2.txt" && pass "v2 ST|car" || fail "no v2 car"

grep -q 'refused' "$T/vbad.txt" && pass "viewer with a wrong key refused" || fail "wrong-key viewer: $(cat "$T/vbad.txt")"
N=0; for m in $BOX_MACS; do N=$((N + $(grep -c "^[0-9:.]* $m >" "$T/wp.txt" "$T/srv.txt" | awk -F: '{s+=$2} END {print s+0}'))); done
[ "$N" = 0 ] && pass "no frame with a box MAC on either wired port" || fail "$N frames with a box MAC"
grep -q 'Use of uninitialized\|line [0-9]*\.$' "$T/ev.log" && fail "perl warnings: $(grep -m3 'line [0-9]' "$T/ev.log")" || pass "no perl warnings"

[ $RC = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; echo "--- ev.log"; cat "$T/ev.log"; echo "--- va"; head -40 "$T/va.txt"; echo "--- vb"; head -20 "$T/vb.txt"; echo "--- pad1"; cat "$T/pad1.txt"; }
exit $RC
