#!/bin/bash
# Corner cases of what lancap-events reads from the wired ports: order, splitting, repeats and timing of frames.
# Kernel bridge (as without the relay); the far ends of both ports sit in ONE namespace without addresses and every
# frame is built by tests/corner_wire.py (so segments can be split, repeated, reordered or sent microseconds apart).
#
#   [cc_wire] srv0 ──veth── wan0 [cc_box: lancap-bridge + lancap-events] lan0 ──veth── wp0 [cc_wire]
#
# Checks (pad lines from a v1 pad, the learned set):
#   1. the wallpad's elevator request whose arrival on the wallpad port is seen 0.4 s after it proves the address;
#      a neighbour's request flooded from the apartment side (also seen arriving later) does not;
#   2. a whole call (SETUP, CONNECT, INFORMATION CONNECT/OPEN, RELEASE COMPLETE) within ~1 ms, both ports interleaved:
#      RING, ring, talk, open, end in order, each once;
#   3. one call ends and the next rings in the same millisecond: end, then ring, and the second call goes on;
#   4. SETUP in three segments; with PSH only on the last; sent twice; first part then the whole again; two segments
#      in the wrong order; the first lost and both sent again in one: each rings exactly once;
#   5. two messages in one segment (talk, then open); RELEASE COMPLETE in three segments and repeated: ends once;
#   6. car alerts: one; repeated; split over two segments; two in one segment; two 0.2 ms apart on one connection;
#   7. 400 frames on both ports with sub-millisecond gaps and a call inside: the call is read whole and in order.
# All of it twice: INTERCOM_RELAY=0 and =1 (the latter reads the caller's side on the apartment port: two captures).
# Works with any daemon: EVENTS_CMD (default: the Perl one).
# Run: sudo scripts/test-corner-capture-netns.sh     (as the other netns tests: flock /tmp/lancap-netns.lock ...)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
for t in ip tc tcpdump perl python3; do command -v $t >/dev/null || { echo "missing: $t" >&2; exit 1; }; done

T="$(mktemp -d)"
RC=0
cleanup() {
	[ -n "${CORNER_KEEP:-}" ] && { mkdir -p "$CORNER_KEEP"; cp -r "$T"/. "$CORNER_KEEP"/ 2>/dev/null || true; }   # logs for a look afterwards
	for n in cc_wire cc_box; do ip netns pids $n 2>/dev/null | xargs -r kill -9 2>/dev/null || true; done
	wait 2>/dev/null || true
	for n in cc_wire cc_box; do ip netns del $n 2>/dev/null || true; done
	rm -rf "$T"
}
trap cleanup EXIT
for n in cc_wire cc_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
ip link add srv0 netns cc_wire type veth peer name wan0 netns cc_box
ip link add wp0 netns cc_wire type veth peer name lan0 netns cc_box
for i in srv0 wp0; do
	ip netns exec cc_wire sh -c "echo 1 > /proc/sys/net/ipv6/conf/$i/disable_ipv6" 2>/dev/null || true
	ip -n cc_wire link set $i arp off; ip -n cc_wire link set $i up
done

cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
ELEV_POLL=0
INTERCOM_DOORS=9003:1
LEARN_FILE=$T/learned.conf
LEARN_REMOUNT=0
SETTINGS_FILE=$T/settings.conf
CTL_SOCKET=$T/ctl.sock
INTERCOM_FILE=$T/intercom.conf
WIFI_RUN=$T
EOF
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_LOCAL_CONF="$T/none.conf" LANCAP_SIDES="$T/sides" LANCAP_CTL_SOCKET="$T/ctl.sock"

ip netns exec cc_box sh "$SBIN/lancap-bridge" start >/dev/null
# Twice: as without the intercom relay (each direction of a call read where the wallpad port shows it) and with
# INTERCOM_RELAY=1 (the caller's side read where it ARRIVES, on the apartment port: two captures, so their order matters).
for MODE in plain intercom-relay; do
	echo "=== $MODE"
	cp "$T/lancap.conf" "$T/run.conf"
	[ $MODE = intercom-relay ] && echo 'INTERCOM_RELAY=1' >> "$T/run.conf"
	rm -f "$T/learned.conf" "$T/sides" "$T/intercom.conf"
	[ -n "${CORNER_KEEP:-}" ] && { ip netns exec cc_box tcpdump -n -i lan0 -w "$T/lan0-$MODE.pcap" 2>/dev/null & }
	ip netns exec cc_box env LANCAP_CONF="$T/run.conf" ${EVENTS_CMD:-perl $SBIN/lancap-events} >"$T/ev.log" 2>&1 & EV=$!
	for i in $(seq 50); do grep -q 'ports' "$T/ev.log" 2>/dev/null && break; sleep 0.1; done
	sleep 1.5   # the captures start
	ip netns exec cc_box python3 "$HERE/tests/corner_pad.py" pad --bind 127.0.0.2 >"$T/pad.log" 2>&1 & PAD=$!
	for i in $(seq 50); do grep -q 'AUTH' "$T/pad.log" 2>/dev/null && break; sleep 0.1; done
	sleep 0.5
	ip netns exec cc_wire python3 "$HERE/tests/corner_wire.py" check "$T" || RC=1
	kill -0 $EV 2>/dev/null && echo "PASS lancap-events still running" || { echo "FAIL lancap-events died"; RC=1; }
	if grep -E 'Use of uninitialized| at .* line [0-9]+\.?$|died' "$T/ev.log" | head -3 | grep -q .; then
		echo "FAIL warnings or errors in the log:"; grep -E 'Use of uninitialized| at .* line [0-9]+\.?$|died' "$T/ev.log" | head -3; RC=1
	else echo "PASS no warnings in the log"; fi
	[ $RC = 0 ] || { echo "--- ev.log ($MODE: door, car, wallpad, capture)"; grep -E 'door|car|wallpad|capture|request|signalling' "$T/ev.log" | tail -40; }
	kill $PAD 2>/dev/null || true
	cp "$T/ev.log" "$T/ev-$MODE.log"; cp "$T/pad.log" "$T/pad-$MODE.log"
	kill $EV 2>/dev/null || true; wait $EV 2>/dev/null || true
	sleep 0.5
done
ip netns exec cc_box sh "$SBIN/lancap-bridge" stop
[ $RC = 0 ] && echo "ALL PASSED" || echo "SOME FAILED"
exit $RC
