#!/bin/bash
# Complex-server pages (tests/pages_check.py): ENERGY, NOTICE, ELOG, EDAY as the wallpad, user approval 2026-12-10
# (read-only GETs on a pad's request plus the periodic energy sample).
#
#   [pg_srv] srv0 10.99.0.1 ──veth── wan0 [pg_box: lancap-bridge, lancap-events, pads] lan0 ──veth── wp0 10.99.0.2 [pg_wp]
#   fake complex server :80, :7020                                                            the wallpad's own requests
#
#   1. the server is learned from the wallpad's own port-80 SYN (no SERVER_HTTP here: a configured address would be the only one used);
#   2. a new session: the 500 page, asked again, the cookie kept; the wallpad's headers in its order, Counter, Referer;
#   3. ENERGY lines, the 10 min cache, one energy request per 10 s (FAIL|busy), missing values, a value that is no number;
#   4. NOTICE|LIST over two all.do pages and ones.do (EUC-KR -> UTF-8, bad bytes, '|', pieces <= 63 bytes), NOTICE|NEW
#      to every pad, the 1 min cache; NOTICE|GET through the detail page's frame; a frame outside the notices is not
#      followed (userInfo is never asked);
#   5. answers split in 61-byte segments, slow, never (timeout), reset, garbage, too big;
#   6. the kill switch; the wallpad never gets an answer meant for a page port (tc filter; checked with a capture);
#   7. ELOG: 288 lines to a slow pad while another pad's ring is not held up; pushes after asking; EDAY on the day
#      boundary with a test clock; days kept over a restart;
#   8. SERVER_PAGES=0: FAIL|off and not one frame to or from port 80 (capture on the server's link).
# Needs a daemon built with the test hooks (scripts/build-events.sh host|asan).
# Run: sudo EVENTS_CMD=work/events-build/lancap-events-host CTL_CMD=work/events-build/lancap-ctl-host \
#        flock /tmp/lancap-netns.lock scripts/test-pages-netns.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
for t in ip tc tcpdump python3; do command -v $t >/dev/null || { echo "missing: $t" >&2; exit 1; }; done
: "${EVENTS_CMD:=$HERE/work/events-build/lancap-events-host}"
: "${CTL_CMD:=$HERE/work/events-build/lancap-ctl-host}"
export EVENTS_CMD CTL_CMD

T="$(mktemp -d)"
RC=0
cleanup() {
	[ -n "${CORNER_KEEP:-}" ] && { mkdir -p "$CORNER_KEEP"; cp -r "$T"/. "$CORNER_KEEP"/ 2>/dev/null || true; }
	for n in pg_srv pg_wp pg_box; do ip netns pids $n 2>/dev/null | xargs -r kill -9 2>/dev/null || true; done
	for n in pg_srv pg_wp pg_box; do ip netns del $n 2>/dev/null || true; done
	rm -f /run/lancap-poll-filter /run/lancap-poll-off
	rm -rf "$T"
}
trap cleanup EXIT
for n in pg_srv pg_wp pg_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
rm -f /run/lancap-poll-filter /run/lancap-poll-off
ip link add srv0 netns pg_srv type veth peer name wan0 netns pg_box
ip link add wp0 netns pg_wp type veth peer name lan0 netns pg_box
ip -n pg_srv addr add 10.99.0.1/24 dev srv0; ip -n pg_srv link set srv0 up
ip -n pg_wp addr add 10.99.0.2/24 dev wp0; ip -n pg_wp link set wp0 up
ip netns exec pg_wp sysctl -qw net.ipv4.ip_local_port_range="50000 50999"   # the wallpad's own ports outside the poll range
ip netns exec pg_srv ethtool -K srv0 tx off >/dev/null 2>&1 || true
ip netns exec pg_wp ethtool -K wp0 tx off >/dev/null 2>&1 || true
ip -n pg_wp -br link show wp0 | awk '{print $3}' > "$T/wpmac"

common() {
	cat <<EOF
WAN_IF=wan0
LAN_IF=lan0
ELEV_POLL=0
INTERCOM_DOORS=9003:1
LEARN_FILE=$T/learned.conf
LEARN_REMOUNT=0
SETTINGS_FILE=$T/settings.conf
CTL_SOCKET=$T/ctl.sock
INTERCOM_FILE=$T/intercom.conf
HIST_FILE=$T/history.conf
PAGES_FILE=$T/pages.conf
ENERGY_RESERVE_MB=1
WIFI_RUN=$T
VIDEO=0
EOF
# a list was read before and one notice is known: only the others are news (the first list ever announces nothing)
printf 'LISTED=1
SEEN=all:0:2026-12-01
' > "$T/pages.conf"
}
{ common; printf 'SERVER_PAGES=1\nENERGY_POLL_MIN=0\nENERGY_BACKFILL_MONTHS=0\n'; } > "$T/lancap.conf"
{ common; printf 'SERVER_PAGES=1\nENERGY_POLL_MIN=0\nENERGY_BACKFILL_MONTHS=40\n'; } > "$T/lancap-fill.conf"
{ common; printf 'SERVER_PAGES=1\nENERGY_POLL_MIN=1\nENERGY_BACKFILL_MONTHS=0\n'; } > "$T/lancap-samples.conf"
{ common; printf 'SERVER_PAGES=0\n'; } > "$T/lancap-off.conf"
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_LOCAL_CONF="$T/none.conf" LANCAP_SIDES="$T/sides" LANCAP_CTL_SOCKET="$T/ctl.sock"

LANCAP_CONF="$T/lancap.conf" ip netns exec pg_box sh "$SBIN/lancap-bridge" start >/dev/null
ip netns exec pg_srv python3 "$HERE/tests/pages_check.py" server "$T" >"$T/server.out" 2>&1 &
for i in $(seq 50); do grep -q LISTENING "$T/server.out" 2>/dev/null && break; sleep 0.1; done
# what reaches the wallpad from port 80 (it must never see an answer meant for a page port)
ip netns exec pg_wp tcpdump -n -i wp0 -w "$T/wp.pcap" 'tcp src port 80' >/dev/null 2>&1 &
# every port-80 frame on the apartment side (kept with CORNER_KEEP=dir, to look at a failure)
ip netns exec pg_box tcpdump -U -n -i wan0 -w "$T/wan.pcap" 'tcp port 80' >/dev/null 2>&1 &
sleep 1
ip netns exec pg_box python3 "$HERE/tests/pages_check.py" check "$T" || RC=1
sleep 1
ip netns pids pg_wp | xargs -r kill -INT 2>/dev/null || true
sleep 1
N=$(tcpdump -n -r "$T/wp.pcap" 'tcp src port 80 and dst portrange 40000-40063' 2>/dev/null | wc -l)
M=$(tcpdump -n -r "$T/wp.pcap" 'tcp src port 80' 2>/dev/null | wc -l)
[ "$N" = 0 ] && echo "PASS the wallpad got no frame from port 80 to a page port ($M frames of its own page request)" \
	|| { echo "FAIL the wallpad got $N frames from port 80 to a page port"; RC=1; }
if grep -qE 'ERROR: AddressSanitizer|runtime error|LeakSanitizer' "$T/ev.log"; then echo "FAIL sanitizer"; grep -E 'ERROR|runtime error' "$T/ev.log" | head; RC=1; fi
[ $RC = 0 ] && echo "ALL PASSED (suite)" || { echo "--- ev.log (pages)"; grep -E 'pages|ports|wallpad' "$T/ev.log" | tail -50 | sed 's/^/  /'; }
exit $RC
