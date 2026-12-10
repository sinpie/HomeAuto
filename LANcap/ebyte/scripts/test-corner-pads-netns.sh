#!/bin/bash
# Corner cases of the pad link of lancap-events (no wired side: two dummy ports, like test-settings-netns.sh).
# The checker is tests/corner_pad.py check-pads (timestamps in ms, many links from one process).
#
# Checks (each against what a pad or the log can see):
#   1. GET round trips stay under 0.3 s (the loop is never held up);
#   2. slow reader: a pad that floods GETs and never reads is dropped ('not reading (send queue full)'), another pad's
#      GETs are answered meanwhile (< 1 s) and fast again after the drop;
#   3. reconnect storm: 30 links from one address in a row: all authenticate, the 29 older ones are replaced and
#      closed by LANcap, the newest works, lancap-ctl counts 2 panels;
#   4. more pads than PANEL_MAX: the extra ones are closed right after AUTH and logged, the others are unaffected,
#      a new pad gets in once one left;
#   5. AUTH timeout: four silent connections (they hold every pending slot) are closed 5-6 s after connecting and
#      a real pad that keeps trying gets in after that (< 7 s);
#   6. garbage: binary before AUTH, an AUTH line too long, a malformed line, a wrong tag, a line over 300 bytes and a
#      sequence gap each close that link within 2 s; the first pad is not affected.
# Works with any daemon: EVENTS_CMD / CTL_CMD (default: the Perl ones).
# Run: sudo scripts/test-corner-pads-netns.sh     (as the other netns tests: flock /tmp/lancap-netns.lock ...)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
for t in ip tcpdump perl python3; do command -v $t >/dev/null || { echo "missing: $t" >&2; exit 1; }; done

NS=cp_box
T="$(mktemp -d)"
RC=0
cleanup() {
	ip netns pids $NS 2>/dev/null | xargs -r kill -9 2>/dev/null || true
	wait 2>/dev/null || true
	ip netns del $NS 2>/dev/null || true
	rm -rf "$T"
}
trap cleanup EXIT
ip netns del $NS 2>/dev/null || true
ip netns add $NS; ip -n $NS link set lo up
ip -n $NS link add lan0 type dummy; ip -n $NS link set lan0 up
ip -n $NS link add wan0 type dummy; ip -n $NS link set wan0 up

cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
ELEV_POLL=0
ELEV_CALL=0
PANEL_MAX=4
CTL_SOCKET=$T/ctl.sock
LEARN_FILE=$T/learned.conf
SETTINGS_FILE=$T/settings.conf
LEARN_REMOUNT=0
WIFI_RUN=$T
EOF
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_LOCAL_CONF="$T/none.conf" LANCAP_CTL_SOCKET="$T/ctl.sock" LANCAP_SIDES="$T/sides"

ip netns exec $NS ${EVENTS_CMD:-perl $SBIN/lancap-events} >"$T/events.log" 2>&1 & EV=$!
for i in $(seq 50); do grep -q 'up to 4 panels\|ports' "$T/events.log" 2>/dev/null && break; sleep 0.1; done
sleep 1
ip netns exec $NS env EV_LOG="$T/events.log" PANEL_MAX=4 CTL="${CTL_CMD:-perl $SBIN/lancap-ctl}" \
	python3 "$HERE/tests/corner_pad.py" check-pads || RC=1
kill -0 $EV 2>/dev/null && echo "PASS lancap-events still running" || { echo "FAIL lancap-events died"; RC=1; }
if grep -E 'Use of uninitialized| at .* line [0-9]+\.?$|died' "$T/events.log" | head -3 | grep -q .; then
	echo "FAIL warnings or errors in the log:"; grep -E 'Use of uninitialized| at .* line [0-9]+\.?$|died' "$T/events.log" | head -3; RC=1
else echo "PASS no warnings in the log"; fi
[ $RC = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; echo "--- events.log (last 40)"; tail -40 "$T/events.log"; }
exit $RC
