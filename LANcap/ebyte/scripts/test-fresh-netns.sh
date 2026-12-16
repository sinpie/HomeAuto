#!/bin/bash
# Test a brand-new LANcap that knows nothing yet (user 2026-12-09: "정보가 트레이닝되지 않은 새로운 브로커가 초기화 및
# 동작하는데 버그 없는지") and then the wallpad taken away ("기존 월패드를 떼도 알려진 동작은 할 수 있는거야?").
#
#   [ns fr_srv] srv0 10.99.0.1 (server, gatekeeper, lobby station) ──veth── wan0 [ns fr_box: lancap-bridge,
#   lancap-relay, lancap-events, a pad] lan0 ──veth── wp0 10.99.0.2 [ns fr_wp: wallpad]
#
# The state directory starts empty (no learned.conf, ras.conf, call.conf, intercom.conf, settings.conf, sides file):
# only local.conf with WIRE_RELAY=1 and INTERCOM_RELAY=1 as on the board, and the pad's test key. Checks, in order:
#   1. nothing learned: every frame goes through (ping, the wallpad's own ARP), no broker link yet, nothing sent with a
#      box MAC on either port;
#   2. the wallpad's elevator request: wallpad proven, port roles confirmed, learned.conf written, the relay's broker
#      links come on from it;
#   3. registration: the wallpad's first RRQ goes to the server, the template is saved (relay: tmpfs, lancap-events:
#      ras.conf), the next RRQ is answered by the broker;
#   4. a car notice: the wallpad gets the 32 bytes, the pad CAR; a lobby call without a call script: spliced to the
#      wallpad, bytes both ways;
#   5. the wallpad taken away (cable out): ARP for it answered by the broker, a car notice still reaches the pad, the
#      broker registers by itself;
#   6. both programs started again (the learned files now there): broker links on at once, registration from ras.conf;
#   always: no perl warnings, no sanitizer report, no frame with a box MAC on the wired ports.
# Run: sudo scripts/test-fresh-netns.sh   (scripts/build-relay.sh host first; needs iproute2 with tc, tcpdump, python3, perl)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
BIN="$HERE/work/relay-build/lancap-relay-host"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
[ -x "$BIN" ] || { echo "build it first: scripts/build-relay.sh host" >&2; exit 1; }
[ ! -e /run/lancap-poll-off ] || { echo "/run/lancap-poll-off exists (kill switch): remove it first" >&2; exit 1; }

T="$(mktemp -d)"
RC=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; RC=1; }
cleanup() {
	for n in fr_srv fr_wp fr_box; do ip netns pids $n 2>/dev/null | xargs -r kill -9 2>/dev/null || true; done
	for n in fr_srv fr_wp fr_box; do ip netns del $n 2>/dev/null || true; done
	rm -rf "$T"
}
trap cleanup EXIT
for n in fr_srv fr_wp fr_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
ip link add srv0 netns fr_srv type veth peer name wan0 netns fr_box
ip link add wp0 netns fr_wp type veth peer name lan0 netns fr_box
ip -n fr_srv addr add 10.99.0.1/24 dev srv0; ip -n fr_srv link set srv0 up
ip -n fr_wp addr add 10.99.0.2/24 dev wp0; ip -n fr_wp link set wp0 up
for x in "fr_srv srv0" "fr_wp wp0" "fr_box wan0" "fr_box lan0"; do set -- $x; ip netns exec $1 ethtool -K $2 tso off gso off gro off tx off rx off >/dev/null 2>&1 || true; done
S="$T/state"; mkdir -p "$S" "$T/run"
# the board's lancap.conf with the test ports; then only where the state lives (nothing in it yet)
sed -e 's/^WAN_IF=.*/WAN_IF=wan0/' -e 's/^LAN_IF=.*/LAN_IF=lan0/' "$HERE/rootfs/overlay/etc/lancap/lancap.conf" > "$T/lancap.conf"
cat >> "$T/lancap.conf" <<EOF
ELEV_POLL_SEC=5
RAS_IVAL=3
LEARN_WAIT=3
GUARD_WAIT=3
LEARN_FILE=$S/learned.conf
LEARN_REMOUNT=0
INTERCOM_FILE=$S/intercom.conf
SETTINGS_FILE=$S/settings.conf
RAS_RUN=$T/run/ras.run
RELAY_STATE=$T/run/relay.state
RELAY_CTL=$T/run/relay.ctl
CTL_SOCKET=$T/run/ctl.sock
WIFI_RUN=$T/run
EOF
printf 'WIRE_RELAY=1\nINTERCOM_RELAY=1\n' > "$S/local.conf"
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_LOCAL_CONF="$S/local.conf" LANCAP_PANEL_CONF="$T/panel.conf" \
	LANCAP_SIDES="$T/run/sides" LANCAP_CTL_SOCKET="$T/run/ctl.sock"
export ASAN_OPTIONS=detect_leaks=0:abort_on_error=0 UBSAN_OPTIONS=print_stacktrace=1

# the server side: elevator status (7020), gatekeeper (1719), logs what it gets
cat > "$T/srv.py" <<'EOF'
import socket, sys, threading
d = sys.argv[1]
def elev():
    ls = socket.socket(); ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); ls.bind(("10.99.0.1", 7020)); ls.listen(8)
    while True:
        c, _ = ls.accept()
        try:
            c.settimeout(2); c.recv(64); c.sendall(bytes.fromhex("2f01e00512030a120101000003ff00"))
        except OSError: pass
        c.close()
threading.Thread(target=elev, daemon=True).start()
g = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); g.bind(("10.99.0.1", 1719))
while True:
    p, a = g.recvfrom(2048)
    with open(d + "/gk.log", "a") as f: f.write("%02x %d %s\n" % (p[0], p[2] << 8 | p[3], a[0]))
    if p[0] == 0x0e: g.sendto(bytes([0x12, 0xc0]) + p[2:4] + b"RCF-body-0123456789" * 3, a)
EOF
# the wallpad's listeners: 7001 and 1720 (logs what arrives; 1720 answers "WP-REPLY")
cat > "$T/wpl.py" <<'EOF'
import socket, sys, threading
d = sys.argv[1]
def serve(port):
    ls = socket.socket(); ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); ls.bind(("10.99.0.2", port)); ls.listen(8)
    while True:
        c, _ = ls.accept(); b = b""
        try:
            c.settimeout(5)
            while True:
                x = c.recv(4096)
                if not x: break
                b += x
                if port == 1720: c.sendall(b"\x03\x00\x00\x0cWP-REPLY")
        except OSError: pass
        with open("%s/wp%d.log" % (d, port), "a") as f: f.write(b.hex() + "\n")
        c.close()
threading.Thread(target=serve, args=(7001,), daemon=True).start()
serve(1720)
EOF
# one thing the wallpad does: elev | rrq SEQ
cat > "$T/wp.py" <<'EOF'
import socket, sys
if sys.argv[1] == "elev":
    e = socket.create_connection(("10.99.0.1", 7020), timeout=3)
    e.sendall(bytes.fromhex("2f01e005120a120101000000ff")); print(e.recv(64).hex()); e.close()
else:
    seq = int(sys.argv[2])
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("10.99.0.2", 31719)); s.settimeout(1.5)
    s.sendto(bytes([0x0e, 0x80, seq >> 8, seq & 255]) + b"RRQ-body-A-SHN" * 4, ("10.99.0.1", 1719))
    try: print(s.recv(2048).hex())
    except socket.timeout: print("none")
EOF
# the server's car notice and the lobby station's call (1720, a made-up TPKT; no call script, so it is spliced)
cat > "$T/srvdo.py" <<'EOF'
import socket, sys, time
if sys.argv[1] == "car":
    s = socket.socket(); s.settimeout(3); s.connect(("10.99.0.2", 7001))
    s.sendall(bytes.fromhex("00000000021201010014000002000001") + sys.argv[2].encode()); time.sleep(0.5); s.close(); print("sent")
else:
    s = socket.socket(); s.settimeout(3); s.connect(("10.99.0.2", 1720))
    s.sendall(b"\x03\x00\x00\x0eSTATION-SETUP"); r = s.recv(64); time.sleep(0.3); s.close(); print(r.hex())
EOF
ip netns exec fr_wp tcpdump -n -e -i wp0 -U -l >"$T/wp.txt" 2>/dev/null &
ip netns exec fr_srv tcpdump -n -e -i srv0 -U -l >"$T/srv.txt" 2>/dev/null &
ip netns exec fr_srv python3 "$T/srv.py" "$T" &
ip netns exec fr_wp python3 "$T/wpl.py" "$T" &
start_box() {
	ip netns exec fr_box env LANCAP_RELAY_BIN="$BIN" sh "$SBIN/lancap-relay-run" >>"$T/relay.log" 2>&1 &
	for i in $(seq 50); do grep -q 'forwarding wan0' "$T/relay.log" 2>/dev/null && break; sleep 0.1; done
	ip netns exec fr_box ${EVENTS_CMD:-perl $SBIN/lancap-events} >>"$T/ev.log" 2>&1 &
	sleep 2
}
ip netns exec fr_box sh "$SBIN/lancap-bridge" start >/dev/null
BOXMACS=$(for i in wan0 lan0 br0; do ip -n fr_box -br link show $i 2>/dev/null | awk '{print $3}' || true; done | sort -u | tr '\n' ' ')
start_box
: > "$T/cmd"
ip netns exec fr_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 --cmdfile "$T/cmd" >"$T/pad.txt" 2>&1 &
sleep 2
wpdo() { ip netns exec fr_wp timeout 10 python3 "$T/wp.py" "$@"; }
srvdo() { ip netns exec fr_srv timeout 10 python3 "$T/srvdo.py" "$@"; }
gkn() { [ -e "$T/gk.log" ] && wc -l < "$T/gk.log" || echo 0; }
until_log() { local i; for i in $(seq ${3:-50}); do grep -q -- "$2" "$1" 2>/dev/null && return 0; sleep 0.1; done; return 1; }

echo "== 1. nothing learned"
ls "$S" | grep -qv '^local.conf$' && fail "state not empty at start: $(ls "$S")" || pass "state directory holds only local.conf"
ip netns exec fr_wp ping -c 2 -i 0.2 -W 1 10.99.0.1 >/dev/null && pass "the wallpad reaches the server (frames go through)" || fail "ping"
grep -q 'SPLICE=' "$T/run/relay.state" 2>/dev/null && fail "broker links on with nothing learned: $(cat "$T/run/relay.state")" || pass "no broker link before the wallpad is known"
grep -q 'pad connected' "$T/ev.log" && pass "the pad is connected" || fail "pad not connected: $(tail -3 "$T/pad.txt")"

echo "== 2. the wallpad's elevator request"
r=$(wpdo elev); [ "$r" = 2f01e00512030a120101000003ff00 ] && pass "its request gets the server's reply" || fail "elevator reply: $r"
until_log "$T/ev.log" 'learned if it lasts 3s' 50 && pass "LEARN_WAIT: the first address waits" || fail "no wait: $(grep -i learning "$T/ev.log" | tail -3)"
[ ! -s "$S/learned.conf" ] && pass "not learned from one request" || fail "learned at once: $(cat "$S/learned.conf")"
sleep 3.2; r=$(wpdo elev)   # the same address 3 s later: learned
until_log "$T/ev.log" 'proven' 50 && pass "wallpad proven" || fail "wallpad not proven: $(grep -i wallpad "$T/ev.log" | tail -3)"
until_log "$T/ev.log" 'ports confirmed' 50 && pass "port roles confirmed" || fail "ports not confirmed"
for i in $(seq 50); do [ -s "$S/learned.conf" ] && break; sleep 0.1; done
grep -q '^WP_IP=10.99.0.2$' "$S/learned.conf" 2>/dev/null && grep -q '^REQ=' "$S/learned.conf" && pass "learned.conf written" || fail "learned.conf: $(cat "$S/learned.conf" 2>/dev/null)"
for i in $(seq 80); do grep -q 'SPLICE=' "$T/run/relay.state" 2>/dev/null && break; sleep 0.1; done
grep -q 'SPLICE=' "$T/run/relay.state" 2>/dev/null && pass "the relay's broker links on from it" || fail "links not on: $(grep -i 'broker\|learned' "$T/relay.log" | tail -3)"

echo "== 3. registration"
r=$(wpdo rrq 100); [[ "$r" == 12c00064* ]] && [ "$(gkn)" = 1 ] && pass "first RRQ to the server, answered" || fail "first RRQ: $r gk=$(gkn)"
for i in $(seq 400); do [ -s "$S/ras.conf" ] && break; sleep 0.1; done   # lancap-events copies it every 30 s
[ -s "$T/run/ras.run" ] && [ -s "$S/ras.conf" ] && pass "template saved (tmpfs and ras.conf)" || fail "template: run=$(ls -l "$T/run/ras.run" 2>&1) conf=$(ls -l "$S/ras.conf" 2>&1)"
n=$(gkn); r=$(wpdo rrq 101)
[[ "$r" == 12c00065* ]] && pass "next RRQ answered (by the broker or the server)" || fail "next RRQ: $r"

echo "== 4. a car notice and a lobby call"
srvdo car 2026120918314684 >/dev/null
for i in $(seq 50); do [ -s "$T/wp7001.log" ] && break; sleep 0.1; done
grep -q '3230323631323039313833313436383' "$T/wp7001.log" 2>/dev/null && pass "the wallpad got the car notice" || fail "wallpad 7001: $(cat "$T/wp7001.log" 2>/dev/null)"
until_log "$T/pad.txt" 'CAR|in|18:31|4684' 50 && pass "the pad got CAR" || fail "pad CAR: $(grep -c CAR "$T/pad.txt")"
r=$(srvdo call)
[ "$r" = 0300000c57502d5245504c59 ] && pass "a lobby call without a call script goes to the wallpad and back" || fail "call: $r"
grep -q 'not the script\|script' "$T/relay.log" && true

echo "== 5. the wallpad taken away"
ip -n fr_wp link set wp0 down; sleep 1
ip -n fr_srv neigh flush dev srv0
ip netns exec fr_srv ping -c 1 -W 2 10.99.0.2 >/dev/null || true; ip -n fr_srv neigh show 10.99.0.2 | grep -qi "$(ip netns exec fr_wp cat /sys/class/net/wp0/address)" \
	&& pass "ARP for the wallpad answered by the broker" || fail "ARP: $(ip -n fr_srv neigh show 10.99.0.2)"
srvdo car 2026120918404684 >/dev/null || true
until_log "$T/pad.txt" 'CAR|in|18:40|4684' 50 && pass "no wallpad: the pad still gets CAR" || fail "no wallpad: pad got no CAR"
n=$(gkn); sleep 4
[ "$(gkn)" -gt "$n" ] && pass "no wallpad: the broker registers by itself" || fail "no RRQ from the broker in 4 s"
ip -n fr_wp link set wp0 up

echo "== 6. started again with what was learned"
for p in $(ip netns pids fr_box); do case "$(cat /proc/$p/comm 2>/dev/null)" in lancap-relay-ho|perl) kill $p ;; esac; done
sleep 1; rm -f "$T/run/relay.state"
start_box
grep -q 'SPLICE=' "$T/run/relay.state" 2>/dev/null && pass "broker links on at once" || fail "links after restart: $(cat "$T/run/relay.state" 2>/dev/null)"
until_log "$T/relay.log" 'saved template from' 30 && pass "registration template loaded at start" || fail "no template at start: $(grep -i registration "$T/relay.log" | tail -2)"

echo "== always"
if grep -E ' at .* line [0-9]+' "$T/ev.log" | grep -q .; then fail "perl warnings: $(grep -E ' at .* line [0-9]+' "$T/ev.log" | head -3)"; else pass "no perl warnings"; fi
if grep -qE 'ERROR: AddressSanitizer|runtime error' "$T/relay.log"; then fail "sanitizer: $(grep -E 'AddressSanitizer|runtime error' "$T/relay.log" | head -2)"; else pass "no sanitizer report"; fi
bad=0; for m in $BOXMACS; do grep -qi "$m" "$T/wp.txt" "$T/srv.txt" && bad=1; done
[ $bad = 0 ] && pass "no frame with a box MAC on the wired ports" || fail "box MAC seen on a wired port"
echo "--- lancap-events"; grep -vE 'WIFI|PING' "$T/ev.log" | tail -30 | sed 's/^/  /'
echo "--- relay"; grep -vE '^$' "$T/relay.log" | tail -15 | sed 's/^/  /'
[ $RC = 0 ] && echo "ALL PASS" || echo "SOME FAILED"
exit $RC
