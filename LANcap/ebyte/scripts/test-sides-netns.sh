#!/bin/bash
# Test the port-role detection of lancap-events (cables plugged the other way round, user request 2026-12-07).
#   [lc_srv] srv0 ──veth── wan0 [lc_box: lancap-bridge + lancap-events] lan0 ──veth── wp0 [lc_wp]
# lancap.conf says the opposite (WAN_IF=lan0, LAN_IF=wan0), as after the power cycle seen on the board 2026-12-07.
# Checks:
#   1. nothing learned: ARP requests for several addresses arriving on wan0 -> roles swapped, written to the sides file,
#      reply filter moved to lan0, lancap-events started again with the swapped roles;
#   2. after that the wallpad's request is learned and the poll works (replies to our ports never reach the wallpad);
#   3. learned values but roles not confirmed: NO poll leaves; a learned MAC (gateway on wan0 / wallpad on lan0) swaps,
#      then polls work;
#   4. a link going down/up on a port drops the confirmation until frames confirm it again;
#   5. correct config: confirmed without a swap; SIDES=fixed with the wrong config: nothing is ever sent.
# Run: sudo scripts/test-sides-netns.sh     (needs iproute2 with tc, tcpdump, perl, python3, ping)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
for t in ip tc tcpdump perl python3 ping; do command -v $t >/dev/null || { echo "missing: $t" >&2; exit 1; }; done

T="$(mktemp -d)"
PIDS=()
RC=0
fail() { echo "FAIL $*"; RC=1; }
pass() { echo "PASS $*"; }
# the daemon of THIS test only (it re-executes itself under the same pid; other tests' daemons and builds are left alone)
kill_ns_events() {
	local p
	for p in $(ip netns pids lc_box 2>/dev/null); do
		grep -qa 'lancap-events' "/proc/$p/cmdline" 2>/dev/null && kill "$p" 2>/dev/null
	done
	return 0
}
cleanup() {
	for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
	kill_ns_events
	wait 2>/dev/null || true
	for n in lc_srv lc_wp lc_box; do ip netns del $n 2>/dev/null || true; done
	rm -f /run/lancap-poll-filter /run/lancap-poll-off
	rm -rf "$T"
}
trap cleanup EXIT
for n in lc_srv lc_wp lc_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
rm -f /run/lancap-poll-filter /run/lancap-poll-off

ip link add srv0 netns lc_srv type veth peer name wan0 netns lc_box
ip link add wp0 netns lc_wp type veth peer name lan0 netns lc_box
ip -n lc_srv addr add 10.99.0.1/24 dev srv0; ip -n lc_srv link set srv0 up
ip -n lc_wp addr add 10.99.0.2/24 dev wp0;  ip -n lc_wp link set wp0 up

conf() {   # WAN LAN [extra line]
	cat > "$T/lancap.conf" <<EOF
WAN_IF=$1
LAN_IF=$2
ELEV_POLL=1
ELEV_CALL=1
ELEV_POLL_SEC=5
ELEV_POLL_FAST=1
ELEV_POLL_HOLD=4
HOME_FLOOR=15
CTL_SOCKET=$T/ctl.sock
LEARN_FILE=$T/learned.conf
LEARN_REMOUNT=0
${3:-}
EOF
}
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_CTL_SOCKET="$T/ctl.sock" LANCAP_SIDES="$T/sides"
export LANCAP_LOCAL_CONF="$T/none.conf"

cat > "$T/server.py" <<'EOF'
import socket, time
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("10.99.0.1", 7020)); s.listen(8)
while True:
    c, a = s.accept(); d = c.recv(64)
    print("%.2f" % time.time(), a[1], d.hex(), flush=True)
    if len(d) == 13 and d[0] == 0x2f and d[12] == 0xff:
        c.sendall(bytes.fromhex("000000000a1212020003000001") + bytes([12, 0]))
    c.close()
EOF
cat > "$T/wallpad.py" <<'EOF'
import socket
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("10.99.0.2", __import__("random").randrange(50000, 51000))); s.connect(("10.99.0.1", 7020))
s.sendall(bytes.fromhex("2f01e005120a120101000000ff")); s.recv(64); s.close()
EOF
# The wallpad's capture: replies to the poll ports must never arrive there.
ip netns exec lc_wp tcpdump -l -n -i wp0 'tcp src port 7020 and dst portrange 40000-40063' >"$T/wp_leak.log" 2>/dev/null & PIDS+=($!)
ip netns exec lc_srv python3 "$T/server.py" >"$T/server.log" 2>&1 & PIDS+=($!)

polls() { awk '$2 >= 40000 && $2 <= 40063' "$T/server.log" | wc -l; }
ctl() { ip netns exec lc_box ${CTL_CMD:-perl $SBIN/lancap-ctl} "$@"; }
filter_on() { ip netns exec lc_box tc filter show dev "$1" egress 2>/dev/null | grep -q drop; }
EV=
start_events() {   # log file
	ip netns exec lc_box ${EVENTS_CMD:-perl $SBIN/lancap-events} >"$1" 2>&1 & EV=$!; PIDS+=($EV)
	sleep 2
}
stop_events() { kill $EV 2>/dev/null || true; kill_ns_events; sleep 1; }
pad() {   # name
	ip netns exec lc_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 >"$T/$1.log" 2>&1 &
	PIDS+=($!); eval "PID_$1=$!"
}
arps() { for i in 11 12 13 14 15; do ip netns exec lc_srv ping -c1 -W1 10.99.0.$i >/dev/null 2>&1 || true; done; }

echo "== 1. wrong config, nothing learned: ARP requests from the apartment side swap the roles"
conf lan0 wan0
ip netns exec lc_box sh "$SBIN/lancap-bridge" start >/dev/null
# LANCAP_TEST_RELAY=1: the same test with lancap-relay forwarding instead of the kernel bridge (WALLPAD_PROXY.md)
if [ "${LANCAP_TEST_RELAY:-0}" = 1 ]; then
	# broker links on (as on the board): lancap-events reads the relay's state file from the same config
	printf 'WIRE_RELAY=1\nRELAY_STATE=%s\n' "$T/relay.state" >> "${LANCAP_CONF:-$T/lancap.conf}"
	# veth leaves TCP/UDP checksums to the NIC; a packet socket would forward them unfinished (real NICs finish them)
	ip netns exec lc_srv ethtool -K srv0 tx off >/dev/null; ip netns exec lc_wp ethtool -K wp0 tx off >/dev/null
	ip netns exec lc_box env LANCAP_CONF="${LANCAP_CONF:-$T/lancap.conf}" LANCAP_RELAY_BIN="$HERE/work/relay-build/lancap-relay-host" sh "$SBIN/lancap-relay-run" >"$T/relay.log" 2>&1 & PIDS+=($!)
	for i in $(seq 50); do grep -q forwarding "$T/relay.log" && break; sleep 0.1; done
	grep -q forwarding "$T/relay.log" && echo "(lancap-relay forwards instead of the bridge)" || { echo "FAIL lancap-relay did not start: $(cat "$T/relay.log")"; RC=1; }
fi
filter_on wan0 && pass "bridge put the reply filter on wan0 (the config's wallpad port)" || fail "no filter on wan0"
start_events "$T/ev1.log"
ctl status | grep -q 'not confirmed yet' && pass "roles not confirmed at start" || { fail "status at start"; ctl status; }
arps
sleep 4
grep -q 'cables are the other way round (ARP requests for' "$T/ev1.log" && pass "ARP pattern on wan0 detected as the apartment side" || { fail "no swap"; cat "$T/ev1.log"; }
grep -q '^WAN_IF=wan0$' "$T/sides" && grep -q '^LAN_IF=lan0$' "$T/sides" && pass "sides file: WAN_IF=wan0, LAN_IF=lan0" || fail "sides file wrong"
filter_on lan0 && ! filter_on wan0 && pass "reply filter moved to lan0 (and gone from wan0)" || fail "filter not moved"
grep -q 'ports: apartment wan0, wallpad lan0 (from' "$T/ev1.log" && pass "lancap-events started again with the swapped roles" || fail "no restart with swapped roles"
ctl status | grep -q 'ports: apartment wan0, wallpad lan0 (swapped from lancap.conf.*confirmed' && pass "status: swapped and confirmed" || { fail "status after swap"; ctl status; }

echo "== 2. learned after the swap: the poll works"
pad A
sleep 1
ip netns exec lc_wp python3 "$T/wallpad.py"
sleep 8
[ "$(polls)" -ge 1 ] && pass "polls reach the server ($(polls))" || { fail "no polls"; cat "$T/ev1.log"; }
grep -q 'ELEV|12|0|0' "$T/A.log" && pass "panel got ELEV|12|0|0" || fail "panel got no ELEV"
grep -q 'WALLPAD|10.99.0.2' "$T/A.log" && pass "panel got the wallpad address" || fail "no WALLPAD line"
[ ! -s "$T/wp_leak.log" ] && pass "no reply to a poll port reached the wallpad" || { fail "replies leaked to the wallpad"; cat "$T/wp_leak.log"; }
kill $PID_A 2>/dev/null || true

echo "== 3a. the wallpad's port stored in the learned set (WP_IF): the roles are known at once after a restart"
grep -q '^WP_IF=lan0$' "$T/learned.conf" && pass "learned set keeps the wallpad's port (WP_IF=lan0)" || { fail "no WP_IF in the learned set"; cat "$T/learned.conf"; }
stop_events
rm -f "$T/sides"
ip netns exec lc_box sh "$SBIN/lancap-bridge" start >/dev/null
start_events "$T/ev3a.log"
sleep 2
ctl status | grep -q 'wallpad lan0.*stored: wallpad on lan0' && pass "started swapped and confirmed from the stored port" || { fail "stored port not used"; ctl status | head -3; }
pad S
N0=$(polls)
sleep 8
[ "$(polls)" -gt "$N0" ] && pass "polls without waiting for frames" || fail "no polls with the stored port"
kill $PID_S 2>/dev/null || true

echo "== 3. learned values without the port, wrong config again: nothing leaves until a learned MAC proves the roles"
stop_events
rm -f "$T/sides"
sed -i '/^WP_IF=/d' "$T/learned.conf"
ip netns exec lc_box sh "$SBIN/lancap-bridge" start >/dev/null
start_events "$T/ev3.log"
pad B
N0=$(polls)
sleep 8
[ "$(polls)" = "$N0" ] && pass "no poll while the roles are not confirmed" || fail "polled with unconfirmed roles"
ctl status | grep -q 'poll: wait' && pass "poll mode wait" || { fail "poll mode not wait"; ctl status | head -3; }
ip netns exec lc_srv ping -c1 -W1 10.99.0.2 >/dev/null 2>&1 || true
sleep 3
# the ping brings the gateway's frames to wan0 and the wallpad's answer to lan0: whichever capture is read first decides
grep -qE 'cables are the other way round \(the (gateway MAC arrives on wan0|wallpad MAC arrives on lan0)\)' "$T/ev3.log" && pass "learned MACs swap the roles" || { fail "no swap from the learned MACs"; cat "$T/ev3.log"; }
pad C
sleep 8
[ "$(polls)" -gt "$N0" ] && pass "polls start after the swap" || fail "no polls after the swap"
grep -q 'ELEV|12|0|0' "$T/C.log" && pass "panel got ELEV after the swap" || fail "panel got no ELEV after the swap"

echo "== 4. a link down/up drops the confirmation until frames confirm it again"
ip -n lc_wp link set wp0 down; sleep 1; ip -n lc_wp link set wp0 up; sleep 3
grep -q 'the link on lan0 went down or up' "$T/ev3.log" && pass "link change noticed" || fail "link change not noticed"
ctl status | grep -q 'not confirmed yet' && pass "roles unconfirmed after the link change" || { fail "still confirmed"; ctl status | head -2; }
sleep 3   # frames within 3 s of a link change do not vote (they may predate it)
ip netns exec lc_wp python3 "$T/wallpad.py"
sleep 3
ctl status | grep -q 'ports: apartment wan0, wallpad lan0.*confirmed (the' && pass "confirmed again by the frames that arrive" || { fail "not confirmed again"; ctl status | head -2; }
kill $PID_B $PID_C 2>/dev/null || true

echo "== 5a. correct config: confirmed without a swap"
stop_events
rm -f "$T/sides"
conf wan0 lan0
ip netns exec lc_box sh "$SBIN/lancap-bridge" start >/dev/null
start_events "$T/ev5.log"
pad D
ip netns exec lc_srv ping -c1 -W1 10.99.0.2 >/dev/null 2>&1 || true
sleep 3
grep -q 'ports confirmed: apartment wan0, wallpad lan0' "$T/ev5.log" && pass "correct config confirmed" || { fail "not confirmed"; cat "$T/ev5.log"; }
grep -q 'other way round' "$T/ev5.log" && fail "swapped a correct config" || pass "no swap with the correct config"
[ ! -e "$T/sides" ] && pass "no sides file written" || fail "sides file written"
kill $PID_D 2>/dev/null || true

echo "== 5b. SIDES=fixed with the wrong config: never sends"
stop_events
conf lan0 wan0 SIDES=fixed
ip netns exec lc_box sh "$SBIN/lancap-bridge" start >/dev/null
start_events "$T/ev6.log"
pad E
N0=$(polls)
ip netns exec lc_srv ping -c1 -W1 10.99.0.2 >/dev/null 2>&1 || true
sleep 8
grep -q 'SIDES=fixed: nothing is sent' "$T/ev6.log" && pass "fixed: wrong cables reported" || { fail "fixed: no report"; cat "$T/ev6.log"; }
[ "$(polls)" = "$N0" ] && pass "fixed: nothing sent" || fail "fixed: polled with the wrong roles"
[ ! -e "$T/sides" ] && pass "fixed: no sides file" || fail "fixed: sides file written"
kill $PID_E 2>/dev/null || true

grep -hE 'Use of uninitialized|line [0-9]+\.$' "$T"/ev*.log && fail "Perl warnings in the logs" || pass "no Perl warnings"
stop_events
ip netns exec lc_box sh "$SBIN/lancap-bridge" stop
[ $RC = 0 ] && echo "ALL PASSED" || echo "SOME FAILED"
exit $RC
