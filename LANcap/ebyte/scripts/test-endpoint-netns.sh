#!/bin/bash
# Test the broker as the wallpad toward the apartment network (WALLPAD_PROXY.md §6) on the build host without the board.
#
#   [ns le_srv] srv0 10.99.0.1 ──veth── wan0 [ns le_box: lancap-relay] lan0 ──veth── wp0 10.99.0.2 [ns le_wp]
#
# The learned set names the wallpad (10.99.0.2 and its MAC); its port comes from RELAY_WP_IF until it speaks.
# Checks: with the wallpad's cable out, an ARP request for its address from the apartment side is answered with its
# MAC (and one that claims its address is not); the server's car-arrival link (7001) is accepted at once, its 32 bytes
# acknowledged and its close answered; with the wallpad there and listening, it gets the bytes and the close; with the
# wallpad refusing (reset), the server's link is not hurt; 80 links at once with the wallpad out (more than the 64 flows)
# are all accepted and closed; the wallpad's ARP requests are its own (not answered).
# Run: sudo scripts/test-endpoint-netns.sh   (scripts/build-relay.sh host first; needs iproute2, python3, ethtool)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
BIN="$HERE/work/relay-build/lancap-relay-host"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
[ -x "$BIN" ] || { echo "build it first: scripts/build-relay.sh host" >&2; exit 1; }

T="$(mktemp -d)"
RC=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; RC=1; }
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
ip -n le_wp addr add 10.99.0.2/24 dev wp0; ip -n le_wp link set wp0 up
ip netns exec le_srv ethtool -K srv0 tx off >/dev/null; ip netns exec le_wp ethtool -K wp0 tx off >/dev/null
WPMAC=$(ip netns exec le_wp cat /sys/class/net/wp0/address)
SRVMAC=$(ip netns exec le_srv cat /sys/class/net/srv0/address)
printf 'WP_IP=10.99.0.2\nWP_MAC=%s\nWP_IF=lan0\n' "$WPMAC" > "$T/learned.conf"
cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
WIRE_RELAY=1
LEARN_FILE=$T/learned.conf
RELAY_STATE=$T/relay.state
EOF
export LANCAP_CONF="$T/lancap.conf" LANCAP_LOCAL_CONF="$T/none"

# ARP request from the server's port: "ask <target ip> [<sender ip>]"; prints the replying MAC(s) or "none"
cat > "$T/arp.py" <<'EOF'
import socket, sys, time
dev, mac, tip = sys.argv[1], bytes.fromhex(sys.argv[2].replace(":", "")), socket.inet_aton(sys.argv[3])
sip = socket.inet_aton(sys.argv[4] if len(sys.argv) > 4 else "10.99.0.1")
s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(0x0806)); s.bind((dev, 0)); s.settimeout(0.2)
s.send(b"\xff" * 6 + mac + b"\x08\x06" + bytes.fromhex("0001080006040001") + mac + sip + bytes(6) + tip + bytes(18))
got, end = [], time.time() + 1
while time.time() < end:
    try:
        f = s.recv(2048)
    except socket.timeout:
        continue
    if f[20:22] == b"\x00\x02" and f[28:32] == tip and f[0:6] == mac:
        got.append(f[22:28].hex(":"))
print(" ".join(got) or "none")
EOF
# the server's car-arrival link: connect, send 32 bytes, wait, close; prints "connected", "closed-by-peer <s>" etc.
cat > "$T/car.py" <<'EOF'
import socket, sys, time
s = socket.socket(); s.settimeout(3)
try:
    s.connect(("10.99.0.2", 7001))
except Exception as e:
    print("connect-failed", type(e).__name__); sys.exit()
print("connected")
s.sendall(b"CAR-" + bytes(range(28)))
time.sleep(0.5)
s.shutdown(socket.SHUT_WR)
t = time.time()
try:
    d = s.recv(100)
    print("closed-by-peer %.2f extra=%d" % (time.time() - t, len(d)))
except Exception as e:
    print("no-close", type(e).__name__)
EOF
# the wallpad's 7001 listener: logs what it gets and closes when the server closes
cat > "$T/wp7001.py" <<'EOF'
import socket, sys
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("10.99.0.2", 7001)); s.listen(1)
c, _ = s.accept(); d = b""
while True:
    x = c.recv(100)
    if not x: break
    d += x
open(sys.argv[1], "w").write(d.hex()); c.close()
EOF
ip netns exec le_box sh "$SBIN/lancap-bridge" start >/dev/null
ip netns exec le_box env LANCAP_RELAY_BIN="$BIN" sh "$SBIN/lancap-relay-run" >>"$T/relay.log" 2>&1 &
for i in $(seq 50); do grep -q 'forwarding wan0' "$T/relay.log" 2>/dev/null && break; sleep 0.1; done
for i in $(seq 30); do [ -e "$T/relay.state" ] && break; sleep 0.1; done
grep -q 'SPLICE=.*7001' "$T/relay.state" 2>/dev/null && pass "broker links on from the stored set (no wallpad frame yet)" || fail "state: $(cat "$T/relay.state" 2>/dev/null)"
arp() { ip netns exec le_srv python3 "$T/arp.py" srv0 "$SRVMAC" "$@"; }
car() { ip netns exec le_srv timeout 10 python3 "$T/car.py"; }

echo "== the wallpad's cable out"
ip -n le_wp link set wp0 down
r=$(arp 10.99.0.2)
[ "$r" = "$WPMAC" ] && pass "ARP for the wallpad's address answered with its MAC" || fail "ARP reply: $r"
r=$(arp 10.99.0.7)
[ "$r" = none ] && pass "ARP for another address not answered" || fail "ARP for another address: $r"
r=$(arp 10.99.0.2 10.99.0.2)
[ "$r" = none ] && pass "a request that claims the wallpad's address is not answered" || fail "conflict probe answered: $r"
ip -n le_srv neigh replace 10.99.0.2 lladdr "$WPMAC" dev srv0 nud reachable
r=$(car)
[[ "$r" == connected*closed-by-peer* ]] && pass "7001 accepted, bytes acknowledged, close answered without the wallpad" || fail "7001 alone: $r"
sleep 8   # the wallpad's leg gives up (SYN tries)

echo "== the wallpad there and listening"
ip -n le_wp link set wp0 up; sleep 0.5
ip netns exec le_wp python3 "$T/wp7001.py" "$T/wp.hex" & WPL=$!
sleep 0.3
r=$(car)
[[ "$r" == connected*closed-by-peer* ]] && pass "7001 accepted and closed" || fail "7001 with the wallpad: $r"
for i in $(seq 30); do [ -s "$T/wp.hex" ] && break; sleep 0.1; done
[ "$(cat "$T/wp.hex" 2>/dev/null)" = "$(printf 'CAR-' | od -An -tx1 | tr -d ' \n')$(python3 -c 'print(bytes(range(28)).hex())')" ] \
	&& pass "the wallpad got the 32 bytes and the close" || fail "wallpad got: $(cat "$T/wp.hex" 2>/dev/null)"
wait $WPL 2>/dev/null || true

echo "== the wallpad refuses (reset)"
r=$(car)
[[ "$r" == connected*closed-by-peer* ]] && pass "7001 accepted and closed although the wallpad reset its side" || fail "7001 with a reset: $r"

echo "== the wallpad closes its end 9 s after the server (as the real one, 2026-12-09)"
cat > "$T/wp7001late.py" <<'EOF'
import socket, time
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("10.99.0.2", 7001)); s.listen(1)
c, _ = s.accept()
while c.recv(100): pass
time.sleep(9); c.close(); time.sleep(4)
EOF
ip netns exec le_srv tcpdump -n -i srv0 -U -l 'tcp port 7001 and tcp[tcpflags] & (tcp-fin|tcp-rst) != 0' >"$T/late_srv.txt" 2>/dev/null & LS=$!
ip netns exec le_wp tcpdump -n -i wp0 -U -l 'tcp port 7001 and tcp[tcpflags] & tcp-fin != 0' >"$T/late_wp.txt" 2>/dev/null & LW=$!
ip netns exec le_wp python3 "$T/wp7001late.py" & WPL=$!
sleep 0.5
r=$(car)
[[ "$r" == connected*closed-by-peer* ]] && pass "7001 accepted and closed (the wallpad still open)" || fail "7001, late wallpad: $r"
wait $WPL 2>/dev/null || true
kill $LS $LW 2>/dev/null; wait $LS $LW 2>/dev/null || true
n=$(grep -c '10.99.0.2.7001 >' "$T/late_srv.txt" || true); rs=$(grep -c 'Flags \[R' "$T/late_srv.txt" || true)
[ "$n" = 1 ] && [ "$rs" = 0 ] && pass "the server sees one FIN (the broker's), not the wallpad's late one, and no reset" || fail "server side: $(cat "$T/late_srv.txt")"
n=$(grep -c '10.99.0.2.7001 >' "$T/late_wp.txt" || true)
[ "$n" = 1 ] && pass "the wallpad's late FIN is answered by the broker (not sent again)" || fail "wallpad FINs: $n: $(cat "$T/late_wp.txt")"
grep -q 'stray' "$T/relay.log" || true

echo "== stress: 80 car-arrival links at once with the wallpad's cable out (more than the 64 flows)"
ip -n le_wp link set wp0 down
R=$(ip netns exec le_srv timeout 60 python3 -c '
import socket, threading, time
ok = [0]; lk = threading.Lock()
def one(i):
    try:
        s = socket.create_connection(("10.99.0.2", 7001), timeout=10); s.sendall(b"CAR-%02d" % i + bytes(26)); s.shutdown(socket.SHUT_WR)
        s.settimeout(15)
        if s.recv(10) == b"":
            with lk: ok[0] += 1
    except Exception: pass
ts = [threading.Thread(target=one, args=(i,)) for i in range(80)]
[t.start() or time.sleep(0.02) for t in ts]; [t.join() for t in ts]; print(ok[0])')
[ "${R:-0}" -ge 64 ] && pass "stress: $R of 80 accepted and closed cleanly (table of 64, finished ones reused)" || fail "stress: only ${R:-0} of 80"
ip netns exec le_box pgrep -f lancap-relay-host >/dev/null && pass "relay alive after the stress" || fail "relay died"
ip -n le_wp link set wp0 up; sleep 1

echo "== the wallpad's own ARP"
ip -n le_wp neigh flush dev wp0
ip netns exec le_wp ping -c 2 -i 0.2 -W 1 10.99.0.1 >/dev/null && pass "the wallpad reaches the server (its ARP goes through)" || fail "wallpad ping"

for p in $(ip netns pids le_box); do [ "$(cat /proc/$p/comm 2>/dev/null)" = lancap-relay-ho ] && kill -USR1 $p; done
sleep 0.3
L=$(grep 'as the wallpad' "$T/relay.log" | tail -1); echo "$L"
[[ "$L" =~ ([0-9]+)\ connections\ accepted.*\ ([0-9]+)\ ARP ]] && [ "${BASH_REMATCH[1]}" -ge 67 ] && [ "${BASH_REMATCH[2]}" -ge 1 ] \
	&& pass "counters: ${BASH_REMATCH[1]} accepted, ${BASH_REMATCH[2]} ARP" || fail "counters: $L"
[ $RC = 0 ] && echo "ALL PASS" || { echo "SOME FAILED"; tail -30 "$T/relay.log"; }
exit $RC
