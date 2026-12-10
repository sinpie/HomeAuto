#!/bin/bash
# Test the registration keep-alive of lancap-relay (WALLPAD_PROXY.md §4.8) on the build host without the board.
#
#   [ns lr_srv] srv0 10.99.0.1 ──veth── wan0 [ns lr_box: lancap-relay] lan0 ──veth── wp0 10.99.0.2 [ns lr_wp]
#
# A fake gatekeeper answers RRQ (first byte 0e) with RCF (12, same requestSeqNum) and logs what it gets. Checks: the
# wallpad's first RRQ goes to the server; the next one (other number, same bytes) is answered by the broker with the
# server's RCF and the wallpad's number (valid checksums: the wallpad's socket gets it) and the server sees nothing;
# the broker registers by itself every RAS_IVAL seconds with the wallpad's newest number and the wallpad never sees
# that RCF; a call (ARQ) and a changed RRQ go to the server; when the server stops answering, the broker gives up after
# 3 tries and the wallpad's next RRQ goes to the server again; the template is saved, and after a restart with the
# wallpad's cable out the broker registers by itself from it.
# Run: sudo scripts/test-ras-netns.sh   (scripts/build-relay.sh host first; needs iproute2, python3, ethtool)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
BIN="$HERE/work/relay-build/lancap-relay-host"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
[ -x "$BIN" ] || { echo "build it first: scripts/build-relay.sh host" >&2; exit 1; }

T="$(mktemp -d)"
RC=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; RC=1; }
cleanup() {
	for n in lr_srv lr_wp lr_box; do ip netns pids $n 2>/dev/null | xargs -r kill -9 2>/dev/null || true; done
	for n in lr_srv lr_wp lr_box; do ip netns del $n 2>/dev/null || true; done
	rm -rf "$T"
}
trap cleanup EXIT
for n in lr_srv lr_wp lr_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
ip link add srv0 netns lr_srv type veth peer name wan0 netns lr_box
ip link add wp0 netns lr_wp type veth peer name lan0 netns lr_box
ip -n lr_srv addr add 10.99.0.1/24 dev srv0; ip -n lr_srv link set srv0 up
ip -n lr_wp addr add 10.99.0.2/24 dev wp0; ip -n lr_wp link set wp0 up
ip netns exec lr_srv ethtool -K srv0 tx off >/dev/null; ip netns exec lr_wp ethtool -K wp0 tx off >/dev/null
WPMAC=$(ip netns exec lr_wp cat /sys/class/net/wp0/address)
printf 'WP_IP=10.99.0.2\nWP_MAC=%s\n' "$WPMAC" > "$T/learned.conf"
cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
WIRE_RELAY=1
LEARN_FILE=$T/learned.conf
RELAY_STATE=$T/relay.state
RAS_IVAL=3
RAS_RUN=$T/ras.run
EOF
export LANCAP_CONF="$T/lancap.conf" LANCAP_LOCAL_CONF="$T/none"

# fake gatekeeper: answers RRQ/ARQ unless $T/mute exists; logs "<first byte> <seq> <payload hex>"
cat > "$T/gk.py" <<'EOF'
import socket, sys, os
d = sys.argv[1]
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(("10.99.0.1", 1719))
while True:
    p, a = s.recvfrom(2048)
    with open(d + "/gk.log", "a") as f: f.write("%02x %d %s\n" % (p[0], p[2] << 8 | p[3], p.hex()))
    if os.path.exists(d + "/mute"): continue
    if p[0] == 0x0e: s.sendto(bytes([0x12, 0xc0]) + p[2:4] + b"RCF-body-0123456789" * 3, a)
    elif p[0] == 0x26: s.sendto(bytes([0x2a, 0x00]) + p[2:4] + b"ACF", a)
EOF
# fake wallpad: one request "kind seq [variant]"; prints the reply hex or "none"
cat > "$T/wp.py" <<'EOF'
import socket, sys
kind, seq = int(sys.argv[1], 16), int(sys.argv[2]); var = sys.argv[3] if len(sys.argv) > 3 else "A"
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("10.99.0.2", 31719)); s.settimeout(1.5)
s.sendto(bytes([kind, 0x80, seq >> 8, seq & 255]) + ("RRQ-body-%s-SHN" % var).encode() * 4, ("10.99.0.1", 1719))
try:
    p = s.recv(2048); print(p.hex())
except socket.timeout: print("none")
# anything more within 1 s would be a reply the wallpad did not ask for
s.settimeout(1)
try:
    p = s.recv(2048); print("EXTRA", p.hex())
except socket.timeout: pass
EOF
ip netns exec lr_srv python3 "$T/gk.py" "$T" &
ip netns exec lr_box sh "$SBIN/lancap-bridge" start >/dev/null
ip netns exec lr_box env LANCAP_RELAY_BIN="$BIN" sh "$SBIN/lancap-relay-run" >>"$T/relay.log" 2>&1 &
for i in $(seq 50); do grep -q 'forwarding wan0' "$T/relay.log" 2>/dev/null && break; sleep 0.1; done
ip netns exec lr_wp ping -c 2 -i 0.2 -W 1 10.99.0.1 >/dev/null || fail "ping through the relay"
for i in $(seq 30); do [ -e "$T/relay.state" ] && break; sleep 0.1; done
grep -q '^RAS_PORT=1719$' "$T/relay.state" 2>/dev/null && pass "broker links on, registration port 1719" || fail "state: $(cat "$T/relay.state" 2>/dev/null)"
wp() { ip netns exec lr_wp python3 "$T/wp.py" "$@"; }
gkn() { [ -e "$T/gk.log" ] && wc -l < "$T/gk.log" || echo 0; }
seqhex() { printf '%04x' "$1"; }

echo "== first RRQ: to the server"
r=$(wp 0e 100)
[ "$(gkn)" = 1 ] && [[ "$r" == 12c0$(seqhex 100)* ]] && pass "server answered the first RRQ" || fail "first RRQ: gk=$(gkn) reply=$r"

echo "== next RRQ: answered by the broker"
r=$(wp 0e 101)
[ "$(gkn)" = 1 ] && pass "server saw nothing" || fail "server got $(gkn) requests"
[[ "$r" == 12c0$(seqhex 101)* ]] && pass "wallpad got the RCF with its own number (checksums valid)" || fail "reply: $r"
[[ "$r" != *EXTRA* ]] && pass "no extra reply" || fail "extra reply: $r"

echo "== the broker registers by itself"
sleep 3.5
own=$(sed -n 2p "$T/gk.log" 2>/dev/null)
[ "${own%% *}" = 0e ] && [ "$(echo "$own" | cut -d' ' -f2)" = 101 ] && pass "broker RRQ with the wallpad's newest number (101)" || fail "broker RRQ: $own"
first=$(sed -n 1p "$T/gk.log" | cut -d' ' -f3); ownp=$(echo "$own" | cut -d' ' -f3)
[ "${first:0:4}${first:8}" = "${ownp:0:4}${ownp:8}" ] && pass "same bytes apart from the number" || fail "payload differs"
sleep 3
n=$(gkn); [ "$n" -ge 3 ] && [ "$(sed -n 3p "$T/gk.log" | cut -d' ' -f2)" = 102 ] && pass "next broker RRQ uses a new number (102)" || fail "third request: $(sed -n 3p "$T/gk.log")"

echo "== call and a changed RRQ go through"
r=$(wp 26 103)
[ "$(grep -c '^26 103 ' "$T/gk.log")" = 1 ] && [[ "$r" == 2a00* ]] && pass "ARQ to the server and its answer back" || fail "ARQ: $r gk=$(gkn)"
r=$(wp 0e 104 B)
[ "$(grep -c '^0e 104 ' "$T/gk.log")" = 1 ] && [[ "$r" == 12c0$(seqhex 104)* ]] && pass "changed RRQ to the server" || fail "changed RRQ: $r"
r=$(wp 0e 105 B)
[ "$(grep -c '^0e 105 ' "$T/gk.log")" = 0 ] && [[ "$r" == 12c0$(seqhex 105)* ]] && pass "the changed RRQ is the new template" || fail "after change: $r gk=$(gkn)"

echo "== server stops answering"
touch "$T/mute"
sleep 14
grep -q 'no answer from the server' "$T/relay.log" && pass "broker gave up after 3 tries" || fail "no give-up: $(tail -3 "$T/relay.log")"
rm -f "$T/mute"
r=$(wp 0e 106 B)
[ "$(grep -c '^0e 106 ' "$T/gk.log")" -ge 1 ] && [[ "$r" == 12c0$(seqhex 106)* ]] && pass "the wallpad's next RRQ went to the server (and its reply to the wallpad)" || fail "after give-up: $r gk=$(gkn)"

for p in $(ip netns pids lr_box); do [ "$(cat /proc/$p/comm 2>/dev/null)" = lancap-relay-ho ] && kill -USR1 $p; done
sleep 0.3
grep 'registration' "$T/relay.log" | tail -4

echo "== without the wallpad, after a restart: the saved template"
grep -q '^RRQ=' "$T/ras.run" 2>/dev/null && grep -q '^RCF=' "$T/ras.run" && pass "template saved (tmpfs copy)" || fail "no ras.run: $(ls "$T")"
# a reboot: tmpfs is gone, lancap-events had copied it to flash next to the learned set
mv "$T/ras.run" "$T/ras.conf"
for p in $(ip netns pids lr_box); do [ "$(cat /proc/$p/comm 2>/dev/null)" = lancap-relay-ho ] && kill -TERM $p; done
sleep 0.5
ip -n lr_wp link set wp0 down
n0=$(gkn)
ip netns exec lr_box sh "$SBIN/lancap-bridge" start >/dev/null 2>&1 || true
ip netns exec lr_box env LANCAP_RELAY_BIN="$BIN" sh "$SBIN/lancap-relay-run" >>"$T/relay2.log" 2>&1 &
sleep 8
grep -q 'saved template' "$T/relay2.log" && pass "the restarted broker took the saved template" || fail "relay2: $(tail -5 "$T/relay2.log")"
new=$(sed -n "$((n0 + 1))p" "$T/gk.log" 2>/dev/null)
[ "${new%% *}" = 0e ] && [ "$(echo "$new" | cut -d' ' -f2)" -gt 106 ] && pass "it registers by itself with the wallpad's cable out ($(echo "$new" | cut -d' ' -f2))" || fail "no RRQ from the broker: $new"
grep -q 'confirmed the broker' "$T/relay2.log" && pass "the server confirmed the broker's RRQ" || fail "not confirmed: $(grep registration "$T/relay2.log")"
sleep 3.5
[ "$(($(gkn) - n0))" -ge 2 ] && pass "and keeps registering every RAS_IVAL without the wallpad" || fail "only $(($(gkn) - n0)) RRQs"
[ $RC = 0 ] && echo "ALL PASS" || echo "SOME FAILED"
exit $RC
