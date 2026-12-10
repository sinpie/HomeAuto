#!/bin/bash
# Test the intercom relay of lancap-events (stage 2: a panel answers a lobby door call, opens, talks, hangs up;
# INTERCOM_RELAY.md, way A) on the build host without the board (network namespaces, real Linux TCP stacks on both ends).
#
#   [ir_srv] srv0 ──veth── wan0 [ir_box: lancap-bridge + lancap-events] lan0 ──veth── wp0 [ir_wp]
#   fake lobby door station 10.99.0.163 (H.323 caller), fake elevator server 10.99.0.1       fake wallpad 10.99.0.2
# Test numbers only ("101*9003#"): no real building, station or call data. Every call has its own call reference and
# call identifier (16 bytes), which the wallpad copies into its messages: the relay must put this call's values in.
# Calls:
#   1. learn:   a panel's ANSWER before any template -> RES|ANSWER|FAIL|notlearned, nothing sent; the wallpad answers,
#               opens, releases -> templates learned (not confirmed)
#   2. confirm: the same -> the CONNECT, OPEN and RELW templates predicted this call's messages exactly; the relay has
#               sent no frame in calls 1 and 2
#   3. panel:   panel 1 answers -> the caller gets INFORMATION CONNECT with this call's reference and identifier, its TCP
#               connection is not broken; the wallpad gets RELEASE COMPLETE (stops ringing); panel 1 RES|ANSWER|OK,
#               panel 2 DOOR|talk|9003|panel and E on its video link; panel 2's ANSWER -> LOST|panel; the caller's voice
#               reaches panel 1 only, panel 1's voice reaches the caller as the wallpad's RTP stream (same SSRC, sequence
#               numbers continue); OPEN -> the caller gets OPEN, RES|OPEN|SENT, DOOR|open|9003|panel; HANGUP -> the
#               caller gets RELEASE COMPLETE and FIN, DOOR|end; filters removed
#   4. caller ends: panel 1 answers, the caller releases -> DOOR|end, the relay closes, filters removed
#   5. race:    the wallpad answers first; panel 1's ANSWER -> RES|ANSWER|LOST|wallpad, no frame sent
#   6. links:   panel 3 (no video link) ANSWER -> RES|ANSWER|FAIL|novideo; panel 1 answers, its link drops and a new one
#               comes from the same address within 5 s -> the call stays (RES|ANSWER|OK again), OPEN from the new link
#               reaches the caller; the kill switch mid-call -> filters off at once, the call ends, no frame after it
#   Always: no frame with a box MAC on either wired port, no tc filter left, no perl warnings.
# Namespaces ir_*: it can run beside the other netns tests. /run/lancap-poll-off must not exist (kill switch).
# Run: sudo scripts/test-intercom-relay-netns.sh     (needs iproute2 with tc, tcpdump, perl with Digest::SHA, python3)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
for t in ip tc tcpdump perl python3; do command -v $t >/dev/null || { echo "missing: $t" >&2; exit 1; }; done
[ ! -e /run/lancap-poll-off ] || { echo "/run/lancap-poll-off exists (kill switch): remove it first" >&2; exit 1; }

T="$(mktemp -d)"
PIDS=()
RC=0
fail() { echo "FAIL $*"; RC=1; }
pass() { echo "PASS $*"; }
cleanup() {
	for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
	wait 2>/dev/null || true
	[ -n "${KS:-}" ] && rm -f /run/lancap-poll-off
	for n in ir_srv ir_wp ir_box; do ip netns del $n 2>/dev/null || true; done
	rm -rf "$T"
}
trap cleanup EXIT
for n in ir_srv ir_wp ir_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
ip link add srv0 netns ir_srv type veth peer name wan0 netns ir_box
ip link add wp0 netns ir_wp type veth peer name lan0 netns ir_box
ip -n ir_srv addr add 10.99.0.1/24 dev srv0; ip -n ir_srv addr add 10.99.0.163/24 dev srv0; ip -n ir_srv link set srv0 up
ip -n ir_wp addr add 10.99.0.2/24 dev wp0; ip -n ir_wp link set wp0 up
# the elevator test's way of proving the wallpad: offloads off so the box sees the frames as they are on the wire
for x in "ir_srv srv0" "ir_wp wp0" "ir_box wan0" "ir_box lan0"; do set -- $x; ip netns exec $1 ethtool -K $2 tso off gso off gro off tx off rx off >/dev/null 2>&1 || true; done

cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
ELEV_POLL=0
INTERCOM_DOORS=9003:1
INTERCOM_RELAY=1
INTERCOM_FILE=$T/intercom.conf
LEARN_FILE=$T/learned.conf
LEARN_REMOUNT=0
SETTINGS_FILE=$T/settings.conf
CTL_SOCKET=$T/ctl.sock
EOF
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_LOCAL_CONF="$T/none.conf" LANCAP_SIDES="$T/sides"

cat > "$T/common.py" <<'EOF'
import os, time
tpkt = lambda m: bytes([3, 0]) + (len(m) + 4).to_bytes(2, "big") + m
def wait(T, name, limit=60):
    t = time.time()
    while not os.path.exists(f"{T}/{name}"):
        if time.time() - t > limit: raise SystemExit(f"timeout waiting for {name}")
        time.sleep(0.02)
def touch(T, name): open(f"{T}/{name}", "w").close()
def read_msgs(sock, buf):   # -> (messages, rest); None when the connection closed
    d = sock.recv(4096)
    if not d: return None, buf
    buf += d; out = []
    while len(buf) >= 4 and len(buf) >= int.from_bytes(buf[2:4], "big"):
        n = int.from_bytes(buf[2:4], "big"); out.append(buf[4:n]); buf = buf[n:]
    return out, buf
def uuie(kind, guid, text=None):   # user-user element: a made-up H.225-like body with the call identifier inside
    body = bytes.fromhex("05") + bytes([kind]) + bytes.fromhex("8006000891") + guid
    # As in the real wallpad's CONNECT (2026-12-08): other bytes follow the identifier than in INFORMATION, then another
    # per-call value 5 bytes on (here the identifier backwards; there the conference identifier, 5 bytes before it).
    if kind == 0x22: body += bytes.fromhex("808b041f00") + guid[::-1]
    if text: body += bytes([0x10, len(text)]) + text.encode() + bytes.fromhex("06800180")
    return b"\x7e" + len(body).to_bytes(2, "big") + body
def cref_of(m): return m[2:4]
def guid_of(m): i = m.index(bytes.fromhex("8006000891")) + 5; return m[i:i + 16]
EOF

# fake wallpad: one call after another; what it does in call n is in the file mode<n> (learn | panel | race)
cat > "$T/wallpad.py" <<'EOF'
import os, socket, struct, sys, threading, time
T = sys.argv[1]; sys.path.insert(0, T)
from common import *
log = open(f"{T}/wp.log", "a", buffering=1)
e = socket.socket(); e.bind(("10.99.0.2", __import__("random").randrange(50000, 51000))); e.connect(("10.99.0.1", 7020))   # proves the wallpad (port roles)
e.sendall(bytes.fromhex("2f01e005120a120101000000ff")); e.recv(64); e.close()
au = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); au.bind(("10.99.0.2", 40000))
vi = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); vi.bind(("10.99.0.2", 40002))
threading.Thread(target=lambda: [vi.recv(4096) for _ in iter(int, 1)], daemon=True).start()
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("10.99.0.2", 1720)); s.listen(4)
touch(T, "wp_ready")
seq = [100]
for n in range(1, 7):
    c, a = s.accept(); c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    mode = open(f"{T}/mode{n}").read().strip()
    buf = b""; setup = None
    while setup is None:
        ms, buf = read_msgs(c, buf); setup = ms[0] if ms else None
    cr, guid = bytes([cref_of(setup)[0] | 0x80]) + cref_of(setup)[1:], guid_of(setup)
    hdr = b"\x08\x02" + cr
    c.sendall(tpkt(hdr + b"\x07" + uuie(0x22, guid)))   # Q.931 CONNECT at once (video starts while it rings)
    stop = threading.Event()
    def audio():   # the wallpad's voice to the caller: SSRC 0x5150, sequence numbers go on from call to call
        ts = 1000
        while not stop.is_set():
            seq[0] += 1; ts += 240
            au.sendto(struct.pack(">BBHII", 0x80, 4, seq[0] & 0xffff, ts, 0x5150) + (b"\x00WP%03d" % (seq[0] % 1000)).ljust(24, b"\x00"), (a[0], 40000))
            time.sleep(0.03)
    threading.Thread(target=audio, daemon=True).start()
    info = lambda text: c.sendall(tpkt(hdr + b"\x7b" + uuie(0x34, guid, text)))
    if mode == "learn":
        wait(T, f"c{n}_answer"); info("CONNECT")
        wait(T, f"c{n}_open"); info("OPEN"); time.sleep(0.5)
        c.sendall(tpkt(hdr + b"\x5a\x08\x02\x80\x90" + uuie(0x25, guid))); time.sleep(0.3); c.close(); stop.set()
        log.write(f"call {n}: answered, opened, released\n"); continue
    if mode == "race":
        time.sleep(1.0); info("CONNECT"); log.write(f"call {n}: answered first\n")
    c.settimeout(40)
    try:   # ring until something ends the call (panel mode: the relay's RELEASE COMPLETE as the caller)
        while True:
            ms, buf = read_msgs(c, buf)
            if ms is None: log.write(f"call {n}: closed by the caller side\n"); break
            for m in ms:
                log.write(f"call {n}: got type {m[2 + (m[1] & 15)]:02x} cref {m[2:4].hex()}\n")
                if m[2 + (m[1] & 15)] == 0x5a: log.write(f"call {n}: RELEASED cref_ok={m[2:4] == cref_of(setup)}\n")
    except OSError as x: log.write(f"call {n}: socket {x}\n")
    stop.set(); c.close()
EOF

# fake lobby door station: call n in mode learn | panel | caller | race; logs what it gets to lobby<n>.log
cat > "$T/lobby.py" <<'EOF'
import os, random, socket, struct, sys, threading, time
T, n, mode = sys.argv[1], int(sys.argv[2]), sys.argv[3]; sys.path.insert(0, T)
from common import *
log = open(f"{T}/lobby{n}.log", "w", buffering=1)
cref = bytes([random.randrange(1, 127), random.randrange(256)])
guid = bytes.fromhex("11223344556677889900") + os.urandom(6)   # like the real time-based identifiers: only the end changes
au = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); au.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); au.bind(("10.99.0.163", 40000))
vi = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); vi.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); vi.bind(("10.99.0.163", 40002))
stop = threading.Event()
got = []   # (ssrc, seq, payload tag) of the voice packets from the wallpad's address
def rx():
    au.settimeout(0.5)
    while not stop.is_set():
        try: d, a = au.recvfrom(2048)
        except socket.timeout: continue
        if a[0] == "10.99.0.2" and len(d) >= 18: got.append((struct.unpack(">I", d[8:12])[0], struct.unpack(">H", d[2:4])[0], d[13:15]))
threading.Thread(target=rx, daemon=True).start()
def media():   # pictures (intra only, small) and the caller's voice ("CA" + number)
    k = 0; ts = 0
    while not stop.is_set():
        k += 1; ts += 3003
        pic = bytes.fromhex("00008002") + bytes([0x08, 0x02]) + os.urandom(200)   # PSC, TR, PTYPE: QCIF intra
        vi.sendto(struct.pack(">BBHII", 0x80, 0x80 | 34, k & 0xffff, ts, 0x2222) + bytes([0, 0x40, 0, 0]) + pic, ("10.99.0.2", 40002))
        au.sendto(struct.pack(">BBHII", 0x80, 4, k & 0xffff, ts, 0x1111) + (b"\x00CA%03d" % (k % 1000)).ljust(24, b"\x00"), ("10.99.0.2", 40000))
        time.sleep(0.03)
wait(T, "wp_ready")
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
s.bind(("10.99.0.163", 8720 + n)); s.connect(("10.99.0.2", 1720))
cpn, called = b"101*9003#", b"101*0101#"
setup = (b"\x08\x02" + cref + b"\x05" + bytes.fromhex("0403881888") + b"\x6c" + bytes([len(cpn) + 1, 0x81]) + cpn
         + b"\x70" + bytes([len(called) + 1, 0x81]) + called + uuie(0x20, guid))
s.sendall(tpkt(setup))
threading.Thread(target=media, daemon=True).start()
buf = b""; s.settimeout(30)
def handle(m):
    t = m[2 + (m[1] & 15)]
    ok = f"cref_ok={m[2:4] == bytes([cref[0] | 0x80]) + cref[1:]} guid_ok={guid in m}"
    if t == 0x7b:
        text = "CONNECT" if b"\x07CONNECT" in m else "OPEN" if b"\x04OPEN" in m else "?"
        log.write(f"INFO {text} {ok}\n"); touch(T, f"c{n}_got_{text}")
    elif t == 0x5a: log.write(f"RELEASE {ok}\n"); touch(T, f"c{n}_got_RELEASE")
    else: log.write(f"type {t:02x} {ok}\n")
s.settimeout(0.2)
end = time.time() + 45
try:
    while time.time() < end:
        if mode in ("caller", "race") and os.path.exists(f"{T}/c{n}_release"):
            s.sendall(tpkt(b"\x08\x02" + cref + b"\x5a\x08\x02\x80\x90" + uuie(0x25, guid))); time.sleep(0.5)
            log.write("released by the caller\n"); s.close(); break
        try: ms, buf = read_msgs(s, buf)
        except socket.timeout: continue
        if ms is None: log.write("EOF (FIN)\n"); break
        for m in ms: handle(m)
    else: log.write("ERROR timeout (the call never ended)\n")
except Exception as x:
    log.write(f"ERROR {type(x).__name__} {x}\n")
time.sleep(0.5); stop.set(); time.sleep(0.6)
wp = [g for g in got if g[2] == b"WP"]; up = [g for g in got if g[2] == b"UP"]
log.write(f"voice from the wallpad address: {len(wp)} wallpad, {len(up)} panel\n")
if up:
    ss = {g[0] for g in got}
    seqs = [g[1] for g in got]
    k = len(wp)   # the join: wallpad packets the filters dropped before the panel talks show up as a forward gap (loss)
    steps = [(b - a) & 0xffff for a, b in zip(seqs, seqs[1:])]
    steps = steps[:k - 1] + steps[k:] if wp else steps
    join = (seqs[k] - seqs[k - 1]) & 0xffff if wp else 0
    log.write(f"panel voice: ssrc {sorted(ss)} steps_ok={all(1 <= x <= 3 for x in steps)} order_ok={all(g[2] == b'WP' for g in got[:k])} join_ok={1 <= join <= 64}\n")
touch(T, f"c{n}_done")
EOF

cat > "$T/server.py" <<'EOF'
import socket
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("10.99.0.1", 7020)); s.listen(4)
while True:
    c, a = s.accept(); c.recv(64); c.sendall(bytes.fromhex("000000000a1212020003000001") + bytes([12, 0])); c.close()
EOF
cat > "$T/ctl.py" <<'EOF'
import re, socket, sys
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"status\n")
d = b""
while True:
    x = s.recv(65536)
    if not x: break
    d += x
m = re.search(rb"(\d+) frames sent", d); print(m.group(1).decode() if m else "?")
EOF
frames() { ip netns exec ir_box python3 "$T/ctl.py" "$T/ctl.sock"; }

ip netns exec ir_box sh "$SBIN/lancap-bridge" start
# LANCAP_TEST_RELAY=1: the same test with lancap-relay forwarding instead of the kernel bridge (WALLPAD_PROXY.md)
if [ "${LANCAP_TEST_RELAY:-0}" = 1 ]; then
	# broker links on (as on the board): lancap-events reads the relay's state file from the same config
	printf 'WIRE_RELAY=1\nRELAY_STATE=%s\nRELAY_CTL=%s\n' "$T/relay.state" "$T/relay.ctl" >> "${LANCAP_CONF:-$T/lancap.conf}"
	# the wallpad's address as the board has it learned (the relay ends the call's TCP on both sides only then)
	printf 'WP_IP=10.99.0.2\nWP_MAC=%s\nSRV_IP=10.99.0.1\nHOP_MAC=%s\n' "$(ip netns exec ir_wp cat /sys/class/net/wp0/address)" \
		"$(ip netns exec ir_srv cat /sys/class/net/srv0/address)" > "$T/learned.conf"
	# veth leaves TCP/UDP checksums to the NIC; a packet socket would forward them unfinished (real NICs finish them)
	ip netns exec ir_srv ethtool -K srv0 tx off >/dev/null; ip netns exec ir_wp ethtool -K wp0 tx off >/dev/null
	ip netns exec ir_box env LANCAP_CONF="${LANCAP_CONF:-$T/lancap.conf}" LANCAP_RELAY_BIN="$HERE/work/relay-build/lancap-relay-host" sh "$SBIN/lancap-relay-run" >"$T/relay.log" 2>&1 & PIDS+=($!)
	for i in $(seq 50); do grep -q forwarding "$T/relay.log" && break; sleep 0.1; done
	grep -q forwarding "$T/relay.log" && echo "(lancap-relay forwards instead of the bridge)" || { echo "FAIL lancap-relay did not start: $(cat "$T/relay.log")"; RC=1; }
fi
BOX_MACS=$(for i in lan0 wan0 br0; do ip -n ir_box -br link show $i 2>/dev/null | awk '{print $3}'; done)
ip netns exec ir_wp tcpdump -n -e -i wp0 -U -l >"$T/wp.txt" 2>/dev/null & PIDS+=($!)
ip netns exec ir_srv tcpdump -n -e -i srv0 -U -l >"$T/srv.txt" 2>/dev/null & PIDS+=($!)
ip netns exec ir_srv python3 "$T/server.py" & PIDS+=($!)
sleep 1
ip netns exec ir_box ${EVENTS_CMD:-perl $SBIN/lancap-events} >"$T/ev.log" 2>&1 & PIDS+=($!)
sleep 2
: > "$T/cmd1"; : > "$T/cmd2"
ip netns exec ir_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 --cmdfile "$T/cmd1" >"$T/pad1.txt" 2>&1 & PAD1=$!; PIDS+=($PAD1)
ip netns exec ir_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.2 --bind 127.0.0.2 --cmdfile "$T/cmd2" >"$T/pad2.txt" 2>&1 & PIDS+=($!)
ip netns exec ir_box python3 "$HERE/tests/fake_viewer.py" --connect 127.0.0.1 --talk 30 --seconds 300 >"$T/va.txt" 2>&1 & PIDS+=($!)
ip netns exec ir_box python3 "$HERE/tests/fake_viewer.py" --connect 127.0.0.1 --bind 127.0.0.2 --seconds 300 >"$T/vb.txt" 2>&1 & PIDS+=($!)
echo learn > "$T/mode1"; echo learn > "$T/mode2"; echo panel > "$T/mode3"; echo panel > "$T/mode4"; echo race > "$T/mode5"; echo panel > "$T/mode6"
ip netns exec ir_wp python3 "$T/wallpad.py" "$T" >"$T/wp.err" 2>&1 & PIDS+=($!)
for i in $(seq 100); do grep -q 'ports confirmed' "$T/ev.log" && break; sleep 0.1; done
grep -q 'ports confirmed' "$T/ev.log" && pass "port roles confirmed (the relay may send)" || fail "port roles not confirmed"
sleep 1

waitf() { local i; for i in $(seq ${2:-300}); do [ -e "$T/$1" ] && return 0; sleep 0.1; done; fail "timeout waiting for $1"; return 1; }
cmd() { echo "$2" >> "$T/cmd$1"; }
ring_count() { grep -c 'DOOR|ring|9003' "$T/pad2.txt" || true; }
wait_ring() { local i; for i in $(seq 100); do [ "$(ring_count)" -ge "$1" ] && return 0; sleep 0.1; done; fail "call $1 did not ring"; }
got() { grep -c -- "seq [0-9]*: $1\(|[0-9]*\)\{0,1\}\$" "$T/$2" || true; }   # the call's id may follow DOOR lines

echo "== call 1: learn (a panel answers too early: no template)"
ip netns exec ir_srv python3 "$T/lobby.py" "$T" 1 learn & PIDS+=($!)
wait_ring 1; sleep 1
cmd 2 'ANSWER|9003'; sleep 1
touch "$T/c1_answer"; sleep 0.8; touch "$T/c1_open"; waitf c1_done
echo "== call 2: confirm"
ip netns exec ir_srv python3 "$T/lobby.py" "$T" 2 learn & PIDS+=($!)
wait_ring 2; sleep 1; touch "$T/c2_answer"; sleep 0.8; touch "$T/c2_open"; waitf c2_done
F12=$(frames)
echo "== call 3: panel 1 answers, opens, hangs up"
ip netns exec ir_srv python3 "$T/lobby.py" "$T" 3 panel & PIDS+=($!)
wait_ring 3; sleep 1.5
cmd 1 'ANSWER|9003'; waitf c3_got_CONNECT 50; sleep 0.3
cmd 2 'ANSWER|9003'; sleep 2.5
cmd 1 'OPEN'; waitf c3_got_OPEN 50; sleep 0.5
cmd 1 'HANGUP'; waitf c3_done
sleep 1; FILT3=$(ip netns exec ir_box tc filter show dev wan0 egress; ip netns exec ir_box tc filter show dev lan0 egress)
echo "== call 4: panel 1 answers, the caller ends the call"
ip netns exec ir_srv python3 "$T/lobby.py" "$T" 4 caller & PIDS+=($!)
wait_ring 4; sleep 1
cmd 1 'ANSWER|9003'; waitf c4_got_CONNECT 50; sleep 1; touch "$T/c4_release"; waitf c4_done; sleep 4
F4=$(frames)
echo "== call 5: the wallpad answers first"
ip netns exec ir_srv python3 "$T/lobby.py" "$T" 5 race & PIDS+=($!)
wait_ring 5
for i in $(seq 50); do [ "$(got 'DOOR|talk|9003|wallpad' pad2.txt)" -ge 3 ] && break; sleep 0.1; done   # calls 1, 2 and this one
cmd 1 'ANSWER|9003'; sleep 1; touch "$T/c5_release"; waitf c5_done; sleep 1
F5=$(frames)
echo "== call 6: no video link; panel 1's link drops and comes back; kill switch mid-call"
: > "$T/cmd3"; : > "$T/cmd1b"
ip netns exec ir_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.3 --bind 127.0.0.3 --cmdfile "$T/cmd3" >"$T/pad3.txt" 2>&1 & PIDS+=($!)
ip netns exec ir_srv python3 "$T/lobby.py" "$T" 6 caller & PIDS+=($!)
wait_ring 6; sleep 1.5
cmd 3 'ANSWER|9003'; sleep 1
cmd 1 'ANSWER|9003'; waitf c6_got_CONNECT 50; sleep 1
kill $PAD1; sleep 1
ip netns exec ir_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 --cmdfile "$T/cmd1b" >"$T/pad1b.txt" 2>&1 & PIDS+=($!)
for i in $(seq 50); do grep -q 'call is back' "$T/ev.log" && break; sleep 0.1; done; sleep 1
cmd 1b 'OPEN'; waitf c6_got_OPEN 50; sleep 0.5
KS=1; touch /run/lancap-poll-off; sleep 1.5
FILT6=$(ip netns exec ir_box tc filter show dev wan0 egress; ip netns exec ir_box tc filter show dev lan0 egress); F6A=$(frames)
rm -f /run/lancap-poll-off; KS=
touch "$T/c6_release"; waitf c6_done; sleep 1; F6B=$(frames)

set +e +o pipefail
echo "== checks"
[ "$(got 'RES|ANSWER|FAIL|notlearned' pad2.txt)" = 1 ] && pass "ANSWER before a confirmed template: FAIL|notlearned" || fail "no FAIL|notlearned"
grep -q 'CONNECT template predicted' "$T/ev.log" && pass "CONNECT template confirmed by call 2" || fail "CONNECT template not confirmed"
grep -q 'OPEN template predicted' "$T/ev.log" && pass "OPEN template confirmed by call 2" || fail "OPEN template not confirmed"
grep -q 'RELW template predicted' "$T/ev.log" && pass "RELW template confirmed by call 2" || fail "RELW template not confirmed"
[ "$F12" = 0 ] && pass "no relay frame in calls 1 and 2" || fail "relay frames in calls 1-2: $F12"
grep -q 'building\|101\*' "$T/ev.log" && fail "building number in the log" || pass "building number not in the log"

grep -q '^INFO CONNECT cref_ok=True guid_ok=True' "$T/lobby3.log" && pass "call 3: caller got CONNECT with this call's reference and identifier" || fail "call 3 CONNECT: $(cat "$T/lobby3.log")"
grep -q '^INFO OPEN cref_ok=True guid_ok=True' "$T/lobby3.log" && pass "call 3: caller got OPEN" || fail "call 3 OPEN"
grep -q '^RELEASE cref_ok=True guid_ok=True' "$T/lobby3.log" && pass "call 3: caller got RELEASE COMPLETE (template)" || fail "call 3 RELEASE"
grep -q '^EOF (FIN)' "$T/lobby3.log" && pass "call 3: the caller's connection ended with FIN" || fail "call 3 end"
grep -q '^ERROR' "$T/lobby3.log" && fail "call 3 caller error: $(grep ERROR "$T/lobby3.log")" || pass "call 3: no connection error at the caller"
grep -q 'call 3: RELEASED cref_ok=True' "$T/wp.log" && pass "call 3: the wallpad got RELEASE COMPLETE (stops ringing)" || fail "call 3 wallpad: $(grep 'call 3' "$T/wp.log")"
[ "$(got 'RES|ANSWER|OK' pad1.txt)" -ge 1 ] && pass "panel 1 RES|ANSWER|OK" || fail "no RES|ANSWER|OK"
[ "$(got 'DOOR|talk|9003|panel' pad2.txt)" -ge 1 ] && pass "panel 2 DOOR|talk|9003|panel" || fail "panel 2 no talk"
[ "$(got 'DOOR|talk|9003|panel' pad1.txt)" = 0 ] && pass "panel 1 (it answered) gets no DOOR|talk" || fail "panel 1 got DOOR|talk"
[ "$(got 'RES|ANSWER|LOST|panel' pad2.txt)" = 1 ] && pass "panel 2 ANSWER: LOST|panel" || fail "no LOST|panel"
[ "$(got 'RES|OPEN|SENT' pad1.txt)" = 1 ] && pass "RES|OPEN|SENT" || fail "no OPEN|SENT"
[ "$(got 'DOOR|open|9003|panel' pad2.txt)" -ge 1 ] && pass "panel 2 DOOR|open|9003|panel" || fail "panel 2 no open"
grep -q ' E answered on another panel' "$T/vb.txt" && pass "panel 2 video: E answered on another panel" || fail "panel 2 no E"
grep -q 'voice [0-9]*: 24 B 0043' "$T/va.txt" && pass "panel 1 gets the caller's voice" || fail "panel 1 no voice: $(grep voice "$T/va.txt" | head -3)"
grep -q 'voice ' "$T/vb.txt" && fail "panel 2 got voice" || pass "panel 2 gets no voice"
grep -Eq 'panel voice: ssrc \[20816\] steps_ok=True order_ok=True join_ok=True$' "$T/lobby3.log" && pass "panel voice to the caller as the wallpad's stream (same SSRC, sequence continues)" ||
	fail "panel voice: $(grep voice "$T/lobby3.log")"
echo "$FILT3" | grep -q 'pref 10' && fail "call 3: filter left: $FILT3" || pass "call 3: filters removed"

grep -q '^INFO CONNECT cref_ok=True guid_ok=True' "$T/lobby4.log" && pass "call 4: caller got CONNECT" || fail "call 4: $(cat "$T/lobby4.log")"
grep -q '^ERROR' "$T/lobby4.log" && fail "call 4 caller error" || pass "call 4: no connection error at the caller"
[ "$(got 'DOOR|end|9003' pad2.txt)" -ge 4 ] && pass "DOOR|end after the caller released" || fail "DOOR|end count $(got 'DOOR|end|9003' pad2.txt)"
grep -q 'call 4: RELEASED' "$T/wp.log" && pass "call 4: the wallpad got RELEASE COMPLETE (plain one: no confirmed RELC)" || fail "call 4 wallpad"

[ "$(got 'RES|ANSWER|LOST|wallpad' pad1.txt)" = 1 ] && pass "call 5: LOST|wallpad" || fail "call 5: no LOST|wallpad"
[ "$F5" = "$F4" ] && pass "call 5: no relay frame" || fail "call 5 frames: $F4 -> $F5"
grep -q '^INFO CONNECT cref_ok=True guid_ok=True' "$T/lobby5.log" && pass "call 5: the wallpad's own CONNECT reached the caller" || fail "call 5 caller: $(cat "$T/lobby5.log")"

[ "$(got 'RES|ANSWER|FAIL|novideo' pad3.txt)" = 1 ] && pass "call 6: a panel without a video link: FAIL|novideo" || fail "call 6: no FAIL|novideo"
grep -q 'the panel that has the call is back' "$T/ev.log" && pass "call 6: the panel's new link takes the call back" || fail "call 6: no reattach"
[ "$(got 'RES|ANSWER|OK' pad1b.txt)" -ge 1 ] && pass "call 6: the new link is told it has the call" || fail "call 6: new link got no RES|ANSWER|OK"
grep -q '^INFO OPEN cref_ok=True guid_ok=True' "$T/lobby6.log" && pass "call 6: OPEN from the new link reached the caller" || fail "call 6 OPEN: $(cat "$T/lobby6.log")"
grep -q 'kill switch: the caller and the wallpad are joined again\|kill switch: the call is dropped (broker link' "$T/ev.log" && pass "call 6: the kill switch lets the call go" || fail "call 6: kill switch not acted on"
echo "$FILT6" | grep -q 'pref 10' && fail "call 6: filter left under the kill switch: $FILT6" || pass "call 6: kill switch removed the filters"
[ "$F6A" = "$F6B" ] && pass "call 6: no relay frame after the kill switch" || fail "call 6 frames after the kill switch: $F6A -> $F6B"

L=$(ip netns exec ir_box tc filter show dev wan0 egress; ip netns exec ir_box tc filter show dev lan0 egress)
echo "$L" | grep -q 'pref 10' && fail "filters left at the end" || pass "no relay filter left"
N=0; for m in $BOX_MACS; do N=$((N + $(grep -c "^[0-9:.]* $m >" "$T/wp.txt" "$T/srv.txt" | awk -F: '{s+=$2} END {print s+0}'))); done
[ "$N" = 0 ] && pass "no frame with a box MAC on either wired port" || fail "$N frames with a box MAC"
if [ "${LANCAP_TEST_RELAY:-0}" = 1 ]; then   # the calls went over the broker link (no tc filter, no raw TCP)
	kill -USR1 $(ip netns pids ir_box) 2>/dev/null; sleep 0.5
	[ "$(grep -c 'the broker took the call over' "$T/ev.log")" -ge 3 ] && pass "broker link: the relay took calls 3, 4 and 6 over" || fail "broker link takeovers: $(grep -c 'the broker took' "$T/ev.log")"
	grep -q 'calls (1720): [3-9] taken over' "$T/relay.log" && pass "broker link: relay counted the takeovers" || fail "relay counters: $(grep 'calls (' "$T/relay.log" | tail -1)"
	grep -q 'filters on, taking it over' "$T/ev.log" && fail "tc filters used on the broker link" || pass "broker link: no tc filters"
fi
grep -q 'Use of uninitialized\|line [0-9]*\.$' "$T/ev.log" && fail "perl warnings: $(grep -m3 'line [0-9]' "$T/ev.log")" || pass "no perl warnings"

[ $RC = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; for f in relay.log relay.state learned.conf ev.log pad1.txt pad2.txt va.txt vb.txt wp.log wp.err lobby1.log lobby3.log lobby4.log lobby5.log lobby6.log pad1b.txt pad3.txt; do echo "--- $f"; tail -60 "$T/$f"; done; }
exit $RC
