#!/bin/bash
# Test lancap-relay (WALLPAD_PROXY.md, way U) on the build host without the board.
#
#   [ns rl_srv] srv0 ──veth── wan0 [ns rl_box: lancap-bridge, then lancap-relay] lan0 ──veth── wp0 [ns rl_wp]
#
# Checks: the relay takes the ports out of br0 and forwards both ways (ping, TCP, a UDP burst) with no frame twice and
# no loss; the box's own frames (a packet socket on wan0, as lancap-events sends) are not forwarded to the other port;
# STP frames are not forwarded, LLDP is; while a port is back in br0 the relay forwards nothing (no duplicates); after
# kill -9 "lancap-bridge attach" (systemd ExecStopPost) brings the bridge back and traffic flows; the relay starts again.
# Run: sudo scripts/test-relay-netns.sh   (scripts/build-relay.sh host first; needs iproute2, tcpdump, python3)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
BIN="$HERE/work/relay-build/lancap-relay-host"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
[ -x "$BIN" ] || { echo "build it first: scripts/build-relay.sh host" >&2; exit 1; }

T="$(mktemp -d)"
PIDS=()
RC=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; RC=1; }
cleanup() {
	for p in "${PIDS[@]}"; do kill -9 "$p" 2>/dev/null || true; done
	wait 2>/dev/null || true
	for n in rl_srv rl_wp rl_box; do ip netns del $n 2>/dev/null || true; done
	rm -rf "$T"
}
trap cleanup EXIT
for n in rl_srv rl_wp rl_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
ip link add srv0 netns rl_srv type veth peer name wan0 netns rl_box
ip link add wp0 netns rl_wp type veth peer name lan0 netns rl_box
ip -n rl_srv addr add 10.99.0.1/24 dev srv0; ip -n rl_srv link set srv0 up
ip -n rl_wp addr add 10.99.0.2/24 dev wp0; ip -n rl_wp link set wp0 up
# veth hands frames on with the TCP/UDP checksum left for the NIC (CHECKSUM_PARTIAL); a packet socket then forwards
# them unfinished. Real NICs deliver finished checksums, so make the test ends compute them as a wire would.
ip netns exec rl_srv ethtool -K srv0 tx off >/dev/null; ip netns exec rl_wp ethtool -K wp0 tx off >/dev/null
printf 'WAN_IF=wan0\nLAN_IF=lan0\n' > "$T/lancap.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_LOCAL_CONF="$T/none"
box() { ip netns exec rl_box "$@"; }
masters() { box sh -c 'for i in wan0 lan0; do [ -e /sys/class/net/$i/master ] && echo $i; done' | wc -l; }
start_relay() {
	# not through box(): a backgrounded function is a subshell, and its pid is not the relay's
	ip netns exec rl_box env LANCAP_RELAY_BIN="$BIN" sh "$SBIN/lancap-relay-run" >>"$T/relay.log" 2>&1 & RPID=$!; PIDS+=($RPID)
	for i in $(seq 50); do [ "$(grep -c 'forwarding wan0' "$T/relay.log")" -ge "$1" ] && return 0; sleep 0.1; done
	fail "relay did not start: $(cat "$T/relay.log")"
}
# count echo requests from the wallpad seen by the server in a capture
pings() { tcpdump -n -r "$1" 'icmp[icmptype] == icmp-echo and src host 10.99.0.2' 2>/dev/null | wc -l; }

box sh "$SBIN/lancap-bridge" start >/dev/null
printf 'WIRE_RELAY=1\n' >> "$T/lancap.conf"
box sh "$SBIN/lancap-relay-run" check && pass "WIRE_RELAY=1: the unit's check says start" || fail "check refused WIRE_RELAY=1"
printf 'WIRE_RELAY=0\n' >> "$T/lancap.conf"
box sh "$SBIN/lancap-relay-run" check && fail "check said start with WIRE_RELAY=0" || pass "WIRE_RELAY=0: the unit is skipped"

echo "== relay on"
start_relay 1
[ "$(masters)" = 0 ] && pass "both ports out of br0" || fail "ports still in br0: $(masters)"
ip netns exec rl_srv tcpdump -n -i srv0 -U -w "$T/srv1.pcap" 2>/dev/null & TD1=$!; PIDS+=($TD1)
ip netns exec rl_wp tcpdump -n -i wp0 -U -w "$T/wp1.pcap" 2>/dev/null & TD2=$!; PIDS+=($TD2)
sleep 1
ip netns exec rl_wp ping -c 20 -i 0.05 -W 1 10.99.0.1 >"$T/ping1.txt" && pass "ping wallpad -> server through the relay" || fail "ping: $(tail -2 "$T/ping1.txt")"
ip netns exec rl_srv ping -c 5 -i 0.1 -W 1 10.99.0.2 >/dev/null && pass "ping server -> wallpad" || fail "ping server -> wallpad"
grep -q ' 0% packet loss' "$T/ping1.txt" && pass "no loss" || fail "loss: $(grep loss "$T/ping1.txt")"
grep -q 'DUP' "$T/ping1.txt" && fail "duplicate replies" || pass "no duplicate replies"
# TCP and a UDP burst (as many as a call's peak several times over)
ip netns exec rl_srv python3 -c '
import socket; s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("10.99.0.1", 7020)); s.listen(1)
c, _ = s.accept(); d = b""
while len(d) < 200000:
    x = c.recv(65536)
    if not x: break
    d += x
c.sendall(b"%d" % len(d)); c.close()' & SP=$!; PIDS+=($SP); sleep 0.5
R=$(ip netns exec rl_wp python3 -c '
import socket; s = socket.create_connection(("10.99.0.1", 7020), timeout=5); s.sendall(bytes(range(256)) * 782); s.shutdown(socket.SHUT_WR); print(s.recv(64).decode())')
[ "$R" = 200192 ] && pass "TCP: 200 KB wallpad -> server through the relay" || fail "TCP: got '$R'"
ip netns exec rl_srv python3 -c '
import socket, time; s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(("10.99.0.1", 40000)); s.settimeout(2); n = 0
try:
    while True: s.recv(2048); n += 1
except socket.timeout: pass
open("'"$T"'/udp.txt", "w").write(str(n))' & UP=$!; PIDS+=($UP); sleep 0.3
ip netns exec rl_wp python3 -c '
import socket, time; s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
for i in range(2000): s.sendto(b"x" * 36, ("10.99.0.1", 40000)); time.sleep(0.0005) if i % 10 == 0 else None'
wait $UP 2>/dev/null || true
N=$(cat "$T/udp.txt" 2>/dev/null || echo 0)
[ "$N" -ge 1990 ] && [ "$N" -le 2000 ] && pass "UDP burst: $N of 2000 (no duplicates, loss <= 0.5 %)" || fail "UDP burst: $N of 2000"
# the box's own frame on wan0 (as lancap-events' wire_send) must not appear on the wallpad side
box python3 -c '
import socket; s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW); s.bind(("wan0", 0))
s.send(bytes.fromhex("ffffffffffff02aabbccddee") + b"\x88\xb5" + b"OWNFRAME" + bytes(44))'
# STP (01:80:c2:00:00:00) is not forwarded, LLDP (..0e) is
ip netns exec rl_srv python3 -c '
import socket; s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW); s.bind(("srv0", 0))
s.send(bytes.fromhex("0180c2000000") + bytes.fromhex("02aabbccdd01") + bytes.fromhex("0026") + b"STPFRAME" + bytes(44))
s.send(bytes.fromhex("0180c200000e") + bytes.fromhex("02aabbccdd02") + b"\x88\xcc" + b"LLDPFRAME" + bytes(43))'
sleep 1
kill -INT $TD1 $TD2 2>/dev/null || true; wait $TD1 $TD2 2>/dev/null || true
grep -aq OWNFRAME "$T/wp1.pcap" && fail "the box's own frame was forwarded" || pass "the box's own frame is not forwarded"
grep -aq STPFRAME "$T/wp1.pcap" && fail "STP was forwarded" || pass "STP not forwarded (as the kernel bridge)"
grep -aq LLDPFRAME "$T/wp1.pcap" && pass "LLDP forwarded (as the kernel bridge)" || fail "LLDP not forwarded"
P=$(pings "$T/srv1.pcap"); [ "$P" = 20 ] && pass "server saw each echo request once (20)" || fail "server saw $P echo requests"

echo "== a port back in br0: the relay stops forwarding (no duplicates)"
box ip link set wan0 master br0; box ip link set lan0 master br0; sleep 0.5
grep -q 'in a bridge again' "$T/relay.log" && pass "relay noticed the bridge" || fail "relay did not notice"
ip netns exec rl_srv tcpdump -n -i srv0 -U -w "$T/srv2.pcap" 2>/dev/null & TP=$!; sleep 1
ip netns exec rl_wp ping -c 10 -i 0.05 -W 1 10.99.0.1 >"$T/ping2.txt" && pass "ping through the kernel bridge" || fail "ping (bridge)"
sleep 0.5; kill -INT $TP; wait $TP 2>/dev/null || true
P=$(pings "$T/srv2.pcap"); [ "$P" = 10 ] && pass "each echo request once while bridged (10)" || fail "server saw $P echo requests while bridged"

echo "== relay killed: the bridge carries the traffic"
box ip link set wan0 nomaster; box ip link set lan0 nomaster; sleep 0.3
kill -9 $RPID; wait $RPID 2>/dev/null || true
ip netns exec rl_wp ping -c 2 -W 1 10.99.0.1 >/dev/null 2>&1 && fail "traffic flowed with nothing forwarding?" || pass "nothing forwards after the kill (as expected before ExecStopPost)"
T0=$(date +%s.%N); box sh "$SBIN/lancap-bridge" attach >/dev/null
ip netns exec rl_wp ping -c 3 -i 0.2 -W 1 10.99.0.1 >/dev/null && pass "after lancap-bridge attach the kernel bridge forwards again" || fail "no traffic after attach"
[ "$(masters)" = 2 ] && pass "both ports in br0 again" || fail "ports in br0: $(masters)"

echo "== relay starts again"
start_relay 2
[ "$(masters)" = 0 ] && pass "ports out of br0 again" || fail "ports still in br0"
ip netns exec rl_wp ping -c 5 -i 0.1 -W 1 10.99.0.1 >"$T/ping3.txt" && ! grep -q DUP "$T/ping3.txt" && pass "ping through the restarted relay, no duplicates" || fail "ping after restart: $(tail -2 "$T/ping3.txt")"
kill -USR1 $RPID; sleep 0.3
grep -q 'frames (' "$T/relay.log" && pass "SIGUSR1 logs the counters" || fail "no counters"
kill -TERM $RPID; wait $RPID 2>/dev/null || true
grep -q 'stopped' "$T/relay.log" && pass "SIGTERM: clean stop" || fail "no clean stop"
grep -q 'not sent\b' "$T/relay.log" && grep -E -q '\(([1-9][0-9]*) not sent' "$T/relay.log" && fail "frames not sent: $(grep 'not sent' "$T/relay.log" | tail -1)" || pass "no frame failed to send"

[ $RC = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; cat "$T/relay.log"; }
exit $RC
