#!/bin/bash
# Test the broker links of lancap-relay (WALLPAD_PROXY.md §4.7) on the build host without the board.
#
#   [ns ln_srv] srv0 10.99.0.1 ──veth── wan0 [ns ln_box: lancap-relay] lan0 ──veth── wp0 10.99.0.2 [ns ln_wp]
#
# Checks: car alert (7001) and lobby call (1720) connections from the server end at the broker on both sides (the server
# sees the broker's SYN+ACK and window, the wallpad the broker's SYN) and the bytes arrive unchanged both ways (300 KB
# echo); a wallpad that refuses or is off is seen by the server as before on 1720 (refused / no answer), 7001 is accepted by the broker (§6); the elevator (7020):
# the first status request goes to the server, the next one within ELEV_CACHE_SEC is answered by the broker (the server
# sees nothing), an old reply is not used, calls always go to the server, and a wallpad that does not close gets the
# broker's FIN; the address guard stops new broker links when the wallpad's port shows another address for the wallpad
# MAC; after the relay is killed mid-connection the kernel bridge carries that connection on (same sequence numbers).
# Run: sudo scripts/test-links-netns.sh   (scripts/build-relay.sh host first; needs iproute2, tcpdump, python3, ethtool)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
BIN="$HERE/work/relay-build/lancap-relay-host"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
[ -x "$BIN" ] || { echo "build it first: scripts/build-relay.sh host" >&2; exit 1; }

T="$(mktemp -d)"
PIDS=()
RC=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; RC=1; }
cleanup() {
	for p in "${PIDS[@]}"; do kill -9 "$p" 2>/dev/null || true; done
	wait 2>/dev/null || true
	# processes started through a function are children of a subshell: kill what still runs in the namespaces
	for n in ln_srv ln_wp ln_box; do ip netns pids $n 2>/dev/null | xargs -r kill -9 2>/dev/null || true; done
	for n in ln_srv ln_wp ln_box; do ip netns del $n 2>/dev/null || true; done
	rm -rf "$T"
}
trap cleanup EXIT
for n in ln_srv ln_wp ln_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
ip link add srv0 netns ln_srv type veth peer name wan0 netns ln_box
ip link add wp0 netns ln_wp type veth peer name lan0 netns ln_box
ip -n ln_srv addr add 10.99.0.1/24 dev srv0; ip -n ln_srv link set srv0 up
ip -n ln_wp addr add 10.99.0.2/24 dev wp0; ip -n ln_wp link set wp0 up
# veth leaves TCP/UDP checksums to the NIC; a packet socket would forward them unfinished (real NICs finish them)
ip netns exec ln_srv ethtool -K srv0 tx off >/dev/null; ip netns exec ln_wp ethtool -K wp0 tx off >/dev/null
WPMAC=$(ip netns exec ln_wp cat /sys/class/net/wp0/address)
SRVMAC=$(ip netns exec ln_srv cat /sys/class/net/srv0/address)
learned() { printf 'WP_IP=10.99.0.2\nWP_MAC=%s\nSRV_IP=10.99.0.1\nHOP_MAC=%s\nREQ=2f01e005120a12010100630' "$WPMAC" "$SRVMAC" > "$T/learned.conf"; printf '0ff\n' >> "$T/learned.conf"; }
learned
cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
WIRE_RELAY=1
LEARN_FILE=$T/learned.conf
RELAY_STATE=$T/relay.state
SPLICE_PORTS="7001 1720"
ELEV_CACHE_SEC=3
EOF
export LANCAP_CONF="$T/lancap.conf" LANCAP_LOCAL_CONF="$T/none"
box() { ip netns exec ln_box "$@"; }
srv() { ip netns exec ln_srv "$@"; }
wp() { ip netns exec ln_wp "$@"; }
start_relay() {
	ip netns exec ln_box env LANCAP_RELAY_BIN="$BIN" sh "$SBIN/lancap-relay-run" >>"$T/relay.log" 2>&1 & RPID=$!; PIDS+=($RPID)
	for i in $(seq 50); do [ "$(grep -c 'forwarding wan0' "$T/relay.log")" -ge "$1" ] && return 0; sleep 0.1; done
	fail "relay did not start: $(cat "$T/relay.log")"
}
counters() { kill -USR1 $RPID; sleep 0.3; grep 'broker links o' "$T/relay.log" | grep 'connections' | tail -1; }

box sh "$SBIN/lancap-bridge" start >/dev/null
start_relay 1
wp ping -c 2 -i 0.2 -W 1 10.99.0.1 >/dev/null && pass "ping through the relay" || fail "ping"
for i in $(seq 30); do [ -e "$T/relay.state" ] && break; sleep 0.1; done
[ -e "$T/relay.state" ] && pass "broker links on after the wallpad MAC was seen (state file)" || fail "no state file: $(tail -3 "$T/relay.log")"
grep -q '^WALLPAD_IF=lan0$' "$T/relay.state" 2>/dev/null && pass "wallpad port found: lan0" || fail "wallpad port: $(cat "$T/relay.state" 2>/dev/null)"

echo "== car alert (7001): broker links on both sides"
ip netns exec ln_srv tcpdump -n -v -i srv0 -U -w "$T/car-srv.pcap" 'tcp port 7001' 2>/dev/null & TD1=$!; PIDS+=($TD1)
ip netns exec ln_wp tcpdump -n -v -i wp0 -U -w "$T/car-wp.pcap" 'tcp port 7001' 2>/dev/null & TD2=$!; PIDS+=($TD2)
sleep 1
wp python3 -c '
import socket; s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("10.99.0.2", 7001)); s.listen(1); s.settimeout(10)
c, _ = s.accept(); d = b""
while True:
    x = c.recv(4096)
    if not x: break
    d += x
open("'"$T"'/car.txt", "wb").write(d); c.close()' & CP=$!; PIDS+=($CP); sleep 0.5
srv python3 -c '
import socket, time; s = socket.create_connection(("10.99.0.2", 7001), timeout=5)
s.sendall(bytes(16) + b"2026120818439999"); time.sleep(0.5); s.close()'
wait $CP 2>/dev/null || true
[ "$(od -An -c "$T/car.txt" 2>/dev/null | tr -d ' \n')" = '\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\02026120818439999' ] && pass "the wallpad got the 32 bytes unchanged" || fail "wallpad got: $(od -An -tx1 "$T/car.txt" 2>/dev/null | tr -d '\n')"
sleep 0.5; kill -INT $TD1 $TD2 2>/dev/null || true; wait $TD1 $TD2 2>/dev/null || true
SA=$(tcpdump -n -r "$T/car-srv.pcap" 'src host 10.99.0.2 and tcp[tcpflags] & (tcp-syn|tcp-ack) == (tcp-syn|tcp-ack)' 2>/dev/null | head -1 || true)
echo "$SA" | grep -q 'win 16384, options \[mss 1460\]' && pass "the server's SYN+ACK came from the broker (window 16384, MSS only)" || fail "SYN+ACK at the server: $SA"
SY=$(tcpdump -n -r "$T/car-wp.pcap" 'dst host 10.99.0.2 and tcp[tcpflags] & (tcp-syn|tcp-ack) == tcp-syn' 2>/dev/null | head -1 || true)
echo "$SY" | grep -q 'win 16384, options \[mss 1460\]' && pass "the wallpad's SYN came from the broker" || fail "SYN at the wallpad: $SY"
SEQS=$(tcpdump -n -r "$T/car-srv.pcap" 'src host 10.99.0.1 and tcp[tcpflags] & tcp-syn != 0' 2>/dev/null | grep -o 'seq [0-9]*' | head -1 || true)
SEQW=$(tcpdump -n -r "$T/car-wp.pcap" 'dst host 10.99.0.2 and tcp[tcpflags] & tcp-syn != 0' 2>/dev/null | grep -o 'seq [0-9]*' | head -1 || true)
[ -n "$SEQS" ] && [ "$SEQS" = "$SEQW" ] && pass "same initial sequence number on both sides ($SEQS)" || fail "ISN server '$SEQS' wallpad '$SEQW'"
# the wallpad here is Linux: its own segments carry TCP timestamps; the broker's never do
WTS=$(tcpdump -n -r "$T/car-srv.pcap" 'src host 10.99.0.2' 2>/dev/null | grep -c 'TS val' || true)
ALL=$(tcpdump -n -r "$T/car-srv.pcap" 'src host 10.99.0.2' 2>/dev/null | wc -l || true)
[ "$WTS" = 0 ] && [ "$ALL" -ge 2 ] && pass "every segment the server got for the wallpad came from the broker ($ALL, none with the wallpad's timestamps)" || fail "server got $ALL segments, $WTS from the wallpad itself"

echo "== refused, off"
R=$(srv python3 -c '
import socket
try: socket.create_connection(("10.99.0.2", 1720), timeout=5); print("open")
except ConnectionRefusedError: print("refused")
except Exception as e: print(type(e).__name__)')
[ "$R" = refused ] && pass "no listener on the wallpad: the server is refused (as before)" || fail "refused case: $R"
wp ip link set wp0 down
R=$(srv python3 -c '
import socket
try: socket.create_connection(("10.99.0.2", 1720), timeout=3); print("open")
except Exception as e: print(type(e).__name__)')
[ "$R" = TimeoutError ] || [ "$R" = timeout ] && pass "wallpad off: a call (1720) gets no answer (no false accept)" || fail "wallpad off, 1720: $R"
# 7001: the broker is the wallpad toward the server (WALLPAD_PROXY.md §6, RELAY_ACCEPT): accepted at once
R=$(srv python3 -c '
import socket
try: socket.create_connection(("10.99.0.2", 7001), timeout=3); print("open")
except Exception as e: print(type(e).__name__)')
wp ip link set wp0 up; sleep 1
[ "$R" = open ] && pass "wallpad off: car arrival (7001) accepted by the broker" || fail "wallpad off, 7001: $R"

echo "== 300 KB both ways (lobby call port 1720)"
wp python3 -c '
import socket; s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("10.99.0.2", 1720)); s.listen(1); s.settimeout(20)
c, _ = s.accept()
while True:
    x = c.recv(65536)
    if not x: break
    c.sendall(x)
c.close()' & EP=$!; PIDS+=($EP); sleep 0.5
R=$(srv timeout 60 python3 -c '
import socket, threading, hashlib; s = socket.create_connection(("10.99.0.2", 1720), timeout=20)
d = bytes((i * 7 + 3) % 251 for i in range(300000)); got = []
def rd():
    while True:
        x = s.recv(65536)
        if not x: break
        got.append(x)
t = threading.Thread(target=rd); t.start(); s.sendall(d); s.shutdown(socket.SHUT_WR); t.join(30)
print("same" if b"".join(got) == d else "differ %d" % len(b"".join(got)))')
wait $EP 2>/dev/null || true
[ "$R" = same ] && pass "300 KB echoed back unchanged through both broker links" || fail "echo: $R"

echo "== elevator (7020)"
srv python3 -c '
import socket, threading
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("10.99.0.1", 7020)); s.listen(8); n = [0]
def one(c):
    q = b""
    while len(q) < 13:
        x = c.recv(64)
        if not x: break
        q += x
    if len(q) == 13:
        n[0] += 1; open("'"$T"'/elev-n.txt", "w").write(str(n[0]))
        c.sendall(bytes([0,0,0,0,0x0a,0x12,0x12,2,0,3,0,0,1,n[0],0]) if q[12] == 0xff else bytes([0,0,0,0,0x0a,0x12,0x12,2,0,1,0,0,1]))
    while c.recv(64): pass
    c.close()
while True:
    c, _ = s.accept(); threading.Thread(target=one, args=(c,), daemon=True).start()' & ES=$!; PIDS+=($ES); sleep 0.5
q() {   # $1 = last request byte (hex); prints the reply in hex; $2 = "hold": do not close, wait for the broker's FIN
	wp timeout 10 python3 -c '
import socket, sys, time; s = socket.create_connection(("10.99.0.1", 7020), timeout=5)
s.sendall(bytes.fromhex("2f01e005120a1201010063" + "00" + sys.argv[1])); r = b""
want = 15 if sys.argv[1] == "ff" else 13
while len(r) < want:
    x = s.recv(64)
    if not x: break
    r += x
if sys.argv[2] == "hold":
    t = time.time(); x = s.recv(64); print(r.hex(), "eof" if x == b"" else "data", round(time.time() - t, 1))
else:
    s.close(); print(r.hex())' "$1" "${2:-}"
}
n() { cat "$T/elev-n.txt" 2>/dev/null || echo 0; }
R1=$(q ff); [ "$(n)" = 1 ] && [ "${R1:26:2}" = 01 ] && pass "first status request: to the server (no reply known yet)" || fail "first: reply $R1, server saw $(n)"
R2=$(q ff); [ "$(n)" = 1 ] && [ "$R2" = "$R1" ] && pass "second status request: answered by the broker, the server saw nothing" || fail "second: reply $R2, server saw $(n)"
sleep 3.5
R3=$(q ff); [ "$(n)" = 2 ] && [ "${R3:26:2}" = 02 ] && pass "reply older than ELEV_CACHE_SEC: request goes to the server" || fail "old: reply $R3, server saw $(n)"
R4=$(q 01); [ "$(n)" = 3 ] && [ "$R4" = 000000000a1212020001000001 ] && pass "call: always to the server, its reply back ($R4)" || fail "call: reply $R4, server saw $(n)"
R5=$(q ff hold); [ "$(n)" = 3 ] && echo "$R5" | grep -q ' eof ' && pass "cached answer, wallpad keeps the connection: the broker closes like the server ($R5)" || fail "hold: $R5, server saw $(n)"
C=$(counters); echo "$C" | grep -q 'elevator 2 answered from the cache + 3 passed to the server' && pass "relay counters: $C" || fail "counters: $C"

echo "== address guard"
wp ip addr add 10.99.0.9/24 dev wp0
wp ping -c 1 -W 1 -I 10.99.0.9 10.99.0.1 >/dev/null || true
sleep 0.5
grep -q 'address guard: the wallpad MAC' "$T/relay.log" && pass "guard: the wallpad MAC with another IP noticed" || fail "guard not tripped: $(tail -3 "$T/relay.log")"
[ ! -e "$T/relay.state" ] && pass "broker links off (state file gone)" || fail "state file still there"
ip netns exec ln_srv tcpdump -n -i srv0 -U -w "$T/g.pcap" 'tcp port 7001' 2>/dev/null & TD3=$!; PIDS+=($TD3); sleep 1
wp python3 -c '
import socket; s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("10.99.0.2", 7001)); s.listen(1); s.settimeout(10)
c, _ = s.accept(); c.recv(64); c.close()' & CP=$!; PIDS+=($CP); sleep 0.5
srv python3 -c '
import socket, time; s = socket.create_connection(("10.99.0.2", 7001), timeout=5); s.sendall(b"x" * 32); time.sleep(0.3); s.close()' || true
wait $CP 2>/dev/null || true; sleep 0.3; kill -INT $TD3 2>/dev/null || true; wait $TD3 2>/dev/null || true
tcpdump -n -r "$T/g.pcap" 'src host 10.99.0.2 and tcp[tcpflags] & tcp-syn != 0' 2>/dev/null | grep -q 'win 16384' && fail "a broker link while the guard is tripped" || pass "guard tripped: the connection is passed on unchanged (the wallpad answers itself)"
wp ip addr del 10.99.0.9/24 dev wp0
sleep 1.1; learned   # a new learned set (lancap-events writes one when the wallpad's request shows its address)
for i in $(seq 80); do [ -e "$T/relay.state" ] && break; sleep 0.1; done
[ -e "$T/relay.state" ] && pass "learned set written again: guard reset, broker links on" || fail "links not back: $(tail -3 "$T/relay.log")"

echo "== relay killed mid-connection: the kernel bridge carries it on"
wp python3 -c '
import socket; s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("10.99.0.2", 1720)); s.listen(1); s.settimeout(20)
c, _ = s.accept()
while True:
    x = c.recv(65536)
    if not x: break
    c.sendall(x)
c.close()' & EP=$!; PIDS+=($EP); sleep 0.5
srv python3 -c '
import socket, time, os
s = socket.create_connection(("10.99.0.2", 1720), timeout=10)
s.sendall(b"before"); r = s.recv(64); assert r == b"before", r
open("'"$T"'/mid.flag", "w").write("1")
while not os.path.exists("'"$T"'/mid.go"): time.sleep(0.05)
s.sendall(b"after the relay"); r = b""
while len(r) < 15:
    x = s.recv(64)
    if not x: break
    r += x
open("'"$T"'/mid.txt", "w").write(r.decode(errors="replace")); s.close()' & MP=$!; PIDS+=($MP)
for i in $(seq 50); do [ -e "$T/mid.flag" ] && break; sleep 0.1; done
kill -9 $RPID; wait $RPID 2>/dev/null || true
box sh "$SBIN/lancap-bridge" attach >/dev/null
touch "$T/mid.go"; wait $MP 2>/dev/null || true; wait $EP 2>/dev/null || true
[ "$(cat "$T/mid.txt" 2>/dev/null)" = "after the relay" ] && pass "the call connection went on through the kernel bridge" || fail "after the kill: '$(cat "$T/mid.txt" 2>/dev/null)'"

# the only link that may end without both sides closing: the one to the wallpad that was off
B=$(grep 'lancap-relay: link ' "$T/relay.log" | grep -v -e 'no answer from the other side' -e 'RST from the other side' || true)
[ -z "$B" ] && pass "no other broker link ended badly" || fail "links ended badly: $B"
[ $RC = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; cat "$T/relay.log"; }
exit $RC
