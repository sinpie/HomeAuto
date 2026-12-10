#!/bin/bash
# Lobby call races with lancap-relay as the call's endpoint and lancap-events (tests/corner_calls.py):
#
#   [cl_srv] station + gatekeeper 10.99.0.1 ──veth── wan0 [cl_box: relay + lancap-events + pads] lan0 ──veth── wp0 10.99.0.2 [cl_wp]
#
#   1. a pad sends ANSWER the moment DOOR|ring reaches it: RES|ANSWER|OK, the station gets "CONNECT";
#   2. the pad's ANSWER 4 ms before, at the same time as and 4 ms after the wallpad's own answer: exactly one answer
#      reaches the station, the pad is told OK or LOST|wallpad, the other pads see one DOOR|talk;
#   3. the station hangs up (endSession, FIN) in the same instant the pad answers: an answer to ANSWER, DOOR|end in 3 s;
#   4. the pad's HANGUP in the same instant as the station's endSession + RELEASE COMPLETE + FIN: DOOR|end once, one DRQ;
#   5. a second call while the first rings: the answer goes to the second one, the first one's end is no new DOOR|end;
#   6. ring -> end -> ring within 100 ms, pictures in both calls: DOOR|end before the new ring, the viewer gets each
#      call's S record and the second call's pictures in order from an intra one; a viewer that cuts its link mid-record
#      and one that sends half a record are dropped; the second call can be answered.
# Works with any daemon: EVENTS_CMD (default: the Perl one).
# Run: sudo scripts/test-corner-calls-netns.sh   (scripts/build-relay.sh host first; as the other netns tests: flock)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
BIN="$HERE/work/relay-build/lancap-relay-host"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
[ -x "$BIN" ] || { echo "build it first: scripts/build-relay.sh host" >&2; exit 1; }

T="$(mktemp -d)"
cleanup() {
	[ -n "${CORNER_KEEP:-}" ] && { mkdir -p "$CORNER_KEEP"; cp -r "$T"/. "$CORNER_KEEP"/ 2>/dev/null || true; }
	for n in cl_srv cl_wp cl_box; do ip netns pids $n 2>/dev/null | xargs -r kill -9 2>/dev/null || true; done
	for n in cl_srv cl_wp cl_box; do ip netns del $n 2>/dev/null || true; done
	rm -f /run/lancap-poll-filter /run/lancap-poll-off
	rm -rf "$T"
}
trap cleanup EXIT
for n in cl_srv cl_wp cl_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
ip link add srv0 netns cl_srv type veth peer name wan0 netns cl_box
ip link add wp0 netns cl_wp type veth peer name lan0 netns cl_box
ip -n cl_srv addr add 10.99.0.1/24 dev srv0; ip -n cl_srv link set srv0 up
ip -n cl_wp addr add 10.99.0.2/24 dev wp0; ip -n cl_wp link set wp0 up
ip netns exec cl_srv ethtool -K srv0 tx off >/dev/null; ip netns exec cl_wp ethtool -K wp0 tx off >/dev/null
SRVMAC=$(ip netns exec cl_srv cat /sys/class/net/srv0/address)
WPMAC=$(ip netns exec cl_wp cat /sys/class/net/wp0/address)
printf 'WP_IP=10.99.0.2\nWP_MAC=%s\nSRV_IP=10.99.0.1\nHOP_MAC=%s\nREQ=2f01e005120a120101000000ff\nWP_IF=lan0\n' "$WPMAC" "$SRVMAC" > "$T/learned.conf"
python3 "$HERE/tests/call_ep_check.py" script "$SRVMAC" "$WPMAC" "$T/call.conf"
# a second station's script (another caller): read too, not used for these calls
sed 's/^CALLER=.*/CALLER=10.99.0.9/' "$T/call.conf" > "$T/call-b2.conf"
cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
WIRE_RELAY=1
INTERCOM_RELAY=1
RELAY_CTL=$T/relay.ctl
LEARN_FILE=$T/learned.conf
RELAY_STATE=$T/relay.state
RAS_RUN=$T/ras.run
CALL_SCRIPT=$T/call*.conf
ELEV_POLL=0
INTERCOM_DOORS=12:1
INTERCOM_FILE=$T/intercom.conf
LEARN_REMOUNT=0
SETTINGS_FILE=$T/settings.conf
CTL_SOCKET=$T/ctl.sock
WIFI_RUN=$T
EOF
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_LOCAL_CONF="$T/none" LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_SIDES="$T/sides" LANCAP_CTL_SOCKET="$T/ctl.sock"
ip netns exec cl_box sh "$SBIN/lancap-bridge" start >/dev/null
ip netns exec cl_box env LANCAP_RELAY_BIN="$BIN" sh "$SBIN/lancap-relay-run" >>"$T/relay.log" 2>&1 &
for i in $(seq 50); do grep -q 'forwarding wan0' "$T/relay.log" 2>/dev/null && break; sleep 0.1; done
ip netns exec cl_wp ping -c 2 -i 0.2 -W 1 10.99.0.1 >/dev/null || { echo "FAIL ping through the relay"; exit 1; }
[ "$(grep -c 'call script .*confirmed by 2' "$T/relay.log")" = 2 ] || { echo "FAIL scripts not taken: $(grep -i script "$T/relay.log")"; exit 1; }
RC=0
ip netns exec cl_box ${EVENTS_CMD:-perl $SBIN/lancap-events} >"$T/ev.log" 2>&1 &
for i in $(seq 50); do grep -q 'ports' "$T/ev.log" 2>/dev/null && break; sleep 0.1; done
sleep 1
python3 "$HERE/tests/corner_calls.py" check "$T" || RC=1
grep -q 'the broker is the endpoint of the call' "$T/ev.log" && echo "PASS lancap-events saw EP" || { echo "FAIL no EP in ev.log"; RC=1; }
if grep -E 'Use of uninitialized| at .* line [0-9]+\.?$|died' "$T/ev.log" | head -3 | grep -q .; then echo "FAIL warnings:"; grep -E 'Use of uninitialized| at .* line [0-9]+\.?$|died' "$T/ev.log" | head -3; RC=1; else echo "PASS no warnings in ev.log"; fi
if grep -qE 'ERROR: AddressSanitizer|runtime error' "$T/relay.log"; then echo "FAIL sanitizer"; grep -E 'ERROR|runtime error' "$T/relay.log" | head; RC=1; fi
[ $RC = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; echo "--- lancap-events (calls)"; grep -E 'relay:|door:|video' "$T/ev.log" | tail -40 | sed 's/^/  /'; }
exit $RC
