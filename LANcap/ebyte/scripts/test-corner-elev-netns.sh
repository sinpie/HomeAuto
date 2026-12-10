#!/bin/bash
# Corner cases of the elevator poll and calls of lancap-events: how the fake server answers (tests/corner_elev.py) and
# bursts of calls from several pads. lancap-events is started for each case (fresh failure counters).
#
#   [ce_srv] srv0 10.99.0.1 ──veth── wan0 [ce_box: lancap-bridge + lancap-events] lan0 ──veth── wp0 10.99.0.2 [ce_wp]
#
# The learned set is given (as after a restart): the poll starts when a pad connects. Checks:
#   1. the server's reply in one segment, reply and FIN back to back, and the reply in two segments 1 ms apart: the pad
#      gets the floor, no poll failure;
#   2. a server that never answers: 'poll failed: timeout', the box resets the connection, backs off 10 s, then polls
#      again and the answer reaches the pad;
#   3. a server that resets: 'poll failed: RST from the server', no timeout afterwards;
#   4. an answer that comes after the poll gave up is not taken;
#   5. three pads call in the same millisecond and one pad sends 10 CALLs at once: exactly one call reaches the
#      server, the v1 pads get ELEV|0|-1|1, the v2 pad RES|CALL|OK or JOIN, nobody is refused.
# Works with any daemon: EVENTS_CMD (default: the Perl one).
# Run: sudo scripts/test-corner-elev-netns.sh     (as the other netns tests: flock /tmp/lancap-netns.lock ...)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
for t in ip tc tcpdump perl python3; do command -v $t >/dev/null || { echo "missing: $t" >&2; exit 1; }; done

T="$(mktemp -d)"
RC=0
cleanup() {
	[ -n "${CORNER_KEEP:-}" ] && { mkdir -p "$CORNER_KEEP"; cp -r "$T"/. "$CORNER_KEEP"/ 2>/dev/null || true; }
	for n in ce_srv ce_wp ce_box; do ip netns pids $n 2>/dev/null | xargs -r kill -9 2>/dev/null || true; done
	wait 2>/dev/null || true
	for n in ce_srv ce_wp ce_box; do ip netns del $n 2>/dev/null || true; done
	rm -f /run/lancap-poll-filter /run/lancap-poll-off
	rm -rf "$T"
}
trap cleanup EXIT
for n in ce_srv ce_wp ce_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
rm -f /run/lancap-poll-filter /run/lancap-poll-off
ip link add srv0 netns ce_srv type veth peer name wan0 netns ce_box
ip link add wp0 netns ce_wp type veth peer name lan0 netns ce_box
ip -n ce_srv addr add 10.99.0.1/24 dev srv0; ip -n ce_srv link set srv0 up
ip -n ce_wp addr add 10.99.0.2/24 dev wp0; ip -n ce_wp link set wp0 up
WPMAC=$(ip netns exec ce_wp cat /sys/class/net/wp0/address)
SRVMAC=$(ip netns exec ce_srv cat /sys/class/net/srv0/address)
printf 'WP_IP=10.99.0.2\nWP_MAC=%s\nSRV_IP=10.99.0.1\nHOP_MAC=%s\nREQ=2f01e005120a120101000000ff\nWP_IF=lan0\n' "$WPMAC" "$SRVMAC" > "$T/learned.conf"
cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
ELEV_POLL=1
ELEV_CALL=1
ELEV_POLL_SEC=5
ELEV_POLL_FAST=1
ELEV_POLL_HOLD=3
HOME_FLOOR=15
LEARN_FILE=$T/learned.conf
LEARN_REMOUNT=0
SETTINGS_FILE=$T/settings.conf
CTL_SOCKET=$T/ctl.sock
WIFI_RUN=$T
EOF
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_LOCAL_CONF="$T/none.conf" LANCAP_SIDES="$T/sides" LANCAP_CTL_SOCKET="$T/ctl.sock"

ip netns exec ce_box sh "$SBIN/lancap-bridge" start >/dev/null
[ -e /run/lancap-poll-filter ] || { echo "FAIL no reply filter"; exit 1; }
echo normal > "$T/mode"
ip netns exec ce_srv python3 "$HERE/tests/corner_elev.py" server "$T/server.log" "$T/mode" >"$T/server.err" 2>&1 &
ip netns exec ce_wp tcpdump -n -i wp0 -U -w "$T/wp.pcap" 'tcp port 7020' 2>/dev/null &
sleep 1
ip netns exec ce_box env SBIN="$SBIN" EVENTS_CMD="${EVENTS_CMD:-}" python3 "$HERE/tests/corner_elev.py" check "$T" || RC=1
sleep 0.5
# the wallpad's port never saw the server's answers to the poll ports
N=$(tcpdump -n -r "$T/wp.pcap" 'tcp src port 7020 and dst portrange 40000-40063' 2>/dev/null | wc -l || true)
[ "$N" = 0 ] && echo "PASS no answer to a poll port reached the wallpad port" || { echo "FAIL $N answers to poll ports reached the wallpad port"; RC=1; }
if cat "$T"/ev-*.log | grep -E 'Use of uninitialized| at .* line [0-9]+\.?$|died' | head -3 | grep -q .; then
	echo "FAIL warnings or errors in a log:"; cat "$T"/ev-*.log | grep -E 'Use of uninitialized| at .* line [0-9]+\.?$|died' | head -3; RC=1
else echo "PASS no warnings in the logs"; fi
ip netns exec ce_box sh "$SBIN/lancap-bridge" stop
[ $RC = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; for f in "$T"/ev-*.log; do echo "--- $f (poll/call)"; grep -E 'poll|call' "$f" | tail -12; done; echo "--- server.log"; tail -20 "$T/server.log"; }
exit $RC
