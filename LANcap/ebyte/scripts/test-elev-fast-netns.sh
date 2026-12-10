#!/bin/bash
# Test the adaptive poll interval of lancap-events on the build host (network namespaces, like test-elev-poll-netns.sh):
# ELEV_POLL_SEC apart normally; ELEV_POLL_FAST apart for ELEV_POLL_HOLD seconds after the floor/state of a reply changed.
# The fake server answers floor 12 and switches to floor 11 40 s after it started. Test values: 15 s / 4 s / 10 s.
# Run: sudo scripts/test-elev-fast-netns.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
for t in ip tc tcpdump perl python3; do command -v $t >/dev/null || { echo "missing: $t" >&2; exit 1; }; done
T="$(mktemp -d)"; PIDS=(); RC=0
fail() { echo "FAIL $*"; RC=1; }
pass() { echo "PASS $*"; }
cleanup() {
	for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
	wait 2>/dev/null || true
	for n in lc_srv lc_wp lc_box; do ip netns del $n 2>/dev/null || true; done
	rm -f /run/lancap-poll-filter /run/lancap-poll-off
	rm -rf "$T"
}
trap cleanup EXIT
for n in lc_srv lc_wp lc_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
rm -f /run/lancap-poll-filter /run/lancap-poll-off
ip link add srv0 netns lc_srv type veth peer name wan0 netns lc_box
ip link add wp0 netns lc_wp type veth peer name lan0 netns lc_box
ip -n lc_srv addr add 10.99.0.1/24 dev srv0; ip -n lc_srv link set srv0 up
ip -n lc_wp addr add 10.99.0.2/24 dev wp0;  ip -n lc_wp link set wp0 up
cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
ELEV_POLL=1
ELEV_POLL_SEC=15
ELEV_POLL_FAST=4
ELEV_POLL_HOLD=10
ELEV_POLL_VIEW=60
LEARN_FILE=$T/learned.conf
LEARN_REMOUNT=0
EOF
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf"
cat > "$T/server.py" <<'EOF'
import socket, time
t0 = time.time()
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("10.99.0.1", 7020)); s.listen(8)
while True:
    c, a = s.accept(); d = c.recv(64)
    fl = 12 if time.time() - t0 < 40 else 11
    print("%.2f" % time.time(), a[1], fl, flush=True)
    if len(d) == 13 and d[0] == 0x2f and d[12] == 0xff:
        c.sendall(bytes.fromhex("000000000a1212020003000001") + bytes([fl, 0]))
    c.close()
EOF
cat > "$T/wallpad.py" <<'EOF'
import socket
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("10.99.0.2", __import__("random").randrange(50000, 51000))); s.connect(("10.99.0.1", 7020))
s.sendall(bytes.fromhex("2f01e005120a120101000000ff")); s.recv(64); s.close()
EOF
ip netns exec lc_box sh "$SBIN/lancap-bridge" start
# LANCAP_TEST_RELAY=1: the same test with lancap-relay forwarding instead of the kernel bridge (WALLPAD_PROXY.md)
if [ "${LANCAP_TEST_RELAY:-0}" = 1 ]; then
	# broker links on (as on the board): lancap-events reads the relay's state file from the same config
	printf 'WIRE_RELAY=1\nRELAY_STATE=%s\n' "$T/relay.state" >> "${LANCAP_CONF:-$T/lancap.conf}"
	# veth leaves TCP/UDP checksums to the NIC; a packet socket would forward them unfinished (real NICs finish them)
	ip netns exec lc_srv ethtool -K srv0 tx off >/dev/null; ip netns exec lc_wp ethtool -K wp0 tx off >/dev/null
	ip netns exec lc_box env LANCAP_CONF="${LANCAP_CONF:-$T/lancap.conf}" LANCAP_RELAY_BIN="$HERE/work/relay-build/lancap-relay-host" sh "$SBIN/lancap-relay-run" >"$T/relay.log" 2>&1 & PIDS+=($!)
	for i in $(seq 50); do grep -q forwarding "$T/relay.log" && break; sleep 0.1; done
	grep -q forwarding "$T/relay.log" && echo "(lancap-relay forwards instead of the bridge)" || { echo "FAIL lancap-relay did not start: $(cat "$T/relay.log")"; RC=1; }
fi
[ -e /run/lancap-poll-filter ] || { fail "no reply filter"; exit 1; }
ip netns exec lc_srv python3 "$T/server.py" >"$T/server.log" 2>&1 & PIDS+=($!)
sleep 1
ip netns exec lc_box ${EVENTS_CMD:-perl $SBIN/lancap-events} >"$T/events.log" 2>&1 & PIDS+=($!)
sleep 2
ip netns exec lc_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 >"$T/pad.log" 2>&1 & PIDS+=($!)
sleep 3
ip netns exec lc_wp python3 "$T/wallpad.py" >/dev/null
echo "== wait 110 s"
sleep 110
python3 - "$T/server.log" <<'EOF' || RC=1
import sys
rows = [l.split() for l in open(sys.argv[1]) if l.strip()]
polls = [(float(t), int(fl)) for t, p, fl in rows if 40000 <= int(p) <= 40063]
ok = True
def chk(c, msg):
    global ok
    print(("PASS " if c else "FAIL ") + msg)
    ok = ok and c
print("polls:", [(round(t - polls[0][0], 1), fl) for t, fl in polls])
chg = next((i for i, (t, fl) in enumerate(polls) if fl == 11), None)
chk(chg is not None and chg >= 2, "the poll saw the floor change (first reply with floor 11)")
if chg:
    before = [polls[i + 1][0] - polls[i][0] for i in range(chg - 1)]
    chk(before and all(g >= 11 for g in before), "before the change: polls %s s apart" % [round(g, 1) for g in before])
    tc = polls[chg][0]
    fast = [t for t, fl in polls[chg + 1:] if t - tc <= 11]
    gaps = [b - a for a, b in zip([tc] + fast, fast)]
    chk(len(fast) >= 2 and all(g <= 6 for g in gaps), "after the change: fast polls %s s apart" % [round(g, 1) for g in gaps])
    later = [t for t, fl in polls[chg + 1:] if t - tc > 11]
    if len(later) >= 2:
        g2 = [b - a for a, b in zip(later, later[1:])]
        chk(all(g >= 11 for g in g2), "after the hold time: back to the slow interval (%s s)" % [round(g, 1) for g in g2])
    else:
        chk(False, "not enough polls after the hold time to judge")
sys.exit(0 if ok else 1)
EOF
ip netns exec lc_box sh "$SBIN/lancap-bridge" stop
[ $RC = 0 ] && echo "ALL PASSED" || echo "SOME FAILED"
exit $RC
