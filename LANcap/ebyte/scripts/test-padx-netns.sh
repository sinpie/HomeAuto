#!/bin/bash
# Pad protocol additions of 2026-12-10 (tests/padx_check.py): CAPS, CALLER, the call on connect, STAT, calls from any
# caller (ANSWER/HANGUP with the broker as the endpoint, OPEN for doors only), the relay's EP line, TAKEFAIL full, the
# relay's STATUS in lancap-ctl status, HIST (200 entries, kept over a restart, epoch 0 while the clock is not synced,
# paced for a slow pad without holding up another pad's ring) and the call end overtaking the broker's ACK (B6).
#
#   [px_wire] srv0 / wp0 (crafted frames) ──veth── wan0 / lan0 [px_box: lancap-events, a played lancap-relay, pads]
#
# Needs a daemon built with the test hooks (scripts/build-events.sh host|asan: LANCAP_TEST_SYNCED, LANCAP_TEST_CLOCK).
# Run: sudo EVENTS_CMD=work/events-build/lancap-events-host CTL_CMD=work/events-build/lancap-ctl-host \
#        flock /tmp/lancap-netns.lock scripts/test-padx-netns.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
: "${EVENTS_CMD:=$HERE/work/events-build/lancap-events-host}"
: "${CTL_CMD:=$HERE/work/events-build/lancap-ctl-host}"
export EVENTS_CMD CTL_CMD

T="$(mktemp -d)"
cleanup() {
	[ -n "${CORNER_KEEP:-}" ] && { mkdir -p "$CORNER_KEEP"; cp -r "$T"/. "$CORNER_KEEP"/ 2>/dev/null || true; }
	for n in px_wire px_box; do ip netns pids $n 2>/dev/null | xargs -r kill -9 2>/dev/null || true; done
	for n in px_wire px_box; do ip netns del $n 2>/dev/null || true; done
	rm -rf "$T"
}
trap cleanup EXIT
for n in px_wire px_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
ip link add srv0 netns px_wire type veth peer name wan0 netns px_box
ip link add wp0 netns px_wire type veth peer name lan0 netns px_box
for i in srv0 wp0; do
	ip netns exec px_wire sh -c "echo 1 > /proc/sys/net/ipv6/conf/$i/disable_ipv6" 2>/dev/null || true
	ip -n px_wire link set $i arp off; ip -n px_wire link set $i up
done
for i in wan0 lan0; do
	ip netns exec px_box sh -c "echo 1 > /proc/sys/net/ipv6/conf/$i/disable_ipv6" 2>/dev/null || true
	ip -n px_box link set $i arp off; ip -n px_box link set $i up
done

common() {
	cat <<EOF
WAN_IF=wan0
LAN_IF=lan0
ELEV_POLL=0
INTERCOM_DOORS=9003:1
INTERCOM_OFFICE=1234,8801
LEARN_FILE=$T/learned.conf
LEARN_REMOUNT=0
SETTINGS_FILE=$T/settings.conf
CTL_SOCKET=$T/ctl.sock
INTERCOM_FILE=$T/intercom.conf
HIST_FILE=$T/history.conf
WIFI_RUN=$T
EOF
}
{ common; printf 'WIRE_RELAY=1\nINTERCOM_RELAY=1\nRELAY_STATE=%s\nRAS_RUN=%s\n' "$T/relay.state" "$T/ras.run"; } > "$T/lancap.conf"
{ common; printf 'VIDEO=0\nRELAY_STATE=%s\n' "$T/relay.state"; } > "$T/lancap-min.conf"
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_LOCAL_CONF="$T/none.conf" LANCAP_SIDES="$T/sides" \
	LANCAP_CTL_SOCKET="$T/ctl.sock"
RC=0
ip netns exec px_box python3 "$HERE/tests/padx_check.py" check "$T" || RC=1
if grep -qE 'ERROR: AddressSanitizer|runtime error|LeakSanitizer' "$T/ev.log"; then echo "FAIL sanitizer"; grep -E 'ERROR|runtime error' "$T/ev.log" | head; RC=1; fi
[ $RC = 0 ] || { echo "--- ev.log (calls, relay, pads)"; grep -E 'door:|relay|history|panel|test' "$T/ev.log" | tail -60 | sed 's/^/  /'; }
exit $RC
