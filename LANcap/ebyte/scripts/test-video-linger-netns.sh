#!/bin/bash
# Test the video link the way the ESP32-P4 pad uses it since 2026-12-09: it keeps the link open after a call ends (up to
# 30 s, to finish its recording) and closes it itself; a new call may start while that link still lingers.
#   1. call 1 rings: the viewer gets S9003 and pictures; RELEASE COMPLETE ends it: "Ecall over", then nothing but
#      keepalives (K) while the link lingers; lancap-events never drops the quiet link.
#   2. call 2 rings while the link from call 1 still lingers: the same link gets S9003 and call 2's pictures, then E.
#   3. the pad closes the link itself: logged once as "closed by the viewer"; a second viewer that lingers past two
#      keepalives (24 s) stays up the whole time.
# Works with either daemon: EVENTS_CMD (default: the Perl one). Receive side only (INTERCOM_RELAY off: nothing is sent).
# Run: sudo scripts/test-video-linger-netns.sh     (needs iproute2, perl with Digest::SHA, python3)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
for t in ip perl python3; do command -v $t >/dev/null || { echo "missing: $t" >&2; exit 1; }; done

T="$(mktemp -d)"
PIDS=()
RC=0
fail() { echo "FAIL $*"; RC=1; }
pass() { echo "PASS $*"; }
cleanup() {
	for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
	wait 2>/dev/null || true
	for n in vl_srv vl_wp vl_box; do ip netns del $n 2>/dev/null || true; done
	rm -rf "$T"
}
trap cleanup EXIT
for n in vl_srv vl_wp vl_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
ip link add srv0 netns vl_srv type veth peer name wan0 netns vl_box
ip link add wp0 netns vl_wp type veth peer name lan0 netns vl_box
ip -n vl_srv addr add 10.99.0.163/24 dev srv0; ip -n vl_srv link set srv0 up
ip -n vl_wp addr add 10.99.0.2/24 dev wp0; ip -n vl_wp link set wp0 up

cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
ELEV_POLL=0
INTERCOM_DOORS=9003:1
LEARN_FILE=$T/learned.conf
LEARN_REMOUNT=0
SETTINGS_FILE=$T/settings.conf
INTERCOM_FILE=$T/intercom.conf
CTL_SOCKET=$T/ctl.sock
EOF
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_LOCAL_CONF="$T/none.conf" LANCAP_SIDES="$T/sides"

# fake wallpad: answers every SETUP with Q.931 CONNECT (as the real one), never answers the call itself
cat > "$T/wallpad.py" <<'EOF'
import socket, sys, threading
tpkt = lambda m: bytes([3, 0]) + (len(m) + 4).to_bytes(2, "big") + m
u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.bind(("10.99.0.2", 40002))   # RTP sink
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("10.99.0.2", 1720)); s.listen(4)
open(f"{sys.argv[1]}/wp_ready", "w").close()
def one(c):
    buf = b""
    while len(buf) < 4 or len(buf) < int.from_bytes(buf[2:4], "big"):
        d = c.recv(4096)
        if not d: return
        buf += d
    c.sendall(tpkt(bytes.fromhex("0802f527077e0003052200")))
    try:
        while c.recv(4096): pass
    except OSError: pass
while True:
    c, _ = s.accept(); threading.Thread(target=one, args=(c,), daemon=True).start()
EOF

# fake lobby door station: two calls (pictures over RTP, then RELEASE COMPLETE); call 2 waits for the cue "call2"
cat > "$T/lobby.py" <<'EOF'
import os, random, socket, struct, sys, time
T = sys.argv[1]
random.seed(11)
tpkt = lambda m: bytes([3, 0]) + (len(m) + 4).to_bytes(2, "big") + m
u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.bind(("10.99.0.163", 40002))
sq, rts = 1000, 90000
def pics(count):   # one-packet intra pictures (PSC, TR, PTYPE QCIF intra, random bits), marker set
    global sq, rts
    for n in range(count):
        bits = "0000000000000000100000" + format(n & 255, "08b") + "10" + "000" + "010" + "0"
        bits += "".join(random.choice("01") for _ in range(8 * 200 - len(bits)))
        pic = int(bits, 2).to_bytes(len(bits) // 8, "big")
        sq += 1
        u.sendto(struct.pack(">BBHII", 0x80, 0x80 | 34, sq & 0xffff, rts, 0x1234) + bytes([0, 0x40, 0, 0]) + pic, ("10.99.0.2", 40002))
        rts += 3003
        time.sleep(0.1)
def call(port, count):
    s = socket.socket(); s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1); s.bind(("10.99.0.163", port))
    s.connect(("10.99.0.2", 1720))
    cpn = b"101*9003#"
    s.sendall(tpkt(bytes.fromhex("08027527050404038818886c") + bytes([len(cpn) + 1, 0x81]) + cpn + bytes.fromhex("7e0003052000")))
    s.recv(4096)
    time.sleep(1.5)   # the video capture starts at the ring
    pics(count)
    time.sleep(0.5)
    s.sendall(tpkt(bytes.fromhex("080275275a08028090")))   # RELEASE COMPLETE
    time.sleep(0.5); s.close()
while not os.path.exists(f"{T}/wp_ready"): time.sleep(0.05)
call(8721, 10)
open(f"{T}/call1_over", "w").close()
while not os.path.exists(f"{T}/call2"): time.sleep(0.05)
call(8722, 8)
open(f"{T}/call2_over", "w").close()
EOF

# the pad's viewer: prints every record with the time; closes the link itself LINGER s after the last call's E
cat > "$T/viewer.py" <<'EOF'
import hashlib, hmac, os, socket, struct, sys, time
KEY = bytes.fromhex("00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff")
T, bind, linger, calls = sys.argv[1], sys.argv[2], float(sys.argv[3]), int(sys.argv[4])
H = lambda k, d: hmac.new(k, d, hashlib.sha256).digest()
t0 = time.time()
say = lambda m: print(f"{time.time() - t0:7.2f} {m}", flush=True)
c = socket.create_connection(("127.0.0.1", 8893), timeout=10, source_address=(bind, 0))
f = c.makefile("rb")
nl = bytes.fromhex(f.readline().decode().strip().split("|")[2]); npd = os.urandom(8)
c.sendall(f"AUTH|{npd.hex()}|{H(KEY, b'VP|' + nl + npd)[:16].hex()}\n".encode())
assert f.readline().decode().split("|")[1].strip() == H(KEY, b"VL|" + npd + nl)[:16].hex()
kenc, kmac = H(KEY, b"venc|" + nl + npd), H(KEY, b"vmac|" + nl + npd)
say("linked")
ends, close_at, last = 0, None, 0
c.settimeout(0.2)
buf = b""
while True:
    if close_at and time.time() >= close_at:
        say("closing the link myself"); c.close(); break
    try:
        d = c.recv(65536)
    except socket.timeout:
        continue
    if not d:
        say("EOF from lancap-events"); break
    buf += d
    while len(buf) >= 8:
        ln, s = struct.unpack(">II", buf[:8])
        if len(buf) < 4 + ln: break
        body, buf = buf[8:4 + ln], buf[4 + ln:]
        ct, tag = body[:-16], body[-16:]
        assert hmac.compare_digest(H(kmac, b"VID|" + struct.pack(">I", s) + ct)[:16], tag) and s == last + 1
        last = s
        pt = bytes(x ^ y for x, y in zip(ct, b"".join(H(kenc, b"V" + struct.pack(">II", s, b)) for b in range((len(ct) + 31) // 32))))
        k = pt[:1].decode()
        say(f"{k} {pt[1:].decode(errors='replace') if k in 'SE' else len(pt) - 1}")
        if k == "E":
            ends += 1
            if ends == 1: open(f"{T}/{bind}.e1", "w").close()
            if ends >= calls: close_at = time.time() + linger
EOF

ip netns exec vl_box sh "$SBIN/lancap-bridge" start
sleep 1
ip netns exec vl_box ${EVENTS_CMD:-perl $SBIN/lancap-events} >"$T/ev.log" 2>&1 & PIDS+=($!)
sleep 2
ip netns exec vl_wp python3 "$T/wallpad.py" "$T" >"$T/wp.log" 2>&1 & PIDS+=($!)
# viewer A: lingers after call 1, call 2 comes while it lingers, closes 5 s after call 2's end
ip netns exec vl_box python3 "$T/viewer.py" "$T" 127.0.0.1 5 2 >"$T/a.txt" 2>&1 & VA=$!; PIDS+=($VA)
# viewer B: closes 24 s after call 2's end (two keepalive periods of a quiet link)
ip netns exec vl_box python3 "$T/viewer.py" "$T" 127.0.0.2 24 2 >"$T/b.txt" 2>&1 & VB=$!; PIDS+=($VB)
sleep 1
echo "== call 1"
ip netns exec vl_srv python3 "$T/lobby.py" "$T" >"$T/lobby.log" 2>&1 & LOB=$!; PIDS+=($LOB)
while [ ! -e "$T/call1_over" ]; do sleep 0.1; done
sleep 4   # the links linger with no call
echo "== call 2 (links from call 1 still open)"
touch "$T/call2"
wait $LOB || fail "lobby script failed: $(cat "$T/lobby.log")"
wait $VA || true
sleep 2
CLOSED_A=$(grep -c 'video 127.0.0.1 dropped: closed by the viewer' "$T/ev.log" || true)
wait $VB || true
sleep 1

set +e +o pipefail
cnt() { grep -c -- "$1" "$2" || true; }
# the order of what viewer A got: S, pictures, E, (K only), S, pictures, E, (K only), then its own close
seqa=$(awk '{print $2}' "$T/a.txt" | grep -v '^K$' | uniq -c | awk '{print $2}' | tr '\n' ' ')
[ "$seqa" = "linked S F E S F E closing " ] && pass "viewer A: call 1, quiet linger, call 2 on the same link, its own close" || fail "viewer A got: $seqa"
[ "$(cnt '^ *[0-9.]* E call over$' "$T/a.txt")" = 2 ] && pass "each call ended with 'Ecall over'" || fail "E records: $(grep ' E ' "$T/a.txt")"
nf1=$(awk '$2=="S"{n++} $2=="F"&&n==1{f++} END{print f+0}' "$T/a.txt"); nf2=$(awk '$2=="S"{n++} $2=="F"&&n==2{f++} END{print f+0}' "$T/a.txt")
[ "$nf1" = 10 ] && [ "$nf2" = 8 ] && pass "all pictures of both calls on the lingering link (10 + 8)" || fail "pictures $nf1 + $nf2"
grep -q 'EOF from lancap-events' "$T/a.txt" "$T/b.txt" && fail "lancap-events closed a lingering link" || pass "no link closed by lancap-events"
[ "$CLOSED_A" = 1 ] && pass "viewer A's own close logged once" || fail "viewer A close logged $CLOSED_A times"
nk=$(awk '$2=="E"{e++} $2=="K"&&e==2{k++} END{print k+0}' "$T/b.txt")
[ "$nk" -ge 2 ] && pass "viewer B: keepalives only ($nk) during a 24 s linger, link kept" || fail "viewer B keepalives after the end: $nk"
seqb=$(awk '{print $2}' "$T/b.txt" | grep -v '^K$' | uniq -c | awk '{print $2}' | tr '\n' ' ')
[ "$seqb" = "linked S F E S F E closing " ] && pass "viewer B: nothing but keepalives after the last E" || fail "viewer B got: $seqb"
[ "$(cnt 'video 127.0.0.2 dropped: closed by the viewer' "$T/ev.log")" = 1 ] && pass "viewer B's close logged once" || fail "viewer B close: $(grep 'video 127.0.0.2' "$T/ev.log")"
[ "$(cnt 'video .* dropped:' "$T/ev.log")" = 2 ] && pass "no other video link dropped" || fail "drops: $(grep 'video .* dropped:' "$T/ev.log")"
[ "$(cnt ', RING|1$' "$T/ev.log")" = 2 ] && [ "$(cnt 'over after' "$T/ev.log")" = 2 ] && pass "two calls rang and ended" || fail "calls: $(grep door: "$T/ev.log")"
grep -q 'ERROR: AddressSanitizer\|runtime error' "$T/ev.log" && fail "sanitizer: $(grep -m3 'ERROR\|runtime error' "$T/ev.log")"
[ $RC = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; echo "--- ev.log"; cat "$T/ev.log"; echo "--- a"; cat "$T/a.txt"; echo "--- b"; tail -20 "$T/b.txt"; }
exit $RC
