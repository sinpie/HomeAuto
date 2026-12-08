#!/bin/bash
# Test lancap-bridge and lancap-stream on the build host without the board.
#
#   [ns lc_srv] srv0 ──veth── wan0 [ns lc_box: lancap-bridge] lan0 ──veth── wp0 [ns lc_wp]
#   "apartment server"                                                         "wallpad"
#
# Checks: ping both ways, the box never sends its own frames (endpoint captures contain only
# server/wallpad MACs), LLDP/EAPOL/multicast pass, br0 has no address and sent nothing,
# lancap-stream (to the "PC", here a file on the build host) carries both directions, stop removes the bridge.
# Run: sudo scripts/test-bridge-netns.sh      (needs iproute2, tcpdump, ethtool, python3)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
for t in ip tcpdump ethtool python3; do command -v $t >/dev/null || { echo "missing: $t" >&2; exit 1; }; done

T="$(mktemp -d)"
PIDS=()
RC=0
fail() { echo "FAIL $*"; RC=1; }
cleanup() {
	for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
	wait 2>/dev/null || true
	for n in lc_srv lc_wp lc_box; do ip netns del $n 2>/dev/null || true; done
	rm -rf "$T"
}
trap cleanup EXIT
for n in lc_srv lc_wp lc_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done

ip link add srv0 netns lc_srv type veth peer name wan0 netns lc_box
ip link add wp0 netns lc_wp type veth peer name lan0 netns lc_box
ip -n lc_srv addr add 10.99.0.1/24 dev srv0; ip -n lc_srv link set srv0 up
ip -n lc_wp addr add 10.99.0.2/24 dev wp0;  ip -n lc_wp link set wp0 up
SRV_MAC=$(ip -n lc_srv -br link show srv0 | awk '{print $3}')
WP_MAC=$(ip -n lc_wp -br link show wp0 | awk '{print $3}')

cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
EOF

echo "== start bridge"
ip netns exec lc_box env LANCAP_CONF="$T/lancap.conf" sh "$SBIN/lancap-bridge" start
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

ip netns exec lc_srv tcpdump -q -n -i srv0 -U -w "$T/srv.pcap" 2>/dev/null & PIDS+=($!)
ip netns exec lc_wp  tcpdump -q -n -i wp0  -U -w "$T/wp.pcap"  2>/dev/null & PIDS+=($!)
ip netns exec lc_box env LANCAP_CONF="$T/lancap.conf" sh "$SBIN/lancap-stream" >"$T/box.pcap" 2>"$T/cap.log" & PIDS+=($!)
sleep 2

echo "== traffic"
ip netns exec lc_wp  ping -c 3 -i 0.2 -W 1 10.99.0.1 >/dev/null && echo "PASS ping wallpad -> server" || fail "ping wallpad -> server"
ip netns exec lc_srv ping -c 3 -i 0.2 -W 1 10.99.0.2 >/dev/null && echo "PASS ping server -> wallpad" || fail "ping server -> wallpad"
ip netns exec lc_wp python3 "$HERE/scripts/test_frames.py" send wp0
if [ "${TEST_MUTATE:-0}" = 1 ]; then
	# Self-test of the checks: make the box transmit on its own. Every "own frames" check must FAIL.
	echo "== MUTATION: box gets an address and pings"
	ip -n lc_box link set br0 arp on
	ip -n lc_box addr add 10.99.0.3/24 dev br0
	ip netns exec lc_box ping -c 2 -W 1 10.99.0.1 >/dev/null || true
fi
sleep 2

echo "== bridge state"
ADDR=$(ip -n lc_box -o addr show dev br0 | wc -l)
[ "$ADDR" = 0 ] && echo "PASS br0 has no address" || { fail "br0 has addresses:"; ip -n lc_box addr show dev br0; }
BR_TX=$(ip netns exec lc_box cat /sys/class/net/br0/statistics/tx_packets)
[ "$BR_TX" = 0 ] && echo "PASS br0 sent 0 frames of its own" || fail "br0 tx_packets=$BR_TX"
for i in wan0 lan0; do
	ip netns exec lc_box ethtool -k $i | grep '^generic-receive-offload: off' >/dev/null && echo "PASS $i GRO off" || fail "$i GRO not off"
done

for p in "${PIDS[@]}"; do kill -INT "$p" 2>/dev/null || true; done
wait 2>/dev/null || true
PIDS=()
BOX_PCAP="$T/box.pcap"
[ -s "$BOX_PCAP" ] || { fail "lancap-stream sent nothing:"; cat "$T/cap.log"; exit 1; }

echo "== frames"
python3 "$HERE/scripts/test_frames.py" check "$T/srv.pcap" "$T/wp.pcap" "$BOX_PCAP" "$SRV_MAC" "$WP_MAC" || RC=1

echo "== stop bridge"
ip netns exec lc_box env LANCAP_CONF="$T/lancap.conf" sh "$SBIN/lancap-bridge" stop
ip -n lc_box link show br0 >/dev/null 2>&1 && fail "br0 still exists" || echo "PASS br0 removed"
exit $RC
