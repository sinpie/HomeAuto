#!/bin/bash
# Test the state broker of lancap-events (several panels, store, SUB/GET, call joining, arrival) without the board.
# Same network namespaces as test-elev-call-netns.sh; the fake server answers with the floor/state in $T/car ("12 0").
#
# Checks (user rules 2026-12-06, LANcap/ebyte/BROKER.md):
#   1. three panels at once (two v1, one v2): every poll result reaches all of them; the v2 panel gets ST lines;
#   2. GET/SUB never reach the server (50 GETs with the poll stopped by the kill switch: 0 server connections),
#      and a stale elevator value is answered as "-";
#   3. CALL from two panels while the first is on its way, and from a third while it waits: exactly ONE call frame
#      reaches the server; v1 panels get ELEV|0|-1|1, the v2 panel RES|CALL|JOIN|D;
#   4. arrival: the car standing at our floor with state 01 (not 0) for 4 replies ends the wait (ELEV|15|0|2 to all,
#      ST|call|arrived to v2) — the case seen on the real server 2026-12-06 23:29 KST;
#   5. a panel that stops reading does not hold up the others;
#   6. a new connection from the address of a connected panel replaces it; PANEL_MAX refuses one more;
#   7. lancap-ctl status / get work; no panel connected = no polls.
# Run: sudo scripts/test-broker-netns.sh     (needs iproute2 with tc, tcpdump, perl with Digest::SHA, python3)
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

cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
ELEV_POLL=1
ELEV_CALL=1
ELEV_POLL_SEC=6
ELEV_POLL_FAST=1
ELEV_POLL_HOLD=8
HOME_FLOOR=15
PANEL_MAX=4
CTL_SOCKET=$T/ctl.sock
LEARN_FILE=$T/learned.conf
LEARN_REMOUNT=0
EOF
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_CTL_SOCKET="$T/ctl.sock"
echo "12 0" > "$T/car"

cat > "$T/server.py" <<EOF
import socket, time
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("10.99.0.1", 7020)); s.listen(8)
while True:
    c, a = s.accept(); d = c.recv(64)
    print("%.2f" % time.time(), a[1], d.hex(), flush=True)
    fl, st = map(int, open("$T/car").read().split())
    if len(d) == 13 and d[0] == 0x2f and d[12] == 0xff:
        c.sendall(bytes.fromhex("000000000a1212020003000001") + bytes([fl & 0xff, st]))
    elif len(d) == 13 and d[0] == 0x2f and d[12] in (1, 2):
        c.sendall(bytes.fromhex("000000000a1212020001000001"))
    c.close()
EOF
cat > "$T/wallpad.py" <<'EOF'
import socket
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("10.99.0.2", __import__("random").randrange(50000, 51000))); s.connect(("10.99.0.1", 7020))
s.sendall(bytes.fromhex("2f01e005120a120101000000ff")); s.recv(64); s.close()
EOF
reqs() { awk '$2 >= 40000 && $2 <= 40063' "$T/server.log" | wc -l; }
calls() { awk '$2 >= 40000 && $2 <= 40063 && $3 ~ /0[12]$/' "$T/server.log" | wc -l; }
pad() {   # name, address, extra args...
	local n=$1 a=$2; shift 2
	ip netns exec lc_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 --bind "$a" "$@" >"$T/$n.log" 2>&1 &
	PIDS+=($!); eval "PID_$n=$!"
}
ctl() { ip netns exec lc_box ${CTL_CMD:-perl $SBIN/lancap-ctl} "$@"; }

echo "== start: bridge, server, events; the wallpad asks once"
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
sleep 1
ip netns exec lc_box ${EVENTS_CMD:-perl $SBIN/lancap-events} >"$T/events.log" 2>&1 & EV=$!; PIDS+=($EV)
sleep 2
ip netns exec lc_wp python3 "$T/wallpad.py"
sleep 6
N0=$(reqs)
[ "$N0" = 0 ] && pass "no panel connected: no polls" || fail "$N0 polls without a panel"

echo "== three panels: A, B (v1), C (v2, SUB)"
pad A 127.0.0.2
pad B 127.0.0.3
pad C 127.0.0.4 --send SUB@1
sleep 9
for n in A B; do grep -q 'ELEV|12|0|0' "$T/$n.log" && pass "panel $n (v1) got ELEV|12|0|0" || { fail "panel $n got no ELEV"; cat "$T/$n.log"; }; done
grep -q 'ST|elev|12,0|' "$T/C.log" && pass "panel C (v2) got ST|elev|12,0" || { fail "panel C got no ST|elev"; cat "$T/C.log"; }
grep -q 'ST|wallpad|10.99.0.2|' "$T/C.log" && pass "SUB answered with the stored wallpad address" || fail "no ST|wallpad after SUB"
# a panel counts as v1 until its SUB arrives: only lines after the first ST count
awk '/ST\|/{v2=1} v2 && /ELEV\|/' "$T/C.log" | grep -q . && fail "the v2 panel got v1 ELEV lines after SUB" || pass "after SUB the v2 panel gets ST lines only"
ctl status >"$T/status.txt" && grep -q 'panels 3/4 connected' "$T/status.txt" && pass "lancap-ctl status: 3 panels" || { fail "lancap-ctl status"; cat "$T/status.txt"; }
ctl get elev | grep -q '^ST|elev|12,0|' && pass "lancap-ctl get elev" || fail "lancap-ctl get elev"

echo "== GET never reaches the server (poll stopped by the kill switch)"
touch /run/lancap-poll-off
sleep 23   # the elevator value goes stale 3 x 6 s + 3 s after its last confirmation
N1=$(reqs)
GETS=(); for i in $(seq 1 50); do GETS+=(--send "GET|elev@$((i / 10 + 1)).$((i % 10))"); done
pad G 127.0.0.5 "${GETS[@]}"
sleep 8
[ "$(reqs)" = "$N1" ] && pass "50 GETs: 0 server connections" || fail "GET caused $(( $(reqs) - N1 )) server connections"
[ "$(grep -c 'ST|elev|' "$T/G.log")" -ge 50 ] && pass "50 GETs answered from the store" || fail "only $(grep -c 'ST|elev|' "$T/G.log") GET answers"
grep -q 'ST|elev|-|' "$T/G.log" && pass "a stale elevator value is answered as -" || fail "stale value not shown as -"
kill $PID_G 2>/dev/null || true
rm -f /run/lancap-poll-off
sleep 3

echo "== calls: A then B while it is on its way, C while it waits"
pad A 127.0.0.2 --send CALL\|D@2
sleep 0.3
pad B 127.0.0.3 --send CALL\|D@2
sleep 0.2
pad C 127.0.0.4 --send SUB@1 --send CALL\|U@7
sleep 10
[ "$(calls)" = 1 ] && pass "exactly one call reached the server" || fail "$(calls) calls reached the server"
grep -q 'replaced by a new connection from the same address' "$T/events.log" && pass "same address replaces the old connection" || fail "no replacement logged"
for n in A B; do grep -q 'ELEV|0|-1|1' "$T/$n.log" && pass "panel $n got ELEV|0|-1|1" || { fail "panel $n: no call answer"; cat "$T/$n.log"; }; done
grep -q 'ELEVERR' "$T/A.log" "$T/B.log" && fail "a joined call got ELEVERR" || pass "no ELEVERR for joined calls"
grep -q 'RES|CALL|JOIN|D' "$T/C.log" && pass "panel C (v2): RES|CALL|JOIN|D" || { fail "panel C: no JOIN"; cat "$T/C.log"; }
grep -q 'ST|call|wait,D|' "$T/C.log" && pass "panel C: ST|call|wait,D" || fail "panel C: no ST|call|wait,D"

echo "== arrival: the car stands at our floor with state 01"
echo "15 1" > "$T/car"
sleep 12
for n in A B; do grep -q 'ELEV|15|0|2' "$T/$n.log" && pass "panel $n got the arrival ELEV|15|0|2" || fail "panel $n: no arrival"; done
grep -q 'ST|call|arrived|' "$T/C.log" && pass "panel C: ST|call|arrived" || fail "panel C: no ST|call|arrived"
echo "12 0" > "$T/car"

echo "== a panel that stops reading does not hold up the others"
pad S 127.0.0.6 --stall
sleep 1
grep -q 'refused: 4 panels connected' "$T/events.log" && fail "S refused (PANEL_MAX counts wrong)" || true
B0=$(grep -c 'ELEV|' "$T/B.log")
sleep 10
[ "$(grep -c 'ELEV|' "$T/B.log")" -gt "$B0" ] && pass "panel B keeps receiving while S does not read" || fail "panel B stopped receiving"
pad X 127.0.0.7
sleep 2
grep -q 'refused: 4 panels connected' "$T/events.log" && pass "PANEL_MAX=4: a fifth panel is refused" || fail "fifth panel not refused"

echo "== no panel: no polls"
kill $PID_A $PID_B $PID_C $PID_S $PID_X 2>/dev/null || true
sleep 3
N2=$(reqs); sleep 14
[ "$(reqs)" = "$N2" ] && pass "all panels gone: no polls" || fail "polls without panels"
grep -E 'Use of uninitialized|line [0-9]+\.$|died|ended' "$T/events.log" && fail "warnings or errors in the log" || pass "no Perl warnings in the log"
kill -0 $EV && pass "lancap-events still running" || fail "lancap-events died"

ip netns exec lc_box sh "$SBIN/lancap-bridge" stop
[ $RC = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; echo "--- events.log"; cat "$T/events.log"; }
exit $RC
