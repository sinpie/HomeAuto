#!/bin/bash
# Test how lancap-events learns the wallpad address (fix 2026-12-07: after a LANcap power cycle the panels showed
# another address ending in .1) on the build host without the board (network namespaces).
#
#   [wa_srv] srv0 ──veth── wan0 [wa_box: lancap-bridge + lancap-events] lan0 ──veth── wp0 [wa_wp]
#   fake elevator server 10.99.0.1:7020                         fake wallpad 10.99.0.2 (wp0), extra address 10.99.0.9
#                                                               on wp0 (same MAC) and 10.99.0.7 on mv0 (macvlan, other MAC)
# Checks:
#   1. nothing proven: the first address seen is shown; a later different one (same or other MAC) does not replace it;
#   2. the wallpad's own elevator request proves its address: it replaces a wrong "seen" one; other senders never do;
#   3. after a restart the saved address is shown at once and frames from other addresses do not replace it;
#   4. a new proven address (the wallpad's request from another address) replaces the saved one;
#   5. the home floor guess comes only from a proven address;
#   6. the box itself sends nothing on the wallpad port (silent-port rule: no frame with a box MAC).
# "Seen" addresses are taken only after the port roles are confirmed (test-sides-netns.sh covers the roles).
# Namespaces wa_* (not lc_*): it can run beside the other netns tests. /run/lancap-poll-filter is shared with them.
# Run: sudo scripts/test-wallpad-addr-netns.sh     (needs iproute2 with tc, tcpdump, perl with Digest::SHA, python3)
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
	for n in wa_srv wa_wp wa_box; do ip netns del $n 2>/dev/null || true; done
	rm -rf "$T"
}
trap cleanup EXIT
for n in wa_srv wa_wp wa_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done

ip link add srv0 netns wa_srv type veth peer name wan0 netns wa_box
ip link add wp0 netns wa_wp type veth peer name lan0 netns wa_box
ip -n wa_srv addr add 10.99.0.1/24 dev srv0; ip -n wa_srv link set srv0 up
ip -n wa_wp addr add 10.99.0.2/24 dev wp0;  ip -n wa_wp link set wp0 up
ip -n wa_wp addr add 10.99.0.9/24 dev wp0   # a second address of the wallpad (same MAC)
ip -n wa_wp link add mv0 link wp0 type macvlan mode bridge
ip -n wa_wp addr add 10.99.0.7/24 dev mv0; ip -n wa_wp link set mv0 up   # another device behind the wallpad port
WP_MAC=$(ip -n wa_wp -br link show wp0 | awk '{print $3}')
echo "wallpad MAC $WP_MAC, other device MAC $(ip -n wa_wp -br link show mv0 | awk '{print $3}')"

cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
ELEV_POLL=1
ELEV_POLL_SEC=300
LEARN_FILE=$T/learned.conf
LEARN_REMOUNT=0
CTL_SOCKET=$T/ctl.sock
EOF
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_LOCAL_CONF="$T/none.conf"

cat > "$T/server.py" <<'EOF'
import socket
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("10.99.0.1", 7020)); s.listen(8)
while True:
    c, a = s.accept(); d = c.recv(64)
    if len(d) == 13 and d[0] == 0x2f and d[12] == 0xff:
        c.sendall(bytes.fromhex("000000000a1212020003000001") + bytes([12, 0]))
    c.close()
EOF
# the wallpad's own status request (source address argv[1], default 10.99.0.2)
cat > "$T/wallpad.py" <<'EOF'
import socket, sys
src = sys.argv[1] if len(sys.argv) > 1 else "10.99.0.2"
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind((src, __import__("random").randrange(50000, 51000))); s.connect(("10.99.0.1", 7020))
s.sendall(bytes.fromhex("2f01e005120a120101000000ff")); s.recv(64); s.close()
EOF
# frames from an address: ARP flushed first so a who-has ... tell <addr> goes out, then a ping
from_addr() {   # $1 = source address, $2 = interface
	ip -n wa_wp neigh flush dev "$2" 2>/dev/null || true
	local via="$1"; [ "$2" = wp0 ] || via="$2"   # the macvlan: by interface (both are on one subnet)
	ip netns exec wa_wp ping -c 2 -i 0.2 -W 1 -I "$via" 10.99.0.1 >/dev/null 2>&1 || true
	sleep 1
}
start_events() {   # $1 = log name
	ip netns exec wa_box ${EVENTS_CMD:-perl $SBIN/lancap-events} >"$T/$1.log" 2>&1 & EV=$!; PIDS+=($EV)
	sleep 2
	ip netns exec wa_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 >"$T/$1.pad" 2>&1 & PADPID=$!; PIDS+=($PADPID)
	sleep 2
}
stop_events() { kill $PADPID $EV 2>/dev/null || true; sleep 1; }
shown() { grep -o 'WALLPAD|[0-9.]*' "$T/$1.pad" | tail -1 | cut -d'|' -f2; }   # what the pad shows now
status() { ip netns exec wa_box sh -c "printf status | socat - UNIX-CONNECT:$T/ctl.sock" 2>/dev/null ||
	ip netns exec wa_box python3 -c "import socket,sys;s=socket.socket(socket.AF_UNIX);s.connect(sys.argv[1]);s.sendall(b'status');print(s.recv(65536).decode())" "$T/ctl.sock"; }

ip netns exec wa_box sh "$SBIN/lancap-bridge" start
# LANCAP_TEST_RELAY=1: the same test with lancap-relay forwarding instead of the kernel bridge (WALLPAD_PROXY.md)
if [ "${LANCAP_TEST_RELAY:-0}" = 1 ]; then
	# broker links on (as on the board): lancap-events reads the relay's state file from the same config
	printf 'WIRE_RELAY=1\nRELAY_STATE=%s\n' "$T/relay.state" >> "${LANCAP_CONF:-$T/lancap.conf}"
	# veth leaves TCP/UDP checksums to the NIC; a packet socket would forward them unfinished (real NICs finish them)
	ip netns exec wa_srv ethtool -K srv0 tx off >/dev/null; ip netns exec wa_wp ethtool -K wp0 tx off >/dev/null
	ip netns exec wa_box env LANCAP_CONF="${LANCAP_CONF:-$T/lancap.conf}" LANCAP_RELAY_BIN="$HERE/work/relay-build/lancap-relay-host" sh "$SBIN/lancap-relay-run" >"$T/relay.log" 2>&1 & PIDS+=($!)
	for i in $(seq 50); do grep -q forwarding "$T/relay.log" && break; sleep 0.1; done
	grep -q forwarding "$T/relay.log" && echo "(lancap-relay forwards instead of the bridge)" || { echo "FAIL lancap-relay did not start: $(cat "$T/relay.log")"; RC=1; }
fi
[ -e /run/lancap-poll-filter ] || { fail "no reply filter (kernel without tc clsact/u32?)"; exit 1; }
ip netns exec wa_srv python3 "$T/server.py" >"$T/server.log" 2>&1 & PIDS+=($!)
BOX_MACS=$(for i in lan0 wan0 br0; do ip -n wa_box -br link show $i 2>/dev/null | awk '{print $3}'; done)
ip netns exec wa_wp tcpdump -n -e -i wp0 -U -l >"$T/wp.txt" 2>/dev/null & PIDS+=($!)
sleep 1

echo "== 1. nothing learned yet: a wrong address seen first, then others"
start_events a
# Port roles (2026-12-07): nothing is learned from the wallpad port before its role is confirmed. With nothing learned
# that takes ARP requests for several addresses arriving from the apartment side (the complex gateway does this).
for i in 21 22 23 24 25; do ip netns exec wa_srv ping -c1 -W1 10.99.0.$i >/dev/null 2>&1 || true; done
grep -q 'ports confirmed: apartment wan0, wallpad lan0' "$T/a.log" && pass "port roles confirmed before learning" || fail "port roles not confirmed"
from_addr 10.99.0.9 wp0
[ "$(shown a)" = 10.99.0.9 ] && pass "first address seen is shown (not proven)" || fail "expected 10.99.0.9 shown, got '$(shown a)'"
from_addr 10.99.0.7 mv0
from_addr 10.99.0.2 wp0
[ "$(shown a)" = 10.99.0.9 ] && pass "a later seen address does not replace it" || fail "seen address replaced: '$(shown a)'"
grep -q 'home floor' "$T/a.log" && fail "home floor guessed from a seen address" || pass "no home floor guess from a seen address"
grep -q 'not taken: an address is already shown' "$T/a.log" && pass "ignored addresses are logged" || fail "no log line for the ignored address"

echo "== 2. the wallpad's own elevator request proves its address"
ip netns exec wa_wp python3 "$T/wallpad.py"; sleep 1
[ "$(shown a)" = 10.99.0.2 ] && pass "proven address replaces the seen one" || fail "expected 10.99.0.2 after the request, got '$(shown a)'"
grep -q 'home floor 0 (guess' "$T/a.log" && pass "home floor guessed from the proven address" || fail "no home floor guess from the proven address"
from_addr 10.99.0.9 wp0
from_addr 10.99.0.7 mv0
[ "$(shown a)" = 10.99.0.2 ] && pass "other addresses (same and other MAC) do not replace the proven one" || fail "proven address replaced: '$(shown a)'"
status | grep -q "wallpad address: 10.99.0.2 (proven, $WP_MAC)" && pass "status shows the proven address and MAC" || { fail "status line wrong"; status | grep wallpad; }
grep -q '^WP_IP=10.99.0.2$' "$T/learned.conf" && pass "proven address saved" || fail "learned.conf has no WP_IP=10.99.0.2"
stop_events

echo "== 3. restart (power cycle): the saved address stays, a link-flap burst from others does not replace it"
start_events b
from_addr 10.99.0.9 wp0
from_addr 10.99.0.7 mv0
[ "$(shown b)" = 10.99.0.2 ] && pass "saved address shown after restart and kept" || fail "after restart pad shows '$(shown b)'"
[ "$(grep -c 'WALLPAD|' "$T/b.pad")" -ge 1 ] && ! grep -q 'WALLPAD|10.99.0.[79]' "$T/b.pad" && pass "pad never got another address" || fail "pad got another WALLPAD"
[ "$(grep -c 'home floor' "$T/b.log")" = 1 ] && pass "home floor guessed once" || fail "home floor guessed $(grep -c 'home floor' "$T/b.log") times"

echo "== 4. the wallpad really moved: its request from a new address replaces the saved one"
ip -n wa_wp addr add 10.99.0.3/24 dev wp0
ip netns exec wa_wp python3 "$T/wallpad.py" 10.99.0.3; sleep 1
grep -E '10\.99\.0\.3' "$T/wp.txt" | head -8
[ "$(shown b)" = 10.99.0.3 ] && pass "new proven address replaces the saved one" || fail "expected 10.99.0.3, got '$(shown b)'"
grep -q 'changed from 10.99.0.2 to 10.99.0.3 (proven)' "$T/b.log" && pass "change logged" || fail "change not logged"
stop_events

echo "== 6. LEARN_WAIT (user 2026-12-16): only an address that lasts is learned (4 s here, 600 on the board)"
echo 'LEARN_WAIT=4' >> "$T/lancap.conf"
start_events c
from_addr 10.99.0.9 wp0     # a restarting wallpad: its default address for a moment ...
grep -q 'learning: the wallpad port shows 10.99.0.9' "$T/c.log" && pass "another address of the wallpad MAC: waits" || fail "no wait logged: $(grep learning "$T/c.log")"
from_addr 10.99.0.3 wp0     # ... then the learned one again
grep -q 'learning: 10.99.0.9 .* dropped .*: the learned address came again' "$T/c.log" && pass "the learned address again: the other one dropped" || fail "not dropped: $(grep learning "$T/c.log")"
sleep 4
from_addr 10.99.0.9 wp0
grep -q '^WP_IP=10.99.0.3$' "$T/learned.conf" && [ "$(shown c)" = 10.99.0.3 ] && pass "a short-lived address is not learned (saved and shown: 10.99.0.3)" || fail "learned.conf $(grep WP_IP "$T/learned.conf"), shown $(shown c)"
# a real wallpad has one address: the fake one drops its extra addresses (its kernel would probe neighbours from them)
ip -n wa_wp addr del 10.99.0.9/24 dev wp0; ip -n wa_wp addr del 10.99.0.3/24 dev wp0; ip -n wa_wp neigh flush dev wp0
ip netns exec wa_wp python3 "$T/wallpad.py"   # the wallpad's request from 10.99.0.2 (same MAC): another candidate
sleep 1
[ "$(shown c)" = 10.99.0.3 ] && grep -q '^WP_IP=10.99.0.3$' "$T/learned.conf" && pass "a request from another address: not proven at once" || fail "proven at once: shown $(shown c), $(grep WP_IP "$T/learned.conf")"
status | grep -q 'learning: 10.99.0.2 .* waiting for' && pass "status shows the waiting address" || fail "status: $(status | grep learning)"
sleep 4
ip netns exec wa_wp python3 "$T/wallpad.py"; sleep 1
grep -q '^WP_IP=10.99.0.2$' "$T/learned.conf" && [ "$(shown c)" = 10.99.0.2 ] && pass "the address that lasted 4 s is learned and shown" || fail "learned.conf $(grep WP_IP "$T/learned.conf"), shown $(shown c)"
grep -q 'learned values changed (10.99.0.2 .* lasted' "$T/c.log" && pass "change logged with how long it lasted" || fail "no log: $(grep 'learned values' "$T/c.log")"
stop_events
rm -f "$T/learned.conf"
start_events d
for i in 21 22 23 24 25; do ip netns exec wa_srv ping -c1 -W1 10.99.0.$i >/dev/null 2>&1 || true; done   # port roles (as in 1.)
ip netns exec wa_wp python3 "$T/wallpad.py"; sleep 1
[ ! -e "$T/learned.conf" ] && pass "nothing learned yet: the first request is not learned at once" || fail "learned at once: $(cat "$T/learned.conf")"
grep -q 'learning: the wallpad port shows 10.99.0.2 .*: learned if it lasts 4s' "$T/d.log" && pass "first address waits" || fail "$(grep learning "$T/d.log")"
sleep 4
from_addr 10.99.0.2 wp0     # ARP and ping only: the request was seen before, so the address is learned now
grep -q '^WP_IP=10.99.0.2$' "$T/learned.conf" 2>/dev/null && pass "first learning after it lasted (finished by an ARP of the same address)" || fail "not learned: $(grep learning "$T/d.log")"
from_addr 10.99.0.7 mv0; sleep 4.2; from_addr 10.99.0.7 mv0   # another MAC that lasts, but never asks the server itself
grep -q '^WP_IP=10.99.0.2$' "$T/learned.conf" && pass "another MAC that lasts without its own request is not learned" || fail "learned: $(grep WP_IP "$T/learned.conf")"
stop_events
sed -i '/^LEARN_WAIT=/d' "$T/lancap.conf"

echo "== 5. silent port: no frame from the box on the wallpad side"
sleep 1
N=0; for m in $BOX_MACS; do N=$((N + $(grep -c "^[0-9:.]* $m >" "$T/wp.txt" || true))); done
[ "$N" = 0 ] && pass "no frame with a box MAC reached the wallpad port" || fail "$N frames with a box MAC on the wallpad port"

[ $RC = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; echo "--- a.log"; cat "$T/a.log"; echo "--- b.log"; cat "$T/b.log"; for l in c d; do [ -e "$T/$l.log" ] && { echo "--- $l.log"; cat "$T/$l.log"; }; done; [ -e "$T/relay.log" ] && { echo "--- relay.log"; tail -30 "$T/relay.log"; }; }
exit $RC
