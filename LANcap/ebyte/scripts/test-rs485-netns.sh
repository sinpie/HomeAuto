#!/bin/bash
# The wallpad's RS485 bus on a serial port of the board (events/rs485.c, rsbus.c; tests/rs485_check.py): the port is a
# pty whose other end plays the bus. Checks the pad lines RS|SUB, RS|S, RS|P, RS|C, RS|R: status, packet pairs only to
# pads that asked, no repeats inside RSBUS_REFRESH, events, a command sent in the bus's free moment and confirmed,
# commands that are not on the approved list, retries, pacing, RSBUS_TX=0, RSBUS=0, the port going away; the stand-in
# (the wallpad off: LANcap sends its round, stops when it speaks, learns the round from it).
#
#   [rs_box: lancap-events (two idle veth ports), pads on 127.0.0.x, the pty]
#
# Needs a C daemon (the Perl one has no RS485).
# Run: sudo EVENTS_CMD=work/events-build/lancap-events-host CTL_CMD=work/events-build/lancap-ctl-host \
#        flock /tmp/lancap-netns.lock scripts/test-rs485-netns.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
: "${EVENTS_CMD:=$HERE/work/events-build/lancap-events-host}"
: "${CTL_CMD:=$HERE/work/events-build/lancap-ctl-host}"
export EVENTS_CMD CTL_CMD
case "$EVENTS_CMD" in *perl*) echo "SKIP: RS485 is in the C daemon only"; exit 0 ;; esac

T="$(mktemp -d)"
cleanup() {
	for n in rs_wire rs_box; do ip netns pids $n 2>/dev/null | xargs -r kill -9 2>/dev/null || true; done
	for n in rs_wire rs_box; do ip netns del $n 2>/dev/null || true; done
	rm -rf "$T"
}
trap cleanup EXIT
for n in rs_wire rs_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
ip link add srv0 netns rs_wire type veth peer name wan0 netns rs_box
ip link add wp0 netns rs_wire type veth peer name lan0 netns rs_box
for i in srv0 wp0; do ip -n rs_wire link set $i arp off; ip -n rs_wire link set $i up; done
for i in wan0 lan0; do
	ip netns exec rs_box sh -c "echo 1 > /proc/sys/net/ipv6/conf/$i/disable_ipv6" 2>/dev/null || true
	ip -n rs_box link set $i arp off; ip -n rs_box link set $i up
done

common() {
	cat <<EOF
WAN_IF=wan0
LAN_IF=lan0
ELEV_POLL=0
VIDEO=0
LEARN_FILE=$T/learned.conf
LEARN_REMOUNT=0
SETTINGS_FILE=$T/settings.conf
CTL_SOCKET=$T/ctl.sock
INTERCOM_FILE=$T/intercom.conf
HIST_FILE=$T/history.conf
RELAY_STATE=$T/relay.state
WIFI_RUN=$T
RSBUS_DEV=$T/rs485
RSBUS_REFRESH=2
EOF
}
{ common; printf 'RSBUS=1\nRSBUS_TX=1\n'; } > "$T/lancap.conf"
{ common; printf 'RSBUS=1\n'; } > "$T/lancap-ro.conf"
{ common; printf 'RSBUS=0\nRSBUS_TX=1\n'; } > "$T/lancap-off.conf"
{ common; printf 'RSBUS=1\nRSBUS_TX=1\nRSBUS_STANDIN=1\nRSBUS_STANDIN_QUIET=5\nRSBUS_ROUND_MS=600\nRSBUS_LEARN_S=8\nRSBUS_ROUND_FILE=%s\n' "$T/round.conf"; } > "$T/lancap-si.conf"
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_LOCAL_CONF="$T/none.conf" LANCAP_SIDES="$T/sides" \
	LANCAP_CTL_SOCKET="$T/ctl.sock"
RC=0
if [ "${1:-}" = perf ]; then ip netns exec rs_box python3 "$HERE/tests/rs485_check.py" "$T" perf; exit 0; fi   # CPU and memory, no checks
ip netns exec rs_box python3 "$HERE/tests/rs485_check.py" "$T" || RC=1
[ $RC = 0 ] || { echo "--- ev.log"; grep -E 'rs485|line too|ERROR|runtime error|==== ' "$T/ev.log" | tail -40 | sed 's/^/  /'; }
exit $RC
