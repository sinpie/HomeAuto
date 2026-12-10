#!/bin/bash
# Test the elevator status poll of lancap-events on the build host without the board (network namespaces).
#
#   [lc_srv] srv0 ──veth── wan0 [lc_box: lancap-bridge + lancap-events] lan0 ──veth── wp0 [lc_wp]
#   fake elevator server :7020                                                  fake wallpad
#
# Checks (the user-approved scope: read-only status query, nothing else):
#   1. the poll learns the request from the wallpad's own query and then queries on its own;
#   2. every poll frame carries the wallpad MAC and goes to the server only;
#   3. the wallpad port never sees a server answer to a poll port and the wallpad never answers (no RST);
#   4. without the reply filter nothing is sent; the kill switch stops the poll; the poll sends status requests only.
# Run: sudo scripts/test-elev-poll-netns.sh     (needs iproute2 with tc, tcpdump, perl with Digest::SHA, python3)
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

cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
ELEV_POLL=1
ELEV_POLL_SEC=5
LEARN_FILE=$T/learned.conf
LEARN_REMOUNT=0
EOF
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf"

# fake elevator server: logs "<peer source port> <request hex>", answers a status request with floor 12
cat > "$T/server.py" <<'EOF'
import socket
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("10.99.0.1", 7020)); s.listen(8)
while True:
    c, a = s.accept(); d = c.recv(64)
    print(a[1], d.hex(), flush=True)
    if len(d) == 13 and d[0] == 0x2f and d[12] == 0xff:
        c.sendall(bytes.fromhex("000000000a1212020003000001") + bytes([12, 0]))
    c.close()
EOF
# fake wallpad: one status request from a normal socket (a source port 50000-50999, new each time like the real wallpad), like the real wallpad's screen poll
cat > "$T/wallpad.py" <<'EOF'
import socket
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("10.99.0.2", __import__("random").randrange(50000, 51000))); s.connect(("10.99.0.1", 7020))
import sys
req = sys.argv[1] if len(sys.argv) > 1 else "2f01e005120a120101000000ff"
s.sendall(bytes.fromhex(req))
print("wallpad got", s.recv(64).hex(), flush=True); s.close()
EOF

echo "== bridge with poll filter"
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
[ -e /run/lancap-poll-filter ] && pass "bridge installed the reply filter" || { fail "no reply filter (kernel without tc clsact/u32?)"; exit 1; }
ip netns exec lc_box tc filter show dev lan0 egress

ip netns exec lc_srv python3 "$T/server.py" >"$T/server.log" 2>&1 & PIDS+=($!)
ip netns exec lc_srv tcpdump -n -e -i srv0 -U -l tcp >"$T/srv.txt" 2>/dev/null & PIDS+=($!)
ip netns exec lc_wp  tcpdump -n -e -i wp0  -U -l tcp >"$T/wp.txt"  2>/dev/null & PIDS+=($!)
sleep 1
ip netns exec lc_box ${EVENTS_CMD:-perl $SBIN/lancap-events} >"$T/events.log" 2>&1 & EV=$!; PIDS+=($EV)
sleep 2
ip netns exec lc_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 >"$T/pad.log" 2>&1 & PIDS+=($!)
sleep 3
echo "== the wallpad asks once"
ip netns exec lc_wp python3 "$T/wallpad.py"
echo "== wait 25 s for polls"
sleep 25
POLLS=$(awk '$1 >= 40000 && $1 <= 40063' "$T/server.log" | wc -l)
echo "server saw $POLLS poll connections"
[ "$POLLS" -ge 3 ] && pass "poll queried on its own ($POLLS times)" || fail "expected >= 3 poll connections, got $POLLS"
awk '$1 >= 40000 && $1 <= 40063 && $2 != "2f01e005120a120101000000ff"' "$T/server.log" | grep -q . && fail "poll sent something other than the learned status request" || pass "every poll request equals the wallpad's own status request"
[ "$(grep -c 'ELEV|12|0|0' "$T/pad.log")" -ge 3 ] && pass "pad received ELEV events from polls" || { fail "pad did not get >= 3 ELEV|12|0|0"; cat "$T/pad.log"; }
# frames from the box: wallpad source MAC, towards the server
P=$(grep -c "$WP_MAC" "$T/srv.txt" || true)
BAD=$(grep -E '\.(4000[0-9]|400[1-5][0-9]|4006[0-3]) > ' "$T/srv.txt" | grep -vc "^[0-9:.]* $WP_MAC >" || true)
[ "$BAD" = 0 ] && pass "all poll frames carry the wallpad MAC" || fail "$BAD poll frames with another source MAC"
# wallpad port: no server answers to poll ports, no RST from the wallpad
grep -E '\.7020 > .*\.(4000[0-9]|400[1-5][0-9]|4006[0-3]):' "$T/wp.txt" | grep -q . && fail "a server answer to a poll port reached the wallpad port" || pass "no poll answer reached the wallpad port"
grep -E 'Flags \[R' "$T/srv.txt" | grep -q "$WP_MAC" && fail "the wallpad sent a RST" || pass "no RST from the wallpad"
grep -q 'poll failed\|switched off' "$T/events.log" && { fail "poll reported failures"; grep 'poll' "$T/events.log"; } || pass "no poll failures logged"

echo "== learned values: saved only on change, used again after a restart"
LF="$T/learned.conf"
[ -f "$LF" ] && [ "$(stat -c %a "$LF")" = 600 ] && pass "learned values saved (mode 600)" || fail "learned file missing or not mode 600"
saves() { grep -c 'learned values saved' "$T/events.log" || true; }
# once for the values, once more when the confirmed wallpad port (WP_IF) is added (it may come with the first save)
S0=$(saves)
[ "$S0" -ge 1 ] && [ "$S0" -le 2 ] && grep -q '^WP_IF=' "$LF" && pass "saved once (+ once for the wallpad port)" || fail "expected 1-2 saves with WP_IF, got $S0"
ip netns exec lc_wp python3 "$T/wallpad.py" >/dev/null; sleep 1
[ "$(saves)" = "$S0" ] && pass "an unchanged request does not rewrite the file" || fail "unchanged request rewrote the file"
ip netns exec lc_wp python3 "$T/wallpad.py" 2f01e005120a120201000000ff >/dev/null; sleep 1
[ "$(saves)" = $((S0 + 1)) ] && grep -q '^REQ=2f01e005120a120201000000ff$' "$LF" && pass "a changed request is learned and saved" || fail "changed request not saved"
kill $EV 2>/dev/null || true; sleep 1
B=$(awk '$1 >= 40000 && $1 <= 40063' "$T/server.log" | wc -l)
ip netns exec lc_box ${EVENTS_CMD:-perl $SBIN/lancap-events} >"$T/events2.log" 2>&1 & EV=$!; PIDS+=($EV)
sleep 2
ip netns exec lc_wp ping -c 2 -i 0.2 -W 1 10.99.0.1 >/dev/null || true   # the box learns the wallpad address from this
sleep 1
ip netns exec lc_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 >"$T/pad2.log" 2>&1 & PIDS+=($!)
sleep 40   # a poll on a TIME_WAIT port fails once and is retried (10 s, 20 s)
A=$(awk '$1 >= 40000 && $1 <= 40063 && $2 == "2f01e005120a120201000000ff"' "$T/server.log" | wc -l)
grep -q 'loaded the learned status request' "$T/events2.log" && pass "learned values loaded after the restart" || fail "nothing loaded after the restart"
[ "$A" -ge 1 ] && pass "polls the server again without any wallpad request (restart)" || { fail "no poll after the restart"; echo "--- events2.log"; tail -15 "$T/events2.log"; echo "--- server.log"; tail -5 "$T/server.log"; }
[ "$(grep -c 'learned values saved' "$T/events2.log" || true)" = 0 ] && pass "loading does not write" || fail "restart rewrote the file"
# the C daemon sends CAPS right after that first PING (pad protocol 2026-12-10), the Perl one does not
grep -q "PING x1 (seq 1)" "$T/pad2.log" && { grep -q "seq 2: WALLPAD|10.99.0.2" "$T/pad2.log" || { grep -q "seq 2: CAPS|1|" "$T/pad2.log" && grep -q "seq 3: WALLPAD|10.99.0.2" "$T/pad2.log"; }; } && pass "pad gets PING (seq 1) before WALLPAD (seq 2, or 3 after CAPS)" || { fail "WALLPAD did not follow a PING"; cat "$T/pad2.log"; }

echo "== kill switch"
touch /run/lancap-poll-off; sleep 7; N1=$(wc -l < "$T/server.log"); sleep 14; N2=$(wc -l < "$T/server.log")
[ "$N1" = "$N2" ] && pass "kill switch stops the poll" || fail "polls continued with the kill switch set"
rm -f /run/lancap-poll-off

echo "== no reply filter -> nothing is sent"
rm -f /run/lancap-poll-filter; sleep 2; N1=$(wc -l < "$T/server.log"); sleep 40; N2=$(wc -l < "$T/server.log")
[ "$N1" = "$N2" ] && pass "no frame without the reply filter" || fail "poll sent without the filter marker"
grep -q "reply filter missing" "$T/events2.log" && pass "missing filter is logged" || fail "missing filter not logged"

echo "== stop removes the filter"
ip netns exec lc_box sh "$SBIN/lancap-bridge" stop
ip netns exec lc_box tc qdisc show dev lan0 2>/dev/null | grep -q clsact && fail "clsact still on lan0" || pass "filter removed on stop"
[ $RC = 0 ] && echo "ALL PASSED" || echo "SOME FAILED"
exit $RC
