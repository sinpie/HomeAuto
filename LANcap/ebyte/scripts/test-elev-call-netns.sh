#!/bin/bash
# Test the elevator CALL path of lancap-events on the build host without the board (network namespaces).
#
#   [lc_srv] srv0 ──veth── wan0 [lc_box: lancap-bridge + lancap-events] lan0 ──veth── wp0 [lc_wp]
#   fake elevator server :7020                                                  fake wallpad
#   fake pad (tests/fake_pad.py --send) runs inside lc_box and sends pad -> LANcap command frames.
#
# Checks (user request 2026-12-06: the pad calls the elevator down/up):
#   1. CALL|D / CALL|U reach the server as the learned request with last byte 01 / 02, from the wallpad MAC, and the
#      pad gets ELEV|0|-1|1 / ELEV|0|1|1;
#   2. a second call within 10 s is refused (ELEVERR) and sends nothing (HOME_FLOOR=12: the first call ends at once
#      with the arrival, otherwise the second one would join the waiting call: test-broker-netns.sh);
#   3. frames with a wrong tag or a sequence gap drop the link and send nothing;
#   4. ELEV_CALL=0, the kill switch and a missing reply filter each refuse (ELEVERR) and send nothing;
#   5. the wallpad never sees a server answer to a poll port.
# Run: sudo scripts/test-elev-call-netns.sh     (needs iproute2 with tc, tcpdump, perl with Digest::SHA, python3)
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
WP_MAC=$(ip -n lc_wp -br link show wp0 | awk '{print $3}')

write_conf() {   # $1 = ELEV_CALL
	cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
ELEV_POLL=1
ELEV_CALL=$1
ELEV_POLL_SEC=300
HOME_FLOOR=12
LEARN_FILE=$T/learned.conf
LEARN_REMOUNT=0
EOF
}
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf"
write_conf 1

cat > "$T/server.py" <<'EOF'
import socket
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("10.99.0.1", 7020)); s.listen(8)
while True:
    c, a = s.accept(); d = c.recv(64)
    print(a[1], d.hex(), flush=True)
    if len(d) == 13 and d[0] == 0x2f and d[12] == 0xff:
        c.sendall(bytes.fromhex("000000000a1212020003000001") + bytes([12, 0]))      # status reply, floor 12
    elif len(d) == 13 and d[0] == 0x2f and d[12] in (1, 2):
        c.sendall(bytes.fromhex("000000000a1212020001000001"))                       # call accepted
    c.close()
EOF
cat > "$T/wallpad.py" <<'EOF'
import socket
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("10.99.0.2", __import__("random").randrange(50000, 51000))); s.connect(("10.99.0.1", 7020))
s.sendall(bytes.fromhex("2f01e005120a120101000000ff")); s.recv(64); s.close()
EOF
DOWN=2f01e005120a12010100000001
UP=2f01e005120a12010100000002
polls() { awk '$1 >= 40000 && $1 <= 40063 && $2 ~ /0[12]$/' "$T/server.log" | wc -l; }   # call requests only (status polls end in ff and are legitimate after a call)
calls() { awk -v r="$1" '$1 >= 40000 && $1 <= 40063 && $2 == r' "$T/server.log" | wc -l; }

echo "== bridge, server, events (ELEV_CALL=1)"
ip netns exec lc_box sh "$SBIN/lancap-bridge" start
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
[ -e /run/lancap-poll-filter ] || { fail "no reply filter"; exit 1; }
ip netns exec lc_srv python3 "$T/server.py" >"$T/server.log" 2>&1 & PIDS+=($!)
ip netns exec lc_srv tcpdump -n -e -i srv0 -U -l tcp >"$T/srv.txt" 2>/dev/null & PIDS+=($!)
ip netns exec lc_wp  tcpdump -n -e -i wp0  -U -l tcp >"$T/wp.txt"  2>/dev/null & PIDS+=($!)
sleep 1
ip netns exec lc_box ${EVENTS_CMD:-perl $SBIN/lancap-events} >"$T/events.log" 2>&1 & EV=$!; PIDS+=($EV)
sleep 2
echo "== the wallpad asks once (LANcap learns the request)"
ip netns exec lc_wp python3 "$T/wallpad.py"
sleep 7   # the wallpad's own connection must be older than 5 s

echo "== calls from the pad: D at 2 s, U at 6 s (too soon), U at 22 s"
ip netns exec lc_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 \
	--send CALL\|D@2 --send CALL\|U@6 --send CALL\|U@22 >"$T/pad.log" 2>&1 & PIDS+=($!)
sleep 30
[ "$(calls $DOWN)" = 1 ] && pass "down call reached the server once (request = learned prefix + 01)" || fail "down call count $(calls $DOWN)"
[ "$(calls $UP)" = 1 ] && pass "up call reached the server once (the one 4 s after the first was refused)" || fail "up call count $(calls $UP)"
grep -q 'ELEV|0|-1|1' "$T/pad.log" && pass "pad got ELEV|0|-1|1 (down call accepted)" || { fail "no down acceptance on the pad"; cat "$T/pad.log"; }
grep -q 'ELEV|0|1|1' "$T/pad.log" && pass "pad got ELEV|0|1|1 (up call accepted)" || fail "no up acceptance on the pad"
[ "$(grep -c 'ELEVERR' "$T/pad.log")" = 1 ] && pass "the too-soon call was answered with ELEVERR" || fail "expected exactly 1 ELEVERR, got $(grep -c 'ELEVERR' "$T/pad.log")"
BAD=$(grep -E '\.(4000[0-9]|400[1-5][0-9]|4006[0-3]) > ' "$T/srv.txt" | grep -vc "^[0-9:.]* $WP_MAC >" || true)
[ "$BAD" = 0 ] && pass "all call frames carry the wallpad MAC" || fail "$BAD frames with another source MAC"
grep -E '\.7020 > .*\.(4000[0-9]|400[1-5][0-9]|4006[0-3]):' "$T/wp.txt" | grep -q . && fail "a server answer reached the wallpad port" || pass "no server answer reached the wallpad port"
grep -q 'call failed\|call not sent: the server' "$T/events.log" && { fail "unexpected call failure"; grep call "$T/events.log"; } || pass "no call failures logged"

echo "== forged frames drop the link and send nothing"
sleep 12
N=$(polls)
ip netns exec lc_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 --send CALL\|D@2@badtag >"$T/pad2.log" 2>&1 & PIDS+=($!)
sleep 6
grep -q 'wrong sequence number or tag' "$T/events.log" && pass "wrong tag dropped the link" || fail "wrong tag not rejected"
sleep 6
ip netns exec lc_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 --send CALL\|D@2@badseq >"$T/pad3.log" 2>&1 & PIDS+=($!)
sleep 6
[ "$(grep -c 'wrong sequence number or tag' "$T/events.log")" = 2 ] && pass "sequence gap dropped the link" || fail "sequence gap not rejected"
[ "$(polls)" = "$N" ] && pass "forged frames sent nothing" || fail "a forged frame caused a server connection"

echo "== kill switch"
sleep 8
N=$(polls)
touch /run/lancap-poll-off
ip netns exec lc_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 --send CALL\|D@2 >"$T/pad4.log" 2>&1 & PIDS+=($!)
sleep 6
grep -q 'ELEVERR' "$T/pad4.log" && grep -q 'call not sent: kill switch' "$T/events.log" && pass "kill switch refuses the call" || fail "kill switch did not refuse"
[ "$(polls)" = "$N" ] && pass "kill switch: nothing sent" || fail "kill switch: server connection seen"
rm -f /run/lancap-poll-off

echo "== ELEV_CALL=0"
kill $EV 2>/dev/null || true; sleep 1
write_conf 0
ip netns exec lc_box ${EVENTS_CMD:-perl $SBIN/lancap-events} >"$T/events2.log" 2>&1 & EV=$!; PIDS+=($EV)
sleep 2
N=$(polls)
ip netns exec lc_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 --send CALL\|D@2 >"$T/pad5.log" 2>&1 & PIDS+=($!)
sleep 6
grep -q 'ELEVERR' "$T/pad5.log" && grep -q 'ELEV_CALL is off' "$T/events2.log" && pass "ELEV_CALL=0 refuses the call" || fail "ELEV_CALL=0 did not refuse"
[ "$(polls)" = "$N" ] && pass "ELEV_CALL=0: nothing sent" || fail "ELEV_CALL=0: server connection seen"

echo "== no reply filter"
kill $EV 2>/dev/null || true; sleep 1
write_conf 1
rm -f /run/lancap-poll-filter
ip netns exec lc_box ${EVENTS_CMD:-perl $SBIN/lancap-events} >"$T/events3.log" 2>&1 & EV=$!; PIDS+=($EV)
sleep 2
N=$(polls)
ip netns exec lc_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 --send CALL\|D@2 >"$T/pad6.log" 2>&1 & PIDS+=($!)
sleep 6
grep -q 'ELEVERR' "$T/pad6.log" && pass "no filter: the call is refused" || fail "no filter: not refused"
[ "$(polls)" = "$N" ] && pass "no filter: nothing sent" || fail "no filter: server connection seen"

ip netns exec lc_box sh "$SBIN/lancap-bridge" stop
[ $RC = 0 ] && echo "ALL PASSED" || echo "SOME FAILED"
exit $RC
