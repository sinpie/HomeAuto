#!/bin/bash
# Test shared settings in lancap-events (SET|key|value, user rule 2026-12-07) without the board.
# Network namespace with two dummy wired ports (no bridge, no elevator poll); fake panels on 127.0.0.x.
#
# Checks:
#   1. a SET from panel A reaches the other panels (v1 and v2) and is never sent back to A;
#   2. keys outside the allowlist and bad values are ignored (not passed on, not stored), the link stays up;
#   3. the same value again is not passed on again;
#   4. a panel that connects later gets the stored value 1-2 s after connecting (up to ~3 s: the loop wakes once a
#      second); a panel that sends its own value at once on connect (a change made offline) does not get the older stored one, and the others get its value;
#   5. the value is kept in SETTINGS_FILE and sent after a restart of lancap-events; lancap-ctl status shows it.
# Run: sudo scripts/test-settings-netns.sh     (needs iproute2, tcpdump, perl with Digest::SHA, python3)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
for t in ip tcpdump perl python3; do command -v $t >/dev/null || { echo "missing: $t" >&2; exit 1; }; done

T="$(mktemp -d)"
PIDS=()
RC=0
fail() { echo "FAIL $*"; RC=1; }
pass() { echo "PASS $*"; }
cleanup() {
	for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
	wait 2>/dev/null || true
	ip netns del lc_set 2>/dev/null || true
	rm -rf "$T"
}
trap cleanup EXIT
ip netns del lc_set 2>/dev/null || true
ip netns add lc_set; ip -n lc_set link set lo up
ip -n lc_set link add lan0 type dummy; ip -n lc_set link set lan0 up
ip -n lc_set link add wan0 type dummy; ip -n lc_set link set wan0 up

cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
ELEV_POLL=0
ELEV_CALL=0
PANEL_MAX=6
CTL_SOCKET=$T/ctl.sock
LEARN_FILE=$T/learned.conf
SETTINGS_FILE=$T/settings.conf
LEARN_REMOUNT=0
EOF
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_LOCAL_CONF="$T/none.conf" LANCAP_CTL_SOCKET="$T/ctl.sock"

pad() {   # name, address, extra args...
	local n=$1 a=$2; shift 2
	ip netns exec lc_set python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 --bind "$a" "$@" >"$T/$n.log" 2>&1 &
	PIDS+=($!); eval "PID_$n=$!"
}
events() { ip netns exec lc_set ${EVENTS_CMD:-perl $SBIN/lancap-events} >>"$T/events.log" 2>&1 & EV=$!; PIDS+=($EV); sleep 2; }
LOC='SET|loc|37.56650|126.97800'
LOC2='SET|loc|35.17960|129.07560'
got() { grep -c "seq [0-9]*: $2\$" "$T/$1.log" || true; }
# Waits are counted from the pad's AUTH, not from starting it: the stored value comes 1-2 s after AUTH (whole seconds)
# and the loop may take up to 1 s more to wake (select timeout), so up to about 3 s; a fixed "sleep 3" after starting the
# pad also counted the pad's own start-up (Python in a netns) and failed once in a full run under load ("FAIL panel D").
wait_auth() { for i in $(seq 100); do grep -q 'LANcap authenticated itself' "$T/$1.log" 2>/dev/null && return 0; sleep 0.1; done; return 1; }
wait_got() { for i in $(seq $(($3 * 10))); do [ "$(got $1 "$2")" -ge 1 ] && return 0; sleep 0.1; done; return 1; }

echo "== start; panels A (v1), B (v1), C (v2)"
events
pad A 127.0.0.2 --send "$LOC@2" --send 'SET|loc|91.0|0.0@3' --send 'SET|bright|5@3.2' --send 'SET|loc|abc@3.4' \
	--send 'SET|loc|1|2|3@3.6' --send "$LOC@4" --send "$LOC2@6"
pad B 127.0.0.3
pad C 127.0.0.4 --send SUB@1
sleep 8
for n in B C; do [ "$(got $n "$LOC")" = 1 ] && pass "panel $n got $LOC once" || { fail "panel $n: $(got $n "$LOC") x $LOC"; cat "$T/$n.log"; }; done
for n in B C; do [ "$(got $n "$LOC2")" = 1 ] && pass "panel $n got the newer $LOC2" || fail "panel $n: no $LOC2"; done
grep -q 'seq [0-9]*: SET|' "$T/A.log" && fail "the sender got its own SET back" || pass "nothing sent back to the sender"
grep -qE 'SET\|(bright|loc\|91|loc\|abc|loc\|1\|2)' "$T/B.log" "$T/C.log" && fail "a bad SET was passed on" || pass "bad keys and values not passed on"
[ "$(grep -c 'not allowed or bad value' "$T/events.log")" = 4 ] && pass "4 bad SETs logged and ignored" || fail "bad SETs: $(grep -c 'not allowed or bad value' "$T/events.log") logged"
# A sent $LOC2 after the bad ones: B got it (checked above), so the link stayed up
grep -qx 'loc=35.17960|129.07560' "$T/settings.conf" && pass "newest value saved to SETTINGS_FILE" || { fail "settings file"; cat "$T/settings.conf" 2>/dev/null; }
ip netns exec lc_set ${CTL_CMD:-perl $SBIN/lancap-ctl} status 2>/dev/null | grep -q 'settings: loc=35.17960|129.07560; 3 SET received, 4 refused' \
	&& pass "lancap-ctl status shows the setting" || { fail "lancap-ctl status"; ip netns exec lc_set ${CTL_CMD:-perl $SBIN/lancap-ctl} status || true; }

echo "== the energy goals (SET|egoal, five numbers 0..9999)"
pad G 127.0.0.8 --send 'SET|egoal|300|25|12|5|0@1.5' --send 'SET|egoal|300|25|12|5@1.7' --send 'SET|egoal|10000|0|0|0|0@1.9' --send 'SET|egoal|1|2|3|4|x@2.1'
wait_auth G || fail "panel G did not authenticate"
wait_got B 'SET|egoal|300|25|12|5|0' 4 || true
[ "$(got B 'SET|egoal|300|25|12|5|0')" = 1 ] && pass "egoal passed on" || fail "egoal: $(grep egoal "$T/B.log")"
[ "$(grep -c 'SET|egoal' "$T/B.log")" = 1 ] && pass "bad egoal values not passed on" || fail "bad egoal passed: $(grep egoal "$T/B.log")"
grep -qx 'egoal=300|25|12|5|0' "$T/settings.conf" && pass "egoal saved" || fail "egoal not saved: $(cat "$T/settings.conf")"
kill $PID_G 2>/dev/null || true

echo "== a panel that connects later"
pad D 127.0.0.5
wait_auth D || fail "panel D did not authenticate"
wait_got D "$LOC2" 4 || true
[ "$(got D "$LOC2")" = 1 ] && pass "late panel D got the stored value" || { fail "panel D"; cat "$T/D.log"; }
LOC3='SET|loc|33.49960|126.53120'
pad F 127.0.0.7 --send "$LOC3@0.1"
wait_auth F || fail "panel F did not authenticate"
sleep 3.5   # the stored value would have come by now
[ "$(got F "$LOC2")" = 0 ] && pass "panel F (offline change sent on connect) did not get the older stored value" || { fail "panel F got the old value"; cat "$T/F.log"; }
for n in B D; do wait_got $n "$LOC3" 2 || true; [ "$(got $n "$LOC3")" = 1 ] && pass "panel $n got F's value" || fail "panel $n: no $LOC3"; done
LOC2="$LOC3"

echo "== restart: the value survives"
kill $PID_A $PID_B $PID_C $PID_D $PID_F 2>/dev/null || true
kill $EV; wait $EV 2>/dev/null || true
events
pad E 127.0.0.6
wait_auth E || fail "panel E did not authenticate"
wait_got E "$LOC2" 4 || true
[ "$(got E "$LOC2")" = 1 ] && pass "after a restart panel E got the saved value" || { fail "panel E"; cat "$T/E.log"; }
grep -E 'Use of uninitialized|line [0-9]+\.$|died' "$T/events.log" && fail "warnings or errors in the log" || pass "no Perl warnings in the log"
kill -0 $EV && pass "lancap-events still running" || fail "lancap-events died"

[ $RC = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; echo "--- events.log"; cat "$T/events.log"; }
exit $RC
