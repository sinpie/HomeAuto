#!/bin/bash
# Fuzz lancap-relay (broker) and lancap-events on the build host without the board: malformed frames from both sides, and TCP links to the
# broker's ports driven with random segments (tests/relay_fuzz.py), while a fake wallpad accepts 7001/1720 and closes,
# resets or reads at random.
#
#   [ns lz_srv] srv0 10.99.0.1 ──veth── wan0 [ns lz_box: lancap-relay] lan0 ──veth── wp0 10.99.0.2 [ns lz_wp]
#
# Checks: the relay is still running; no AddressSanitizer / UndefinedBehaviorSanitizer / LeakSanitizer report (build the
# host binary with -fsanitize=address,undefined); afterwards ping and a real 7001 link from the server to the wallpad
# still work (the broker is not wedged); the relay ends cleanly on SIGTERM.
# Run: sudo scripts/test-fuzz-netns.sh [seconds]   (host relay in work/relay-build/lancap-relay-host; needs python3, ethtool)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
BIN="$HERE/work/relay-build/lancap-relay-host"
SECS="${1:-40}"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
[ -x "$BIN" ] || { echo "build it first: scripts/build-relay.sh host" >&2; exit 1; }

T="$(mktemp -d)"
RC=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; RC=1; }
cleanup() {
	for n in lz_srv lz_wp lz_box; do ip netns pids $n 2>/dev/null | xargs -r kill -9 2>/dev/null || true; done
	for n in lz_srv lz_wp lz_box; do ip netns del $n 2>/dev/null || true; done
	rm -rf "$T"
}
trap cleanup EXIT
for n in lz_srv lz_wp lz_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
ip link add srv0 netns lz_srv type veth peer name wan0 netns lz_box
ip link add wp0 netns lz_wp type veth peer name lan0 netns lz_box
ip -n lz_srv addr add 10.99.0.1/24 dev srv0; ip -n lz_srv link set srv0 up
ip -n lz_wp addr add 10.99.0.2/24 dev wp0; ip -n lz_wp link set wp0 up
ip netns exec lz_srv ethtool -K srv0 tx off >/dev/null; ip netns exec lz_wp ethtool -K wp0 tx off >/dev/null
WPMAC=$(ip netns exec lz_wp cat /sys/class/net/wp0/address)
SRVMAC=$(ip netns exec lz_srv cat /sys/class/net/srv0/address)
printf 'WP_IP=10.99.0.2\nWP_MAC=%s\nWP_IF=lan0\n' "$WPMAC" > "$T/learned.conf"
cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
WIRE_RELAY=1
LEARN_FILE=$T/learned.conf
RELAY_STATE=$T/relay.state
RAS_RUN=$T/ras.run
RAS_SAVE=$T/ras.conf
RELAY_CTL=$T/relay.ctl
ELEV_POLL=0
INTERCOM_RELAY=1
INTERCOM_DOORS=9003:1
INTERCOM_FILE=$T/intercom.conf
LEARN_REMOUNT=0
SETTINGS_FILE=$T/settings.conf
CTL_SOCKET=$T/ctl.sock
WIFI_RUN=$T
EOF
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_LOCAL_CONF="$T/none" LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_SIDES="$T/sides" LANCAP_CTL_SOCKET="$T/ctl.sock"
export ASAN_OPTIONS=detect_leaks=1:abort_on_error=0 UBSAN_OPTIONS=print_stacktrace=1

cat > "$T/wp.py" <<'EOF'
import random, selectors, socket, struct, sys, time
R = random.Random(7)
sel = selectors.DefaultSelector()   # epoll: no 1024-descriptor limit
ls = []
for p in (7001, 1720):
    s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("10.99.0.2", p)); s.listen(64)
    ls.append(s); sel.register(s, selectors.EVENT_READ)
conns = {}   # socket -> (behaviour, opened at)
log = open(sys.argv[1], "ab", buffering=0)
def close(c):
    sel.unregister(c); c.close(); del conns[c]
while True:
    for k, _ in sel.select(1):
        s = k.fileobj
        if s in ls:
            c, a = s.accept(); b = R.randrange(3)
            if b == 1:
                c.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0)); c.close(); continue
            conns[c] = (b, time.time()); sel.register(c, selectors.EVENT_READ)
            continue
        try:
            d = s.recv(4096)
        except OSError:
            d = b""
        if d.startswith(b"CHECK"):
            log.write(d + b"\n")
        if not d or conns[s][0] == 0:
            close(s)
    for c in [c for c, v in conns.items() if time.time() - v[1] > 20]:
        close(c)
EOF
ip netns exec lz_wp python3 "$T/wp.py" "$T/wp.log" &
sleep 0.5
ip netns exec lz_box sh "$SBIN/lancap-bridge" start >/dev/null
ip netns exec lz_box env LANCAP_RELAY_BIN="$BIN" sh "$SBIN/lancap-relay-run" >>"$T/relay.log" 2>&1 &
sleep 2
RP=$(ip netns pids lz_box | head -1)
[ -n "$RP" ] && pass "relay started" || { fail "relay did not start"; cat "$T/relay.log"; exit 1; }
# lancap-events too: its captures read the same junk (tcpdump text), and it talks to the relay's control socket
ip netns exec lz_box ${EVENTS_CMD:-perl $SBIN/lancap-events} >"$T/events.log" 2>&1 & EP=$!
sleep 3
kill -0 $EP && pass "lancap-events started" || { fail "lancap-events did not start"; cat "$T/events.log"; }
ev_cpu() { awk '{print $14 + $15}' /proc/$EP/stat; }
E0=$(ev_cpu)

echo "== fuzzing for $SECS s from both sides"
ip netns exec lz_srv python3 "$HERE/tests/relay_fuzz.py" srv0 "$SRVMAC" 10.99.0.1 "$WPMAC" 10.99.0.2 "$SECS" 1 links > "$T/fz1.log" 2>&1 &
F1=$!
ip netns exec lz_wp python3 "$HERE/tests/relay_fuzz.py" wp0 "$WPMAC" 10.99.0.2 "$SRVMAC" 10.99.0.1 "$SECS" 2 safe > "$T/fz2.log" 2>&1 &
F2=$!
wait $F1 || { fail "server-side fuzzer failed"; cat "$T/fz1.log"; }
wait $F2 || { fail "wallpad-side fuzzer failed"; cat "$T/fz2.log"; }
cat "$T/fz1.log" "$T/fz2.log"
sleep 3

kill -0 "$RP" 2>/dev/null && pass "relay survived the fuzzing" || fail "relay died"
if kill -0 $EP 2>/dev/null; then
	pass "lancap-events survived the fuzzing (CPU $(( ($(ev_cpu) - E0) )) ticks in $SECS s)"
	ip netns exec lz_box ${CTL_CMD:-perl $SBIN/lancap-ctl} status >/dev/null 2>&1 && pass "lancap-events still answers lancap-ctl" || fail "lancap-ctl status"
else
	fail "lancap-events died"; tail -20 "$T/events.log"
fi
grep -E 'Use of uninitialized|line [0-9]+\.$|died|substr outside|isn.t numeric' "$T/events.log" | sort | uniq -c | head \
	&& fail "Perl warnings in lancap-events" || pass "no Perl warnings in lancap-events"
grep -qE 'AddressSanitizer|runtime error|LeakSanitizer|Segmentation' "$T/relay.log" && { fail "sanitizer report"; grep -E -A12 'AddressSanitizer|runtime error' "$T/relay.log" | head -60; } \
	|| pass "no sanitizer report during the fuzzing"
sleep 8   # links left half-open by the fuzzer time out
# the fuzzer's ARP lies reached the two test hosts too (not the relay's doing): forget them
ip -n lz_srv neigh flush all; ip -n lz_wp neigh flush all
ip netns exec lz_srv ping -c 3 -W 1 -i 0.3 10.99.0.2 >/dev/null && pass "ping server -> wallpad still works" || fail "ping after fuzzing"
ok=0
for i in 1 2 3 4 5 6; do
	ip netns exec lz_srv python3 -c "
import socket; s = socket.create_connection(('10.99.0.2', 7001), 3); s.sendall(b'CHECK$i'); s.close()" 2>/dev/null || true
	sleep 0.5
	grep -q "CHECK$i" "$T/wp.log" 2>/dev/null && { ok=1; break; }
done
[ $ok = 1 ] && pass "a real 7001 link server -> wallpad still carries data" || { fail "7001 after fuzzing"; tail -20 "$T/relay.log"; }
grep -qE "port roles changed|cables are the other way" "$T/events.log" && { fail "port roles flipped during the fuzzing"; grep -E "ports:" "$T/events.log" | head -5; } || pass "port roles not flipped by junk"
echo "lancap-events RSS: $(awk '/VmRSS/{print $2}' /proc/$EP/status 2>/dev/null) kB"
kill -USR1 "$RP" 2>/dev/null; sleep 0.5
kill -TERM "$RP" 2>/dev/null
for i in $(seq 1 30); do kill -0 "$RP" 2>/dev/null || break; sleep 0.2; done
kill -0 "$RP" 2>/dev/null && fail "relay did not stop on SIGTERM" || pass "relay stopped on SIGTERM"
sleep 1
grep -qE 'AddressSanitizer|runtime error|LeakSanitizer' "$T/relay.log" && { fail "sanitizer report at exit"; grep -E -A20 'LeakSanitizer|AddressSanitizer|runtime error' "$T/relay.log" | head -60; } \
	|| pass "no sanitizer or leak report at exit"
grep -q 'address guard' "$T/relay.log" && fail "the address guard tripped (the broker paths were not fuzzed)" || pass "broker links stayed on during the fuzzing"
grep -E 'broker links on:|as the wallpad|registration' "$T/relay.log" | tail -3

[ $RC = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; echo "--- relay.log (tail)"; tail -40 "$T/relay.log"; }
exit $RC
