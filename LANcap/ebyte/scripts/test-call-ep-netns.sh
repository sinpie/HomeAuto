#!/bin/bash
# Test lancap-relay as the lobby call's endpoint (INTERCOM_RELAY.md §12) on the build host without the board.
#
#   [ns le_srv] station + gatekeeper 10.99.0.1 ──veth── wan0 [ns le_box: lancap-relay] lan0 ──veth── wp0 10.99.0.2 [ns le_wp]
#
# A made-up call script with the real calls' layout (tests/call_ep_check.py). Checks: a panel answers (ANSWER, OPEN,
# BYE: every message the station and the wallpad get, the ARQ/DRQ to the gatekeeper and the ACF/DCF to the wallpad,
# H.245 master/slave), the wallpad answers and hangs up itself, a SETUP the script does not know is spliced as before,
# no wallpad (refused) and the station closing while it rings. Then with lancap-events and a pad (tests/fake_pad.py):
# ANSWER, OPEN, HANGUP through the broker; answered on the wallpad (the pad is told, its ANSWER is LOST|wallpad); the
# wallpad's own release does not end the call for the pads, the broker's END does.
# Stations without a script of their own (user 2026-12-10: any caller): 10.99.0.3 (same device type) is answered through
# the template (CALL_TEMPLATE=call-b2.conf, another station's script), every message byte-checked against its own;
# 10.99.0.4 (a SETUP 1 byte longer) is refused and left to the wallpad. STATUS from another socket; the control
# socket is 0600.
# Run: sudo scripts/test-call-ep-netns.sh   (scripts/build-relay.sh host first; needs iproute2, python3, ethtool)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
BIN="$HERE/work/relay-build/lancap-relay-host"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
[ -x "$BIN" ] || { echo "build it first: scripts/build-relay.sh host" >&2; exit 1; }

T="$(mktemp -d)"
cleanup() {
	for n in le_srv le_wp le_box; do ip netns pids $n 2>/dev/null | xargs -r kill -9 2>/dev/null || true; done
	for n in le_srv le_wp le_box; do ip netns del $n 2>/dev/null || true; done
	rm -rf "$T"
}
trap cleanup EXIT
for n in le_srv le_wp le_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
ip link add srv0 netns le_srv type veth peer name wan0 netns le_box
ip link add wp0 netns le_wp type veth peer name lan0 netns le_box
ip -n le_srv addr add 10.99.0.1/24 dev srv0; ip -n le_srv link set srv0 up
ip -n le_srv addr add 10.99.0.3/24 dev srv0; ip -n le_srv addr add 10.99.0.4/24 dev srv0   # stations without a script
ip -n le_wp addr add 10.99.0.2/24 dev wp0; ip -n le_wp link set wp0 up
ip netns exec le_srv ethtool -K srv0 tx off >/dev/null; ip netns exec le_wp ethtool -K wp0 tx off >/dev/null
SRVMAC=$(ip netns exec le_srv cat /sys/class/net/srv0/address)
WPMAC=$(ip netns exec le_wp cat /sys/class/net/wp0/address)
printf 'WP_IP=10.99.0.2\nWP_MAC=%s\nSRV_IP=10.99.0.1\nHOP_MAC=%s\nREQ=2f01e005120a120101000000ff\nWP_IF=lan0\n' "$WPMAC" "$SRVMAC" > "$T/learned.conf"
python3 "$HERE/tests/call_ep_check.py" script "$SRVMAC" "$WPMAC" "$T/call.conf"
# a second station's script (10.99.0.9, number 9*19#): the template for stations without one
python3 "$HERE/tests/call_ep_check.py" script "$SRVMAC" "$WPMAC" "$T/call-b2.conf" 10.99.0.9 '9*19#'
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
CALL_TEMPLATE=call-b2.conf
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
ip netns exec le_box sh "$SBIN/lancap-bridge" start >/dev/null
ip netns exec le_box env LANCAP_RELAY_BIN="$BIN" sh "$SBIN/lancap-relay-run" >>"$T/relay.log" 2>&1 &
for i in $(seq 50); do grep -q 'forwarding wan0' "$T/relay.log" 2>/dev/null && break; sleep 0.1; done
ip netns exec le_wp ping -c 2 -i 0.2 -W 1 10.99.0.1 >/dev/null || { echo "FAIL ping through the relay"; exit 1; }
[ "$(grep -c 'call script .*confirmed by 2' "$T/relay.log")" = 2 ] || { echo "FAIL scripts not taken: $(grep -i script "$T/relay.log")"; exit 1; }
RC=0
M=$(stat -c %a "$T/relay.ctl"); [ "$M" = 600 ] && echo "PASS control socket mode 600" || { echo "FAIL control socket mode $M"; RC=1; }
python3 "$HERE/tests/call_ep_check.py" check "$T" || RC=1
grep -q 'no script of its own: answered through the template .*/call-b2.conf (caller 10.99.0.3, number 9\*13#)' "$T/relay.log" 	&& echo "PASS relay log: answered through the template" || { echo "FAIL no template line in the relay log"; RC=1; }
grep -q 'lobby call 10.99.0.4:[0-9]*: setup differs from the template (its length); passed to the wallpad' "$T/relay.log" 	&& echo "PASS relay log: another device type refused" || { echo "FAIL no refusal line in the relay log"; RC=1; }
echo "== with lancap-events and a pad"
[ ! -e /run/lancap-poll-off ] || { echo "FAIL /run/lancap-poll-off exists (kill switch)"; exit 1; }
ip netns exec le_box ${EVENTS_CMD:-perl $SBIN/lancap-events} >"$T/ev.log" 2>&1 &
for i in $(seq 50); do grep -q 'ports' "$T/ev.log" 2>/dev/null && break; sleep 0.1; done
sleep 1
: > "$T/cmd"
ip netns exec le_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 --cmdfile "$T/cmd" >"$T/pad.txt" 2>&1 &
ip netns exec le_box python3 "$HERE/tests/fake_viewer.py" --connect 127.0.0.1 --seconds 120 >"$T/viewer.txt" 2>&1 &
sleep 2
python3 "$HERE/tests/call_ep_check.py" events "$T" || RC=1
grep -q 'the broker is the endpoint of the call' "$T/ev.log" && echo "PASS lancap-events saw EP" || { echo "FAIL no EP in ev.log"; RC=1; }
if grep -E ' at .* line [0-9]+' "$T/ev.log" | grep -v '^#' | head -3 | grep -q .; then echo "FAIL perl warnings:"; grep -E ' at .* line [0-9]+' "$T/ev.log" | head -3; RC=1; else echo "PASS no perl warnings"; fi
echo "--- lancap-events (calls)"; grep -E 'relay:|door:' "$T/ev.log" | tail -25 | sed 's/^/  /'
for p in $(ip netns pids le_box); do [ "$(cat /proc/$p/comm 2>/dev/null)" = lancap-relay-ho ] && kill -USR1 $p; done
sleep 0.3
echo "--- relay log (lobby calls)"
grep -E 'lobby call|endpoint|script|ERROR|runtime error' "$T/relay.log" | sed 's/^/  /'
if grep -qE 'ERROR: AddressSanitizer|runtime error' "$T/relay.log"; then echo "FAIL sanitizer"; RC=1; fi
[ $RC = 0 ] && echo "ALL PASS" || echo "SOME FAILED"
exit $RC
