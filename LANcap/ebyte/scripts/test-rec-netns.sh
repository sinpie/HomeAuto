#!/bin/bash
# Calls recorded on the board (events/rec.c, WALLPAD_PROXY.md 7.5) on the build host, network namespaces as in
# test-intercom-netns.sh (rc_* instead of rc_*; REC_DEV=none: a plain directory stands for the partition).
# A call: pictures while it rings, the wallpad answers (the pads' live video ends there), more pictures and both
# voices follow, the door opens, the call ends. Checks:
#   1. REC|S|ok to a pad after CAPS; the DOOR lines carry the call's id as their last field;
#   2. the file holds every whole picture of the call bit-exact (before AND after the answer), the caller's voice and
#      the wallpad's voice; REC|N at the end with the flags v a b w o;
#   3. REC|LIST pages; a viewer plays it from the start (R, pictures in order with a 90 kHz clock that starts at 0,
#      A and B records, Zend), in the time the call took; seeks (R names the INTRA picture it starts from);
#      thumbnails (T: one INTRA picture, Zthumb; several in a row); X stops; an unknown id is Zgone;
#   4. a second call while a recording plays: Zcall, then the live call; playing the one being made: Zbusy;
#   5. REC|DEL removes it for every pad; REC_KEEP_MB: the oldest recording goes when room is needed;
#   6. a file cut off by a power cut (head still "running") is listed with what its records say;
#   7. the box sends nothing on either wired port.
# Run: sudo scripts/test-rec-netns.sh     (EVENTS_CMD = the C lancap-events; the Perl daemon has no recordings)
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
	for n in rc_srv rc_wp rc_box; do ip netns del $n 2>/dev/null || true; done
	umount "$T/rec" 2>/dev/null || true
	rm -rf "$T"
}
trap cleanup EXIT
for n in rc_srv rc_wp rc_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
ip link add srv0 netns rc_srv type veth peer name wan0 netns rc_box
ip link add wp0 netns rc_wp type veth peer name lan0 netns rc_box
ip -n rc_srv addr add 10.99.0.1/24 dev srv0; ip -n rc_srv addr add 10.99.0.163/24 dev srv0; ip -n rc_srv link set srv0 up
ip -n rc_wp addr add 10.99.0.2/24 dev wp0; ip -n rc_wp link set wp0 up

mkdir -p "$T/rec"
mount -t tmpfs -o size=8m tmpfs "$T/rec"
cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
ELEV_POLL=0
INTERCOM_DOORS=9003:1
LEARN_FILE=$T/learned.conf
LEARN_REMOUNT=0
SETTINGS_FILE=$T/settings.conf
CTL_SOCKET=$T/ctl.sock
REC=1
REC_DEV=none
REC_DIR=$T/rec
REC_KEEP_MB=6
EOF
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_LOCAL_CONF="$T/none.conf" LANCAP_SIDES="$T/sides"

# the file format, written and read by the test itself
cat > "$T/lcr.py" <<'EOF'
import hashlib, struct, sys
def make(path, rid, station, flags, ms, recs):   # recs: (kind, ms, payload)
    with open(path, "wb") as f:
        f.write(b"LCR1" + struct.pack("<IQ", 1, rid) + station.encode().ljust(16, b"\0") + struct.pack("<IIIII", ms, flags, 0, 0, 0) + bytes(12))
        for k, t, d in recs: f.write(k + struct.pack("<I", len(d))[:3] + struct.pack("<I", t) + d)
def dump(path):
    b = open(path, "rb").read()
    assert b[:4] == b"LCR1" and len(b) >= 64
    rid, = struct.unpack("<Q", b[8:16]); ms, flags, np, na, nb = struct.unpack("<IIIII", b[32:52])
    print(f"head id {rid} station {b[16:32].rstrip(bytes(1)).decode()} ms {ms} flags {flags} pictures {np} a {na} b {nb}")
    pos, last = 64, 0
    while pos + 8 <= len(b):
        k = b[pos:pos + 1]; ln = int.from_bytes(b[pos + 1:pos + 4], "little"); t, = struct.unpack("<I", b[pos + 4:pos + 8]); d = b[pos + 8:pos + 8 + ln]
        assert len(d) == ln and t >= last, "bad record"; last = t
        if k == b"F": print(f"F {t} {'I' if d[0] else 'P'} {hashlib.sha256(d[5:]).hexdigest()[:16]}")
        else: print(f"{k.decode()} {t} {d[:8].hex()}")
        pos += 8 + ln
    assert pos == len(b), "bytes left over"
if sys.argv[1] == "dump": dump(sys.argv[2])
elif sys.argv[1] == "old":   # two old recordings of 1.5 MB each; the second never got its head finished (power cut)
    big = [(b"A", i * 30, bytes([0]) + b"OLD%05d" % i + bytes(1016)) for i in range(1465)]
    make(sys.argv[2] + "/1000.lcr", 1000, "9001", 2, 43950, big)
    make(sys.argv[2] + "/1001.lcr", 1001, "9002", 64, 0, [(b"A", i * 30, bytes([0]) + b"CUT%05d" % i + bytes(1016)) for i in range(134)]
         + [(b"A", 4020, bytes(1024))] * 0)
    with open(sys.argv[2] + "/1001.lcr", "ab") as f: f.write(b"A" + bytes([0, 4, 0]) + struct.pack("<I", 9999) + b"half a record")
    open(sys.argv[2] + "/1001.pad", "wb").write(bytes(1400 * 1024))   # not a recording: left alone, it only takes room
EOF
python3 "$T/lcr.py" old "$T/rec"

# fake wallpad: two calls; the first is answered on it (its voice follows), then the door is opened
cat > "$T/wallpad.py" <<'EOF'
import os, socket, struct, sys, threading, time
T = sys.argv[1]
tpkt = lambda m: bytes([3, 0]) + (len(m) + 4).to_bytes(2, "big") + m
def info(text):
    uu = bytes.fromhex("05348006000891") + bytes([0x10, len(text)]) + text.encode() + bytes.fromhex("06800180")
    return tpkt(bytes.fromhex("0802f5277b7e") + len(uu).to_bytes(2, "big") + uu)
def wait(name):
    while not os.path.exists(f"{T}/{name}"): time.sleep(0.05)
u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.bind(("10.99.0.2", 40002))   # RTP sinks
u2 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u2.bind(("10.99.0.2", 40000))
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("10.99.0.2", 1720)); s.listen(2)
open(f"{T}/wp_ready", "w").close()
for call in (1, 2):
    c, _ = s.accept(); c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    buf = b""
    while len(buf) < 4 or len(buf) < int.from_bytes(buf[2:4], "big"): buf += c.recv(4096)
    c.sendall(tpkt(bytes.fromhex("0802f527077e0003052200")))   # Q.931 CONNECT (video starts while it rings)
    if call == 1:
        wait("pics_done"); c.sendall(info("CONNECT")); time.sleep(1); open(f"{T}/answered", "w").close()
        for i in range(20):   # the wallpad's voice to the caller (G.723.1, 24-byte frames)
            u2.sendto(struct.pack(">BBHII", 0x80, 4, 700 + i, 240 * i, 0x77) + bytes([0]) + b"WP%03d" % i + bytes(18), ("10.99.0.163", 40000))
            time.sleep(0.03)
        wait("late_done"); c.sendall(info("OPEN")); time.sleep(1); open(f"{T}/opened", "w").close()
    c.settimeout(20)
    try:
        while c.recv(4096): pass
    except OSError: pass
    c.close()
EOF

# fake lobby door station
cat > "$T/lobby.py" <<'EOF'
import hashlib, os, random, socket, struct, sys, time
T, CALL = sys.argv[1], int(sys.argv[2])
random.seed(7 + CALL)
tpkt = lambda m: bytes([3, 0]) + (len(m) + 4).to_bytes(2, "big") + m
def wait(name):
    while not os.path.exists(f"{T}/{name}"): time.sleep(0.05)
def picture(n, intra):
    bits = "0000000000000000100000" + format(n & 255, "08b") + "10" + "000" + "010" + ("0" if intra else "1")
    bits += "".join(random.choice("01") for _ in range(8 * random.randint(300, 2500) - len(bits) % 8))
    return int(bits, 2).to_bytes(len(bits) // 8, "big"), len(bits)
seq, rts, na = {34: 1000, 4: 5000}, 90000, 0
def rtp(payload, mark, pt=34):
    seq[pt] += 1
    return struct.pack(">BBHII", 0x80, (0x80 if mark else 0) | pt, seq[pt] & 0xffff, rts, 0x1234 + pt) + payload
def packets(pic, nbits):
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
ua = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); ua.bind(("10.99.0.163", 40000))
def send_pics(first, count, lose=None, log=None):
    global rts, na
    for n in range(first, first + count):
        pic, nb = picture(n, n % 10 == 0)
        ps = packets(pic, nb)
        for i, p in enumerate(ps):
            if lose == n and i == 1 and len(ps) > 2: continue
            u.sendto(rtp(p, i == len(ps) - 1), ("10.99.0.2", 40002))
            time.sleep(0.002)
        ua.sendto(rtp(bytes([0]) + b"CA%04d" % na + bytes(17), False, 4), ("10.99.0.2", 40000)); na += 1   # the caller's voice
        if log and lose != n: log.write(f"{n} {'I' if n % 10 == 0 else 'P'} {len(pic)} {hashlib.sha256(pic).hexdigest()[:16]}\n"); log.flush()
        rts += 3003
        time.sleep(0.08)
while not os.path.exists(f"{T}/wp_ready"): time.sleep(0.05)
s = socket.socket(); s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1); s.bind(("10.99.0.163", 8720 + CALL))
s.connect(("10.99.0.2", 1720))
cpn = b"101*9003#"; called = b"101*0101#"
setup = tpkt(bytes.fromhex("08027527050404038818886c") + bytes([len(cpn) + 1, 0x81]) + cpn + b"\x70" + bytes([len(called) + 1, 0x81])
             + called + bytes.fromhex("7e0003052000"))
s.sendall(setup); s.recv(4096)
time.sleep(1.5)
if CALL == 1:
    with open(f"{T}/sent.txt", "w") as log:
        send_pics(0, 9, lose=4, log=log)
        send_pics(9, 6, log=log)
        time.sleep(1); open(f"{T}/pics_done", "w").close()
        wait("answered")
        send_pics(15, 10, log=log)   # after the answer on the wallpad: recorded, not shown on the pads
    open(f"{T}/late_done", "w").close()
    wait("opened")
else:
    send_pics(100, 12)
    wait("call2_end")
s.sendall(tpkt(bytes.fromhex("080275275a08028090")))   # RELEASE COMPLETE
time.sleep(0.5); s.close()
EOF

ip netns exec rc_box sh "$SBIN/lancap-bridge" start
BOX_MACS=$(for i in lan0 wan0 br0; do ip -n rc_box -br link show $i 2>/dev/null | awk '{print $3}'; done)
ip netns exec rc_wp tcpdump -n -e -i wp0 -U -l >"$T/wp.txt" 2>/dev/null & PIDS+=($!)
ip netns exec rc_srv tcpdump -n -e -i srv0 -U -l >"$T/srv.txt" 2>/dev/null & PIDS+=($!)
sleep 1
ip netns exec rc_box ${EVENTS_CMD:?the C lancap-events} >"$T/ev.log" 2>&1 & EVP=$!; PIDS+=($EVP)
sleep 2
: > "$T/cmd1"; : > "$T/cmd2"
ip netns exec rc_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 --cmdfile "$T/cmd1" >"$T/pad1.txt" 2>&1 & PIDS+=($!)
ip netns exec rc_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.2 --bind 127.0.0.2 --cmdfile "$T/cmd2" >"$T/pad2.txt" 2>&1 & PIDS+=($!)
ip netns exec rc_box python3 "$HERE/tests/fake_viewer.py" --connect 127.0.0.1 --hashes --seconds 25 >"$T/va.txt" 2>&1 & PIDS+=($!)
sleep 2
V() { ip netns exec rc_box python3 "$HERE/tests/fake_viewer.py" --connect 127.0.0.1 --bind "$1" --hashes --seconds "$2" --send "$3"; }
line() { grep -o "seq [0-9]*: $1.*" "$T/$2" | sed 's/^seq [0-9]*: //'; }

echo "== call 1"
ip netns exec rc_wp python3 "$T/wallpad.py" "$T" >"$T/wp.log" 2>&1 & PIDS+=($!)
T0=$(date +%s.%N)
ip netns exec rc_srv python3 "$T/lobby.py" "$T" 1 >"$T/lobby.log" 2>&1 || { echo "FAIL lobby script: $(cat "$T/lobby.log")"; RC=1; }
sleep 2
set +e +o pipefail
ID=$(line 'REC|N|' pad1.txt | head -1 | cut -d'|' -f3)
echo "(recording id: ${ID:+found})"
line 'REC|S|' pad1.txt | head -1 | grep -q '^REC|S|ok|2|' && pass "REC|S|ok with the two old recordings after CAPS" || fail "REC|S: $(line 'REC|S|' pad1.txt | head -2)"
[ -n "$ID" ] && [ "$(line 'DOOR|ring|' pad1.txt | head -1)" = "DOOR|ring|9003|$ID" ] && pass "DOOR|ring carries the call's id last" || fail "ring: $(line 'DOOR|ring|' pad1.txt)"
[ "$(line 'DOOR|talk|' pad1.txt | head -1)" = "DOOR|talk|9003|wallpad|$ID" ] && [ "$(line 'DOOR|open|' pad1.txt | head -1)" = "DOOR|open|9003|wallpad|$ID" ] &&
	[ "$(line 'DOOR|end|' pad1.txt | head -1)" = "DOOR|end|9003|$ID" ] && pass "talk, open and end too" || fail "DOOR lines: $(line 'DOOR|' pad1.txt | tr '\n' ' ')"
line 'REC|D|' pad1.txt | grep -q '^REC|D|1000|ok$' && [ ! -e "$T/rec/1000.lcr" ] && [ -e "$T/rec/1001.lcr" ] && pass "the oldest recording went to make room (REC_KEEP_MB), the next one stayed" ||
	fail "room: $(line 'REC|D|' pad1.txt) $(ls "$T/rec")"
N1=$(line 'REC|N|' pad1.txt | head -1)
echo "$N1" | grep -q "^REC|N|$ID|[0-9]*|9003|[0-9]*|vabwo|1f\$" && pass "REC|N at the end: pictures, both voices, answered on the wallpad, door opened" || fail "REC|N: $N1"
DUR=$(echo "$N1" | cut -d'|' -f4)
python3 "$T/lcr.py" dump "$T/rec/$ID.lcr" > "$T/dump.txt" 2>&1 || fail "the file does not parse: $(tail -2 "$T/dump.txt")"
awk '{print $4}' "$T/sent.txt" > "$T/sent.h"; awk '$1 == "F" {print $4}' "$T/dump.txt" > "$T/file.h"
cmp -s "$T/sent.h" "$T/file.h" && [ "$(wc -l <"$T/file.h")" = 24 ] && pass "the file holds all 24 whole pictures bit-exact, before and after the answer" ||
	{ fail "pictures in the file differ"; diff "$T/sent.h" "$T/file.h" | head -5; }
[ "$(grep -c 'picture ' "$T/va.txt")" = 14 ] && grep -q ' E answered on the wallpad$' "$T/va.txt" && pass "the live video still ends for the pads at the wallpad's answer (14 pictures)" ||
	fail "live viewer: $(grep -c 'picture ' "$T/va.txt") pictures, $(grep ' E ' "$T/va.txt")"
[ "$(grep -c '^A ' "$T/dump.txt")" = 25 ] && grep -q "^A [0-9]* 00$(printf 'CA0000' | od -An -tx1 | tr -d ' \n')" "$T/dump.txt" && pass "the caller's voice: 25 packets as they came" ||
	fail "caller voice: $(grep -c '^A ' "$T/dump.txt")"
[ "$(grep -c '^B ' "$T/dump.txt")" = 20 ] && grep -q "^B [0-9]* 00$(printf 'WP000' | od -An -tx1 | tr -d ' \n')" "$T/dump.txt" && pass "the wallpad's voice: 20 packets as they came" ||
	fail "wallpad voice: $(grep -c '^B ' "$T/dump.txt")"
grep -q "^head id $ID station 9003 ms [0-9]* flags 55 pictures 24 a 25 b 20\$" "$T/dump.txt" && pass "the head is finished (not running, counts right)" || fail "head: $(head -1 "$T/dump.txt")"

echo "== list"
echo 'REC|LIST|0|5' >> "$T/cmd1"; sleep 0.7
[ "$(line 'REC|L|' pad1.txt | cut -d'|' -f3 | tr '\n' ' ')" = "$ID 1001 " ] && [ "$(line 'REC|LEND|' pad1.txt | tail -1)" = "REC|LEND|2|0" ] && pass "REC|LIST: newest first, then the end" ||
	fail "list: $(line 'REC|L' pad1.txt | tr '\n' ' ')"
line 'REC|L|1001|' pad1.txt | grep -q '^REC|L|1001|4|9002|[0-9]*|a|other$' && pass "a file cut off by a power cut is listed with what its records say (4 s, voice)" || fail "cut file: $(line 'REC|L|1001|' pad1.txt)"
echo 'REC|LIST|0|1' >> "$T/cmd2"; sleep 0.5; echo "REC|LIST|$ID|5" >> "$T/cmd2"; sleep 0.7
[ "$(line 'REC|L' pad2.txt | cut -d'|' -f2,3 | tr '\n' ' ')" = "L|$ID LEND|1 L|1001 LEND|1 " ] && [ "$(line 'REC|LEND|' pad2.txt | head -1)" = "REC|LEND|1|1" ] && pass "pages: one at a time, 'more' told, the next page by id" ||
	fail "pages: $(line 'REC|L' pad2.txt | tr '\n' ' ')"

echo "== play"
P0=$(date +%s.%N)
V 127.0.0.3 $((DUR + 6)) "0.3:P$ID|0" > "$T/vp.txt" 2>&1
grep -q " R $ID|$DUR|9003|[01]\$" "$T/vp.txt" && pass "R names the recording, its length and where it starts" || fail "R: $(grep ' R ' "$T/vp.txt")"
grep -o 'picture [IP] ts [0-9]* [0-9]* B [0-9a-f]*' "$T/vp.txt" | awk '{print $7}' > "$T/vp.h"
cmp -s "$T/sent.h" "$T/vp.h" && pass "played: all 24 pictures in order, bit-exact" || { fail "played pictures differ"; diff "$T/sent.h" "$T/vp.h" | head -5; }
grep -o 'picture [IP] ts [0-9]*' "$T/vp.txt" | awk -v d="$DUR" 'NR == 1 {f = $4} {if ($4 < p) bad = 1; p = $4} END {exit !(f >= 90000 && f < 300000 && !bad && p <= (d + 1) * 90000)}' &&
	pass "their clock is 90 kHz from the recording's start" || fail "clock: $(grep -o 'ts [0-9]*' "$T/vp.txt" | head -2 | tr '\n' ' ') .. $(grep -o 'ts [0-9]*' "$T/vp.txt" | tail -1)"
grep -q 'so far 24 pictures, 25 voice, 20 home voice' "$T/vp.txt" && grep -q ' Z end$' "$T/vp.txt" && pass "both voices come with it (A 25, B 20), then Zend" || fail "end: $(grep 'so far\| Z ' "$T/vp.txt")"
python3 - "$T/vp.txt" "$DUR" <<'EOF' && pass "at the speed of the call" || fail "speed: $(grep ' R \| Z ' "$T/vp.txt")"
import sys, time
sec = lambda l: sum(int(x) * k for x, k in zip(l.split()[0].split(":"), (3600, 60, 1)))
L = open(sys.argv[1]).read().splitlines()
a = [sec(l) for l in L if " R " in l][0]; b = [sec(l) for l in L if " Z end" in l][0]
sys.exit(0 if int(sys.argv[2]) - 4 <= b - a <= int(sys.argv[2]) + 1 else 1)
EOF

echo "== seek, thumbnails, stop"
V 127.0.0.4 9 "0.3:T$ID,0.2:T1001,0.1:T999,0.3:P$ID|3,0.3:T$ID,0.6:X,0.3:P1001|3,0.2:P$ID|99999" > "$T/vs.txt" 2>&1
grep -v 'authenticated\|so far\|voice\|sent ' "$T/vs.txt" | sed 's/^[0-9:]* //' | awk '{print $1, $2}' | tr '\n' ' ' > "$T/vs.seq"
FIRST=$(head -1 "$T/sent.h")
grep -A2 " R $ID|$DUR|9003|" "$T/vs.txt" | head -3 | grep -q "picture I .* $FIRST" && grep -q ' Z thumb$' "$T/vs.txt" && pass "T: the first INTRA picture, then Zthumb" || fail "thumb: $(head -6 "$T/vs.txt")"
[ "$(grep -c ' Z gone$' "$T/vs.txt")" = 3 ] && pass "no picture in it, an unknown id, a start past the day: Zgone" || fail "gone: $(grep ' Z ' "$T/vs.txt" | tr '\n' ' ')"
SEEK=$(grep " R $ID|" "$T/vs.txt" | sed -n 2p | awk -F'|' '{print $4}')
SI=$(grep -A1 " R $ID|$DUR|9003|$SEEK\$" "$T/vs.txt" | tail -1)
[ -n "$SEEK" ] && [ "$SEEK" -le 3 ] && [ "$SEEK" -ge 0 ] && echo "$SI" | grep -q 'picture I ' && pass "P with a start: begins at the INTRA picture before it and says where (second $SEEK)" || fail "seek: R $SEEK, then $SI"
grep -q ' Z busy$' "$T/vs.txt" && pass "T while it plays: Zbusy" || fail "no Zbusy"
grep -q ' Z stop$' "$T/vs.txt" && pass "X: Zstop" || fail "no Zstop"
grep -q ' R 1001|4|9002|3$' "$T/vs.txt" && pass "a recording without pictures plays its voice from the asked second (3)" || fail "voice-only: $(grep ' R 1001' "$T/vs.txt")"

echo "== a call while one plays"
V 127.0.0.5 14 "0.3:P$ID|0,6:P$ID|0,5:P$ID|0" > "$T/vc.txt" 2>&1 & VC=$!
sleep 1.5
ip netns exec rc_srv python3 "$T/lobby.py" "$T" 2 >"$T/lobby2.log" 2>&1 & L2=$!
sleep 6.5; touch "$T/call2_end"; wait $L2; wait $VC
awk '/ Z call$/ {if (!z) z = NR} / S 9003$/ {if (z && !s) s = NR} END {exit !(z && s == z + 1)}' "$T/vc.txt" && pass "the playback ends with Zcall and the call follows (S)" || fail "Zcall: $(grep ' Z \| S ' "$T/vc.txt" | tr '\n' ' ')"
[ "$(grep -c ' Z call$' "$T/vc.txt")" = 2 ] && pass "P during the call: Zcall" || fail "Zcall count $(grep -c ' Z call$' "$T/vc.txt")"
grep -c 'picture ' "$T/vc.txt" | awk '{exit !($1 >= 12)}' && pass "the live pictures of that call reach the viewer" || fail "live pictures: $(grep -c 'picture ' "$T/vc.txt")"
[ "$(grep -c " R $ID|" "$T/vc.txt")" = 2 ] && pass "after the call it plays again" || fail "R count $(grep -c " R $ID|" "$T/vc.txt")"
ID2=$(line 'REC|N|' pad1.txt | sed -n 2p | cut -d'|' -f3)
line 'REC|N|' pad1.txt | sed -n 2p | grep -q "^REC|N|$ID2|[0-9]*|9003|[0-9]*|va|1f\$" && [ "$ID2" != "$ID" ] && pass "the second call is a recording of its own (not answered: v a)" || fail "second: $(line 'REC|N|' pad1.txt | sed -n 2p)"

echo "== delete"
echo "REC|DEL|$ID" >> "$T/cmd2"; echo 'REC|DEL|5' >> "$T/cmd2"; sleep 0.8
line 'REC|D|' pad1.txt | grep -q "^REC|D|$ID|ok\$" && line 'REC|D|' pad2.txt | grep -q "^REC|D|$ID|ok\$" && [ ! -e "$T/rec/$ID.lcr" ] && pass "REC|DEL: gone, every pad told" || fail "delete: $(line 'REC|D|' pad1.txt | tr '\n' ' ')"
line 'REC|D|' pad2.txt | grep -q '^REC|D|5|fail$' && ! line 'REC|D|' pad1.txt | grep -q '|fail' && pass "an unknown id: fail, to the asker only" || fail "delete of an unknown id"
line 'REC|S|' pad1.txt | tail -1 | grep -q '^REC|S|ok|2|' && pass "REC|S follows (2 recordings left)" || fail "REC|S: $(line 'REC|S|' pad1.txt | tail -1)"
[ -e "$T/rec/1001.pad" ] && pass "a file that is not a recording is left alone" || fail "the other file is gone"
echo "== pad updates (REC_DIR/app: tab and p4)"
mkdir -p "$T/rec/app"
head -c 200000 /dev/urandom > "$T/rec/app/tab-123.bin"
SHA=$(sha256sum "$T/rec/app/tab-123.bin" | cut -c1-64)
echo "123|200000|$SHA|1.2.3 test" > "$T/rec/app/tab.txt.tmp"; mv "$T/rec/app/tab.txt.tmp" "$T/rec/app/tab.txt"
head -c 1000 /dev/urandom > "$T/rec/app/p4-77.bin"; echo "77|999|$SHA|wrong size" > "$T/rec/app/p4.txt"
sleep 6
line 'OTA|S|tab|' pad1.txt | tail -1 | grep -q "^OTA|S|tab|123|200000|1.2.3 test\$" && pass "a connected pad gets OTA|S|tab when the file comes" || fail "OTA|S|tab: $(line 'OTA|S|tab|' pad1.txt | tr '\n' ' ')"
[ "$(line 'OTA|H|tab|1|' pad1.txt | tail -1 | cut -d'|' -f5)$(line 'OTA|H|tab|2|' pad1.txt | tail -1 | cut -d'|' -f5)" = "$SHA" ] && pass "the SHA-256 in two OTA|H lines" || fail "H lines: $(line 'OTA|H|' pad1.txt | tr '\n' ' ')"
line 'OTA|S|p4|' pad2.txt | tail -1 | grep -q '^OTA|S|p4|0|0|-$' && pass "p4: a file of another size is not offered" || fail "OTA|S|p4: $(line 'OTA|S|p4|' pad2.txt | tr '\n' ' ')"
grep -q 'line too long' "$T/ev.log" && fail "a line too long for the pads: $(grep -m1 'line too long' "$T/ev.log")" || pass "every OTA line fits the 63-byte pad line"
ip netns exec rc_box python3 "$HERE/tests/fake_viewer.py" --connect 127.0.0.1 --bind 127.0.0.5 --seconds 8 --ota "tab:123:200000:$T/got.bin" >"$T/vo.txt" 2>&1
grep -q 'ota done 200000 B in 123' "$T/vo.txt" && [ "$(sha256sum "$T/got.bin" | cut -c1-64)" = "$SHA" ] && pass "the whole file arrives in pieces, same SHA-256" || fail "download: $(grep -v picture "$T/vo.txt" | tail -3)"
V 127.0.0.6 3 '0.3:Otab|999|0|100,0.2:Otab|123|200000|10,0.2:Otab|123|0|40000,0.2:O../x|123|0|1,0.2:Otab|12a|0|1,0.2:Op4|77|0|10' >"$T/vb.txt" 2>&1
grep -q ' Y 999|gone' "$T/vb.txt" && pass "another build: Y|gone" || fail "no Y999|gone"
[ "$(grep -c ' Y 123|range' "$T/vb.txt")" = 2 ] && pass "offset at the end, len over 32768: Y|range" || fail "range: $(grep ' Y ' "$T/vb.txt" | tr '\n' ' ')"
grep -q ' Y 77|gone' "$T/vb.txt" && pass "p4 not offered: Y|gone" || fail "p4: $(grep ' Y ' "$T/vb.txt" | tr '\n' ' ')"
[ "$(grep -c ' Y ' "$T/vb.txt")" = 4 ] && pass "a bad target or build gets no answer (nothing for a file name)" || fail "answers: $(grep ' Y ' "$T/vb.txt" | tr '\n' ' ')"
P=$(LANCAP_CTL_SOCKET="$T/ctl.sock" ip netns exec rc_box ${CTL_CMD:-true} status 2>/dev/null | grep '^pad updates:')
echo "$P" | grep -q '^pad updates: tab 123; p4 none; 7 pieces (0 MB) sent, 4 refused$' && pass "status: $P" || fail "status: $P"
# a fetch right after the txt changed (before the 5 s look): the new offer must still reach the idle pads
cp "$T/rec/app/tab-123.bin" "$T/rec/app/tab-124.bin"
echo "124|200000|$SHA|1.2.4 test" > "$T/rec/app/tab.txt.tmp"; mv "$T/rec/app/tab.txt.tmp" "$T/rec/app/tab.txt"
V 127.0.0.7 2 '0.2:Otab|123|0|100' >"$T/vg.txt" 2>&1
grep -q ' Y 123|gone' "$T/vg.txt" && pass "a fetch of the old build right after the change: Y|gone" || fail "old build after change: $(grep ' Y ' "$T/vg.txt")"
sleep 6
line 'OTA|S|tab|' pad1.txt | tail -1 | grep -q '^OTA|S|tab|124|200000|1.2.4 test$' && pass "the change noticed by that fetch still reaches the idle pads" || fail "new offer lost: $(line 'OTA|S|tab|' pad1.txt | tail -2 | tr '\n' ' ')"
rm -f "$T/rec/app/tab.txt"; sleep 6
line 'OTA|S|tab|' pad1.txt | tail -1 | grep -q '^OTA|S|tab|0|0|-$' && pass "the txt removed: OTA|S|tab|0 to the pads" || fail "after removal: $(line 'OTA|S|tab|' pad1.txt | tail -1)"
rm -rf "$T/rec/app"

S=$(LANCAP_CTL_SOCKET="$T/ctl.sock" ip netns exec rc_box ${CTL_CMD:-true} status 2>/dev/null | grep '^rec:')
echo "$S" | grep -q '^rec: ok, none on .*; 2 recording(s), .*; idle; 2 made, 1 removed for room, [0-9]* played, 0 playing now$' && pass "lancap-ctl status names the recordings" || fail "status: $S"
N=0; for m in $BOX_MACS; do N=$((N + $(grep -c "^[0-9:.]* $m >" "$T/wp.txt" "$T/srv.txt" | awk -F: '{s+=$2} END {print s+0}'))); done
[ "$N" = 0 ] && pass "no frame with a box MAC on either wired port" || fail "$N frames with a box MAC"
grep -q 'ERROR: AddressSanitizer\|runtime error' "$T/ev.log" && fail "sanitizer: $(grep -m2 'ERROR\|runtime error' "$T/ev.log")" || pass "no sanitizer report"
kill $EVP 2>/dev/null; sleep 0.5
umount "$T/rec" 2>/dev/null
[ $RC = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; echo "--- ev.log"; grep -v 'ping\|beacon' "$T/ev.log" | tail -60; echo "--- vp"; head -12 "$T/vp.txt"; echo "--- vs"; cat "$T/vs.txt" | head -40; echo "--- vc"; grep -v picture "$T/vc.txt" | head; echo "--- pad1"; grep 'REC\|DOOR' "$T/pad1.txt"; }
exit $RC
