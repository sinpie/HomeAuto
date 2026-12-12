#!/bin/bash
# Complex CCTV (user 2026-12-12; events/cctv.c, relay/cctv.c): the channel check, pictures to the pads, the wallpad's own
# requests answered from LANcap's pictures while a pad watches, passed through otherwise.
#
#   [cc_srv] srv0 10.99.0.1 (+ .42 .43 .44) ──veth── wan0 [cc_box: lancap-relay, lancap-events, pads] lan0 ──veth── wp0 10.99.0.2 [cc_wp]
#   elevator :7020, cameras: .41 silent (no host), .42 JPEGs, .43 refuses (RST), .44 answers 404
#
#   1. the check 20 s after start: CCTV|S|0100 to a pad (after CAPS), the status line;
#   2. C1 (not live) -> Q1|gone; C2 -> J2 pictures, one request per 0.6 s at most, as the wallpad (its exact request);
#   3. two viewers on channel 2: still one request stream; C0 -> Q2|stop, then no more requests;
#   4. the wallpad asks channel 2 every 0.6 s while a pad watches: whole JPEGs, (almost) none of its requests reach the
#      camera; with no pad watching: every request reaches the camera (passed through);
#   5. the wallpad never gets a frame meant for a poll port; no sanitizer report.
# Run: sudo EVENTS_CMD=work/events-build/lancap-events-host flock /tmp/lancap-netns.lock scripts/test-cctv-netns.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
: "${EVENTS_CMD:=$HERE/work/events-build/lancap-events-host}"
: "${RELAY_BIN:=$HERE/work/relay-build/lancap-relay-host}"
: "${CTL_CMD:=$HERE/work/events-build/lancap-ctl-host}"
T="$(mktemp -d)"
PIDS=()
RC=0
fail() { echo "FAIL $*"; RC=1; }
pass() { echo "PASS $*"; }
cleanup() {
	for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
	for n in cc_srv cc_wp cc_box; do ip netns pids $n 2>/dev/null | xargs -r kill -9 2>/dev/null || true; done
	for n in cc_srv cc_wp cc_box; do ip netns del $n 2>/dev/null || true; done
	rm -f /run/lancap-poll-filter /run/lancap-poll-off
	[ -n "${CORNER_KEEP:-}" ] && { mkdir -p "$CORNER_KEEP"; cp -r "$T"/. "$CORNER_KEEP"/ 2>/dev/null || true; }
	rm -rf "$T"
}
trap cleanup EXIT
for n in cc_srv cc_wp cc_box; do ip netns del $n 2>/dev/null || true; ip netns add $n; ip -n $n link set lo up; done
rm -f /run/lancap-poll-filter /run/lancap-poll-off
ip link add srv0 netns cc_srv type veth peer name wan0 netns cc_box
ip link add wp0 netns cc_wp type veth peer name lan0 netns cc_box
ip -n cc_srv addr add 10.99.0.1/24 dev srv0
for a in 42 43 44; do ip -n cc_srv addr add 10.99.0.$a/24 dev srv0; done
ip -n cc_srv link set srv0 up
ip -n cc_wp addr add 10.99.0.2/24 dev wp0; ip -n cc_wp link set wp0 up
ip netns exec cc_wp sysctl -qw net.ipv4.ip_local_port_range="50000 50999"
ip netns exec cc_srv ethtool -K srv0 tx off >/dev/null 2>&1 || true
ip netns exec cc_wp ethtool -K wp0 tx off >/dev/null 2>&1 || true

cat > "$T/lancap.conf" <<EOF
WAN_IF=wan0
LAN_IF=lan0
ELEV_POLL=0
INTERCOM_DOORS=9003:1
INTERCOM_RELAY=1
WIRE_RELAY=1
RELAY_STATE=$T/relay.state
RELAY_CTL=$T/relay.ctl
LEARN_FILE=$T/learned.conf
LEARN_REMOUNT=0
SETTINGS_FILE=$T/settings.conf
CTL_SOCKET=$T/ctl.sock
INTERCOM_FILE=$T/intercom.conf
HIST_FILE=$T/history.conf
PAGES_FILE=$T/pages.conf
ENERGY_RESERVE_MB=1
WIFI_RUN=$T
SERVER_PAGES=1
SERVER_HTTP=10.99.0.1
ENERGY_POLL_MIN=0
ENERGY_BACKFILL_MONTHS=0
CCTV_HOSTS=10.99.0.41,10.99.0.42,10.99.0.43,10.99.0.44
EOF
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_LOCAL_CONF="$T/none.conf" LANCAP_SIDES="$T/sides" LANCAP_CTL_SOCKET="$T/ctl.sock"

# the fake servers: elevator on .1:7020, cameras; every camera request logged as "<time> <camera> <client port> <ok|bad request>"
cat > "$T/server.py" <<'EOF'
import socket, sys, threading, time, os
REQ = b"GET /cgi-bin/fwcamimg.cgi?FwModId=0&PortId=0&FwCgiVer=0x0001 HTTP /1.1\r\n\r\n"
log = open(sys.argv[1], "a", buffering=1)
def elev():
    s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("10.99.0.1", 7020)); s.listen(8)
    while True:
        c, a = s.accept(); c.recv(64); c.sendall(bytes.fromhex("000000000a1212020003000001") + bytes([12, 0])); c.close()
n = [0]
def cam(ip, code):
    s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind((ip, 80)); s.listen(16)
    while True:
        c, a = s.accept()
        try:
            c.settimeout(3); d = b""
            while b"\r\n\r\n" not in d:
                k = c.recv(4096)
                if not k: break
                d += k
            log.write("%.3f %s %d %s\n" % (time.time(), ip, a[1], "ok" if d == REQ else "bad:" + d[:40].hex()))
            if code == 200:
                n[0] += 1
                body = b"\xff\xd8" + (b"pic%06d" % n[0]) + os.urandom(20000) + b"\xff\xd9"
                c.sendall(b"HTTP/1.1 200 OK\r\nServer: GoAhead-Webs\r\nContent-Length: %d\r\nContent-Type:image/jpeg\r\n\r\n" % len(body) + body)
            else:
                c.sendall(b"HTTP/1.1 404 Not Found\r\nServer: GoAhead-Webs\r\nContent-Length: 0\r\n\r\n")
        except OSError:
            pass
        c.close()
threading.Thread(target=elev, daemon=True).start()
threading.Thread(target=cam, args=("10.99.0.44", 404), daemon=True).start()
print("LISTENING", flush=True)
cam("10.99.0.42", 200)
EOF
# the wallpad: its elevator request (proves its address), or its CCTV screen: channel 2 every 0.6 s for N seconds
cat > "$T/wallpad.py" <<'EOF'
import socket, sys, time
REQ = b"GET /cgi-bin/fwcamimg.cgi?FwModId=0&PortId=0&FwCgiVer=0x0001 HTTP /1.1\r\n\r\n"
if sys.argv[1] == "elev":
    s = socket.create_connection(("10.99.0.1", 7020), 5); s.sendall(bytes.fromhex("2f01e005120a120101000000ff")); print("ELEV", s.recv(64).hex()); sys.exit()
end = time.time() + float(sys.argv[2]); good = bad = 0; seen = set()
while time.time() < end:
    t0 = time.time()
    try:
        s = socket.create_connection(("10.99.0.42", 80), 5); s.settimeout(5); s.sendall(REQ); d = b""
        while True:
            k = s.recv(65536)
            if not k: break
            d += k
        s.close()
        h, _, b = d.partition(b"\r\n\r\n")
        cl = int([l.split(b":")[1] for l in h.split(b"\r\n") if l.lower().startswith(b"content-length")][0])
        if h.startswith(b"HTTP/1.1 200") and len(b) == cl and b[:2] == b"\xff\xd8" and b[-2:] == b"\xff\xd9": good += 1; seen.add(b[2:11])
        else: bad += 1
    except Exception as e:
        bad += 1; print("ERR", e)
    time.sleep(max(0, 0.6 - (time.time() - t0)))
print("WALLPAD good %d bad %d distinct %d" % (good, bad, len(seen)), flush=True)
EOF
reqs() { awk -v a="$1" -v lo="$2" -v hi="$3" '$2 == a && $3 >= lo && $3 <= hi' "$T/cam.log" | wc -l; }

ip netns exec cc_srv python3 "$T/server.py" "$T/cam.log" >"$T/server.out" 2>&1 & PIDS+=($!)
for i in $(seq 50); do grep -q LISTENING "$T/server.out" 2>/dev/null && break; sleep 0.1; done
touch "$T/cam.log"
ip netns exec cc_box sh "$SBIN/lancap-bridge" start >/dev/null
ip netns exec cc_box env LANCAP_RELAY_BIN="$RELAY_BIN" sh "$SBIN/lancap-relay-run" >"$T/relay.log" 2>&1 & PIDS+=($!)
for i in $(seq 50); do grep -q forwarding "$T/relay.log" && break; sleep 0.1; done
ip netns exec cc_wp tcpdump -n -i wp0 -w "$T/wp.pcap" 'tcp src port 80' >/dev/null 2>&1 & PIDS+=($!)
ip netns exec cc_box env LANCAP_TEST_SYNCED=1 $EVENTS_CMD >"$T/ev.log" 2>&1 & EV=$!; PIDS+=($EV)
sleep 2
ip netns exec cc_wp python3 "$T/wallpad.py" elev | grep -q ELEV && pass "the wallpad's elevator request answered" || fail "no elevator answer"
for i in $(seq 100); do grep -q "proven" "$T/ev.log" && [ -s "$T/learned.conf" ] && break; sleep 0.1; done
sleep 3   # the relay reads the learned set

echo "== the channel check (20 s after start)"
for i in $(seq 300); do grep -q "cctv: channel 4 does not answer\|event CCTV|S|0100" "$T/ev.log" && grep -c "does not answer" "$T/ev.log" | grep -q 3 && break; sleep 0.1; done
pad() { ip netns exec cc_box python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 --bind "$2" >"$T/$1.log" 2>&1 & PIDS+=($!); }
pad P 127.0.0.2
sleep 2
grep -q 'CCTV|S|0100' "$T/P.log" && pass "a pad gets CCTV|S|0100 (only channel 2 answers)" || { fail "no CCTV|S|0100: $(grep CCTV "$T/P.log" | head -3)"; grep cctv "$T/ev.log" | tail; }
ip netns exec cc_box $CTL_CMD status 2>/dev/null | grep -q '^cctv: on, channels 0100' && pass "status: cctv on, channels 0100" || fail "status: $(ip netns exec cc_box $CTL_CMD status 2>/dev/null | grep ^cctv)"
P0=$(reqs 10.99.0.42 40000 40063)
[ "$P0" -ge 1 ] && pass "the check asked the camera as the wallpad ($P0)" || fail "no check request at the camera"
grep -q "bad:" "$T/cam.log" && fail "a request differs from the wallpad's" || pass "every request is the wallpad's exact request"

echo "== a viewer: C1 (not live), C2 for 6 s, C0"
view() { ip netns exec cc_box python3 "$HERE/tests/fake_viewer.py" --connect 127.0.0.1 --bind "$2" --seconds "$3" --send "$4" >"$T/$1.log" 2>&1 & PIDS+=($!); }
N0=$(reqs 10.99.0.42 40000 40063)
view A 127.0.0.3 9 "0.5:C1,0.3:C2,6:C0"
sleep 10
grep -q 'Q 1|gone' "$T/A.log" && pass "C1 -> Q1|gone" || fail "no Q1|gone: $(grep ' Q ' "$T/A.log")"
J=$(grep -c 'cctv 2 .* jpeg' "$T/A.log" || true)
R=$(( $(reqs 10.99.0.42 40000 40063) - N0 ))
[ "$J" -ge 8 ] && pass "C2: $J whole pictures in 6 s" || fail "C2: only $J pictures"
[ "$R" -le 12 ] && pass "$R requests in 6 s (at most one per 0.6 s)" || fail "$R requests in 6 s"
grep -q 'NOT-JPEG' "$T/A.log" && fail "a picture that is not a JPEG" || true
grep -q 'Q 2|stop' "$T/A.log" && pass "C0 -> Q2|stop" || fail "no Q2|stop"
N1=$(reqs 10.99.0.42 40000 40063); sleep 3
[ "$(reqs 10.99.0.42 40000 40063)" = "$N1" ] && pass "no requests after C0" || fail "requests go on after C0"

echo "== two viewers on channel 2: one request stream"
N0=$(reqs 10.99.0.42 40000 40063)
view B 127.0.0.4 8 "0.5:C2"
view C 127.0.0.5 8 "0.5:C2"
sleep 9
R=$(( $(reqs 10.99.0.42 40000 40063) - N0 ))
JB=$(grep -c 'cctv 2 .* jpeg' "$T/B.log" || true); JC=$(grep -c 'cctv 2 .* jpeg' "$T/C.log" || true)
[ "$JB" -ge 8 ] && [ "$JC" -ge 8 ] && pass "both viewers get pictures ($JB, $JC)" || fail "viewers got $JB and $JC pictures"
[ "$R" -le 14 ] && pass "$R requests for two viewers in about 7.5 s (one stream)" || fail "$R requests for two viewers"

echo "== a slow pad: stops reading 6 s while another watches; it then gets the newest, not a backlog"
ip netns exec cc_box python3 "$HERE/tests/fake_viewer.py" --connect 127.0.0.1 --bind 127.0.0.8 --seconds 12 --send "0.3:C2" --stall 2:6 >"$T/S.log" 2>&1 & PIDS+=($!)
view F 127.0.0.9 12 "0.3:C2"
sleep 13
FJ=$(grep -c 'cctv 2 .* jpeg' "$T/F.log" || true)
[ "$FJ" -ge 14 ] && pass "the other pad kept its rate ($FJ pictures in about 11 s)" || fail "the other pad got only $FJ"
RS=$(sed -n 's/^\([0-9:]*\) resumed/\1/p' "$T/S.log")
BURST=$(awk -v r="$RS" '$1==r && / cctv 2 /' "$T/S.log" | wc -l)
[ -n "$RS" ] && [ "$BURST" -le 5 ] && pass "the slow pad got $BURST pictures in the second it resumed (no backlog)" || fail "the slow pad got $BURST pictures at once after resuming"
grep -q 'skipped for a pad behind' <<<"$(ip netns exec cc_box /usr/local/sbin/lancap-ctl status 2>/dev/null || true)$(cat "$T/ev.log")" || true
sleep 1

echo "== the kill switch while a pad watches: Q2|off after a few seconds, no requests, no busy loop"
view K 127.0.0.7 14 "0.3:C2"
sleep 2
touch /run/lancap-poll-off
N0=$(reqs 10.99.0.42 40000 40063); C0=$(awk '{print $14+$15}' /proc/$EV/stat)
sleep 9
[ "$(reqs 10.99.0.42 40000 40063)" -le "$((N0 + 1))" ] && pass "no camera requests with the kill switch" || fail "requests with the kill switch"
grep -q 'Q 2|off' "$T/K.log" && pass "the viewer got Q2|off" || fail "no Q2|off: $(grep ' Q ' "$T/K.log")"
CPU=$(( $(awk '{print $14+$15}' /proc/$EV/stat) - C0 ))
[ "$CPU" -lt 300 ] && pass "lancap-events used $CPU ticks in 9 s (no busy loop)" || fail "lancap-events used $CPU ticks in 9 s"
[ "$(grep -c 'pages: not requested' "$T/ev.log")" -le 3 ] && pass "no request spam in the log" || fail "$(grep -c 'pages: not requested' "$T/ev.log") 'not requested' lines"
rm -f /run/lancap-poll-off
sleep 4

echo "== the wallpad watches channel 2 while a pad does"
N0=$(reqs 10.99.0.42 40000 40063); W0=$(reqs 10.99.0.42 50000 50999)
view D 127.0.0.6 12 "0.3:C2"
sleep 1.5
ip netns exec cc_wp python3 "$T/wallpad.py" cctv 8 > "$T/wp1.out" 2>&1
W=$(( $(reqs 10.99.0.42 50000 50999) - W0 )); R=$(( $(reqs 10.99.0.42 40000 40063) - N0 ))
cat "$T/wp1.out" | tail -1
grep -q 'bad 0 ' "$T/wp1.out" && pass "the wallpad gets whole JPEGs while a pad watches" || fail "the wallpad: $(tail -1 "$T/wp1.out")"
G=$(sed -n 's/.*good \([0-9]*\).*/\1/p' "$T/wp1.out")
[ "${G:-0}" -ge 9 ] && pass "the wallpad got $G pictures in 8 s" || fail "the wallpad got ${G:-0} pictures"
[ "$W" -le 2 ] && pass "$W of the wallpad's requests reached the camera (answered from LANcap's pictures)" || fail "$W wallpad requests reached the camera"
[ "$R" -le 20 ] && pass "$R requests of LANcap in that time (one stream)" || fail "$R requests of LANcap"
sleep 6   # viewer D is gone; LANcap's last picture is older than the relay's 1.5 s

echo "== the wallpad alone: passed through"
W0=$(reqs 10.99.0.42 50000 50999); N0=$(reqs 10.99.0.42 40000 40063)
ip netns exec cc_wp python3 "$T/wallpad.py" cctv 5 > "$T/wp2.out" 2>&1
W=$(( $(reqs 10.99.0.42 50000 50999) - W0 ))
G=$(sed -n 's/.*good \([0-9]*\).*/\1/p' "$T/wp2.out")
grep -q 'bad 0 ' "$T/wp2.out" && [ "$W" = "$G" ] && [ "$W" -ge 6 ] && pass "all $W requests went to the camera and back" || fail "alone: $(tail -1 "$T/wp2.out"), $W at the camera"
[ "$(reqs 10.99.0.42 40000 40063)" = "$N0" ] && pass "LANcap asked nothing while no pad watches" || fail "LANcap asked while no pad watched"
ip netns exec cc_box kill -USR1 "$(pgrep -f "lancap-relay-(host|asan)" | head -1)" 2>/dev/null || true
sleep 0.5

kill -0 $EV && pass "lancap-events still running" || fail "lancap-events died"
pgrep -f "lancap-relay-(host|asan)" >/dev/null && pass "lancap-relay still running" || fail "lancap-relay died"
pkill -INT -f "tcpdump -n -i wp0" 2>/dev/null || true; sleep 1
N=$(tcpdump -n -r "$T/wp.pcap" 'tcp src port 80 and dst portrange 40000-40063' 2>/dev/null | wc -l)
[ "$N" = 0 ] && pass "the wallpad got no frame meant for a poll port" || fail "the wallpad got $N frames for a poll port"
grep 'cctv (' "$T/relay.log" | tail -1
if grep -qE 'ERROR: AddressSanitizer|runtime error|LeakSanitizer' "$T/ev.log" "$T/relay.log"; then fail "sanitizer"; grep -hE 'ERROR|runtime error' "$T/ev.log" "$T/relay.log" | head; fi
[ $RC = 0 ] && echo "ALL PASSED (suite)" || { echo "--- ev.log (cctv)"; grep -E 'cctv|pages|wallpad' "$T/ev.log" | tail -40 | sed 's/^/  /'; echo "--- relay.log"; tail -20 "$T/relay.log" | sed 's/^/  /'; }
exit $RC
