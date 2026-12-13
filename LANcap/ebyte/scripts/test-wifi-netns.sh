#!/bin/bash
# Test the Wi-Fi setup network (WIFI_SETUP.md) without the board: lancap-wifi against a fake wpa_cli (tests/fake_wpa_cli.pl,
# fake networkctl and iw in PATH, LANCAP_WIFI_FAST=1: seconds instead of minutes), and the WIFI|... pad lines of
# lancap-events in a network namespace with fake pads (tests/fake_pad.py, test key).
#
# Checks (lancap-wifi):
#   1. no home network for SETUP_AFTER s -> setup network (mode=2, WPA2 CCMP, fixed SSID, PSK from the config), networkd
#      reconfigured, state MODE=setup; the password never in the log;
#   2. a pad's profile (apply) -> pad network priority 10, scan_ssid 1, setup network removed, MODE=sta, LAST=ok;
#   3. a wrong key -> after STA_TRY back to the setup network, LAST=fail:wrong_key; not found -> fail:not_found;
#      associated without an address -> fail:no_dhcp;
#   4. "setup S" opens it on purpose and it closes after S s; "sta" closes it at once;
#   5. a joined pad (station dump) keeps the setup network open;
#   6. a killed daemon: "lancap-wifi cleanup" removes the setup network and enables every profile;
#   7. a restart loads the pad's profile from WIFI_FILE; no wpa_supplicant -> waits, no setup network;
#      no SETUP_PSK -> no setup network and no busy loop.
# Checks (lancap-events):
#   8. a profile in pieces -> WIFI|OK, /run file and "apply" command, WIFI_FILE saved 0600, never logged;
#   9. refused: no BEGIN, wrong length, short password, open network, too soon after the last one; the link stays up;
#  10. every pad gets WIFI|MODE on connect and when lancap-wifi's state changes, and WIFI|LAST|fail|... in setup mode.
# Run: sudo scripts/test-wifi-netns.sh     (needs iproute2, tcpdump, perl with Digest::SHA, python3)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
for t in ip tcpdump perl python3; do command -v $t >/dev/null || { echo "missing: $t" >&2; exit 1; }; done

T="$(mktemp -d)"
PIDS=()
RC=0
NS=lw_wifi
fail() { echo "FAIL $*"; RC=1; }
pass() { echo "PASS $*"; }
cleanup() {
	for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
	wait 2>/dev/null || true
	ip netns del $NS 2>/dev/null || true
	rm -rf "$T"
}
trap cleanup EXIT

# ---- lancap-wifi with fake tools ----
mkdir -p "$T/bin" "$T/wpa" "$T/run" "$T/run2"
printf '#!/bin/sh\nexec perl %s "$@"\n' "$HERE/tests/fake_wpa_cli.pl" > "$T/bin/wpa_cli"
printf '#!/bin/sh\necho "$*" >> "%s/networkctl.log"\n' "$T" > "$T/bin/networkctl"
printf '#!/bin/sh\n[ "$3" = station ] && [ -e "%s/wpa/station" ] && echo "Station 02:00:00:00:00:01 (on wlan0)"\nexit 0\n' "$T" > "$T/bin/iw"
chmod 755 "$T/bin/"*
SPSK='setup-test-pass1'
cat > "$T/wifi-test.conf" <<EOF
SETUP_AFTER=3
SETUP_AP_SEC=4
STA_TRY=3
WIFI_FILE=$T/wifi.conf
EOF
echo "SETUP_PSK=$SPSK" > "$T/panel-wifi.conf"
printf '0\tssid="ImageNet"\tpsk="imagepass1"\n' > "$T/wpa/nets"
echo not_found > "$T/wpa/home"
export FAKE_WPA="$T/wpa"
WENV() { echo PATH="$T/bin:$PATH" LANCAP_WIFI_FAST=1 LANCAP_CONF="$T/wifi-test.conf" LANCAP_LOCAL_CONF="$T/none" \
	LANCAP_PANEL_CONF="${PCONF:-$T/panel-wifi.conf}" LANCAP_WIFI_RUN="$T/run" LANCAP_WPA_CLI="$T/bin/wpa_cli"; }
W() { env $(WENV) ${WIFI_CMD:-perl $SBIN/lancap-wifi} "$@"; }
# not through a function: $! must be the daemon itself (env execs perl), or a kill hits only a subshell
wstart() { env $(WENV) ${WIFI_CMD:-perl $SBIN/lancap-wifi} >>"$T/wifi.log" 2>&1 & WP=$!; PIDS+=($WP); }
st() { sed -n "s/^$1=//p" "$T/run/lancap-wifi.state" 2>/dev/null; }
waitfor() {   # key value seconds
	local i
	for ((i = 0; i < $3 * 10; i++)); do [ "$(st "$1")" = "$2" ] && return 0; sleep 0.1; done
	return 1
}
hex() { printf '%s' "$1" | od -An -tx1 | tr -d ' \n'; }
apply() {   # ssid password: what lancap-events hands over
	printf 'SSID=%s\nPSK=%s\n' "$(hex "$1")" "$(hex "$2")" > "$T/run/lancap-wifi.new"
	echo apply >> "$T/run/lancap-wifi.cmd"
}
nets() { cat "$T/wpa/nets"; }

echo "== 1. no home network -> setup network"
wstart
waitfor MODE setup 8 && pass "setup network after SETUP_AFTER" || { fail "no setup network"; cat "$T/wifi.log"; }
nets | grep -P '\tmode=2\t' | grep -q 'ssid="lancap-wifi-setup"' && pass "AP network: mode=2, SSID lancap-wifi-setup" || { fail "AP network"; nets; }
nets | grep -P '\tmode=2\t' | grep -q 'group=CCMP' && nets | grep -P '\tmode=2\t' | grep -q 'proto=RSN' && pass "WPA2 CCMP" || fail "AP security"
nets | grep -q "psk=\"$SPSK\"" && pass "setup PSK from the config" || fail "setup PSK"
grep -q 'reconfigure wlan0' "$T/networkctl.log" && pass "networkd reconfigured" || fail "no networkctl reconfigure"
grep -q "$SPSK" "$T/wifi.log" "$T/wpa/log" && fail "setup password in a log" || pass "setup password not logged"

echo "== 2. a pad's profile"
echo ok > "$T/wpa/home"
apply HomeNet 'home pass 1"x'
waitfor MODE sta 8 && pass "home network joined (MODE=sta)" || { fail "not sta"; cat "$T/run/lancap-wifi.state"; tail "$T/wifi.log"; }
[ "$(st SSID)" = "$(hex HomeNet)" ] && [ "$(st LAST)" = ok ] && pass "SSID and LAST=ok in the state" || fail "state: $(cat "$T/run/lancap-wifi.state")"
nets | grep 'priority=10' | grep 'scan_ssid=1' | grep -q 'psk="home pass 1"x"' && pass "pad network: priority 10, scan_ssid 1, password as given" || { fail "pad network"; nets; }
nets | grep -q 'mode=2' && fail "setup network still there" || pass "setup network removed"
grep -q 'DISABLED' <(perl "$HERE/tests/fake_wpa_cli.pl" list_networks) && fail "a profile left disabled" || pass "all profiles enabled again"
[ -e "$T/run/lancap-wifi.new" ] && fail "/run profile file left" || pass "/run profile file removed"
grep -q 'home pass' "$T/wifi.log" && fail "pad password in the log" || pass "pad password not logged"

echo "== 3. failures"
echo wrong_key > "$T/wpa/home"
apply HomeNet 'wrong-pass-1'
waitfor LAST fail:wrong_key 10 && waitfor MODE setup 2 && pass "wrong key -> setup network, LAST=fail:wrong_key" || { fail "wrong key: $(cat "$T/run/lancap-wifi.state")"; tail "$T/wifi.log"; }
[ "$(nets | grep -c 'priority=10')" = 1 ] && pass "one pad profile (the old one replaced)" || { fail "pad profiles"; nets; }
echo not_found > "$T/wpa/home"
apply OtherNet 'other-pass-1'
waitfor LAST fail:not_found 10 && pass "not found -> fail:not_found" || fail "not found: $(cat "$T/run/lancap-wifi.state")"
echo no_dhcp > "$T/wpa/home"
apply HomeNet 'home-pass-1'
waitfor LAST fail:no_dhcp 10 && pass "no address -> fail:no_dhcp" || fail "no dhcp: $(cat "$T/run/lancap-wifi.state")"

echo "== 4. asked for / closed by hand"
echo ok > "$T/wpa/home"
W sta
waitfor MODE sta 8 && pass "'sta' closes the setup network" || fail "sta: $(cat "$T/run/lancap-wifi.state")"
W setup 3
waitfor MODE setup 4 && pass "'setup 3' opens it" || fail "setup 3"
t0=$SECONDS; waitfor MODE sta 12 && pass "it closes after the asked time ($((SECONDS - t0)) s)" || fail "still setup"
W setup abc 2>/dev/null && fail "bad argument accepted" || pass "bad argument refused"

echo "== 5. a joined pad keeps it open"
touch "$T/wpa/station"
W setup 2
waitfor MODE setup 4
sleep 6
[ "$(st MODE)" = setup ] && pass "setup network stays while a pad is joined" || fail "closed with a pad on it"
waitfor MODE sta 20 && pass "but not forever: closed at the limit with the pad still on it" || fail "setup network held open by a joined pad"
rm -f "$T/wpa/station"
W setup 30
waitfor MODE setup 4
ons=$(grep -c "setup network 'lancap-wifi-setup' on" "$T/wifi.log")
W setup 30
sleep 2
[ "$(grep -c "setup network 'lancap-wifi-setup' on" "$T/wifi.log")" = "$ons" ] && grep -q 'open for 30s more' "$T/wifi.log" \
	&& pass "'setup' while open only extends it (not rebuilt)" || fail "setup while open"
W sta
waitfor MODE sta 8 || fail "sta after station left"

echo "== 5b. wpa_supplicant lost the pad's profile (restart / re-plug)"
printf 'SSID=%s\nPSK=%s\n' "$(hex HomeNet)" "$(hex home-pass-1)" > "$T/wifi.conf"   # what lancap-events saved
grep -v 'lancap_pad' "$T/wpa/nets" > "$T/wpa/nets.x"; mv "$T/wpa/nets.x" "$T/wpa/nets"
sleep 4
[ "$(nets | grep -c 'id_str="lancap_pad"')" = 1 ] && pass "pad profile added again" || { fail "pad profile not restored"; nets; }

echo "== 6. killed daemon, cleanup"
W setup 60
waitfor MODE setup 4
kill -9 $WP; wait $WP 2>/dev/null || true
nets | grep -q 'mode=2' && pass "(killed in setup mode)" || fail "setup network missing before cleanup"
W cleanup >>"$T/wifi.log" 2>&1
nets | grep -q 'mode=2' && fail "cleanup left the setup network" || pass "cleanup removed the setup network"
grep -q DISABLED <(perl "$HERE/tests/fake_wpa_cli.pl" list_networks) && fail "cleanup left profiles disabled" || pass "cleanup enabled every profile"

echo "== 7. restart, no wpa_supplicant, no setup password"
printf 'SSID=%s\nPSK=%s\n' "$(hex SavedNet)" "$(hex saved-pass-1)" > "$T/wifi.conf"
printf '0\tssid="ImageNet"\tpsk="imagepass1"\n' > "$T/wpa/nets"
wstart
sleep 2
nets | grep 'priority=10' | grep -q "ssid=$(hex SavedNet)" && pass "pad profile loaded from WIFI_FILE" || { fail "saved profile not loaded"; nets; }
for i in 1 2; do kill $WP; wait $WP 2>/dev/null || true; wstart; sleep 2; done
[ "$(nets | grep -c 'priority=10')" = 1 ] && pass "restarts do not pile up pad profiles" || { fail "pad profiles after restarts"; nets; }
kill $WP; wait $WP 2>/dev/null || true
echo down > "$T/wpa/home"
: > "$T/wifi.log"
wstart
sleep 6
grep -q 'not reachable' "$T/wifi.log" && ! grep -q 'setup network .* on' "$T/wifi.log" && pass "no wpa_supplicant: waits, no setup network" || { fail "no wpa"; cat "$T/wifi.log"; }
kill $WP; wait $WP 2>/dev/null || true
echo not_found > "$T/wpa/home"
echo wpa_state=SCANNING > "$T/wpa/status"
: > "$T/wifi.log"
echo "SETUP_PSK=" > "$T/nopsk.conf"
PCONF="$T/nopsk.conf" wstart
sleep 8
n=$(grep -c 'SETUP_PSK' "$T/wifi.log" || true)
[ "$n" -ge 1 ] && [ "$n" -le 3 ] && pass "no SETUP_PSK: no setup network, said $n time(s)" || { fail "no SETUP_PSK: $n lines"; cat "$T/wifi.log"; }
nets | grep -q 'mode=2' && fail "setup network without a password" || pass "(no setup network)"
kill $WP; wait $WP 2>/dev/null || true
# SETUP_NET=0 (user 2026-12-13): never a setup network, said once, an asked one refused
: > "$T/wifi.log"
printf 'SETUP_PSK=%s\nSETUP_NET=0\n' "$SPSK" > "$T/off.conf"
PCONF="$T/off.conf" wstart
sleep 8
n=$(grep -c 'switched off (SETUP_NET=0), the home' "$T/wifi.log" || true)
[ "$n" -eq 1 ] && pass "SETUP_NET=0: no setup network, said once" || { fail "SETUP_NET=0: said $n times"; cat "$T/wifi.log"; }
nets | grep -q 'mode=2' && fail "a setup network while switched off" || pass "(no setup network while switched off)"
echo 'setup 60' > "$T/run/lancap-wifi.cmd.tmp" && mv "$T/run/lancap-wifi.cmd.tmp" "$T/run/lancap-wifi.cmd"
sleep 3
grep -q 'no setup network: switched off (SETUP_NET=0)$' "$T/wifi.log" && ! nets | grep -q 'mode=2' && pass "SETUP_NET=0: an asked setup network is refused" || { fail "asked while off"; cat "$T/wifi.log"; }
kill $WP; wait $WP 2>/dev/null || true
echo 'SETUP_PSK="ab#cd"ef gh"' > "$T/hash.conf"
PCONF="$T/hash.conf" wstart
waitfor MODE setup 8
nets | grep -q 'psk="ab#cd"ef gh"' && pass "SETUP_PSK read verbatim (# \" and space)" || { fail "SETUP_PSK parsing"; nets; }
kill $WP; wait $WP 2>/dev/null || true
grep -E 'Use of uninitialized|line [0-9]+\.$|died' "$T/wifi.log" && fail "Perl warnings (lancap-wifi)" || pass "no Perl warnings (lancap-wifi)"

# ---- lancap-events: WIFI| lines ----
ip netns del $NS 2>/dev/null || true
ip netns add $NS; ip -n $NS link set lo up
ip -n $NS link add lan0 type dummy; ip -n $NS link set lan0 up
ip -n $NS link add wan0 type dummy; ip -n $NS link set wan0 up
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
WIFI_RUN=$T/run2
WIFI_FILE=$T/ev/wifi.conf
EOF
echo 'PANEL_KEY=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff' > "$T/panel.conf"
printf 'MODE=sta\nSSID=%s\nLAST=ok\nAT=1\n' "$(hex HomeNet)" > "$T/run2/lancap-wifi.state"
export LANCAP_CONF="$T/lancap.conf" LANCAP_PANEL_CONF="$T/panel.conf" LANCAP_LOCAL_CONF="$T/none.conf" LANCAP_CTL_SOCKET="$T/ctl.sock"
pad() {   # name, address, extra args...
	local n=$1 a=$2; shift 2
	ip netns exec $NS python3 "$HERE/tests/fake_pad.py" --connect 127.0.0.1 --bind "$a" "$@" >"$T/$n.log" 2>&1 &
	PIDS+=($!)
}
got() { grep -c "seq [0-9]*: $2\$" "$T/$1.log" || true; }
ip netns exec $NS ${EVENTS_CMD:-perl $SBIN/lancap-events} >>"$T/events.log" 2>&1 & EV=$!; PIDS+=($EV)
sleep 2

SS='Home Network 5G with a long name'   # 32 bytes: two SSID pieces
PW='a "pass" with spaces & symbols!'
S1=$(hex "$SS"); P1=$(hex "$PW")
echo "== 8./9. a profile in pieces; refused ones"
pad A 127.0.0.2 --send "WIFI|APPLY|7|8@1" --send "WIFI|BEGIN@1.2" --send "WIFI|SSID|${S1:0:48}@1.4" --send "WIFI|PSK|${P1:0:52}@1.6" \
	--send "WIFI|APPLY|32|${#PW}@1.8" \
	--send "WIFI|BEGIN@2" --send "WIFI|SSID|${S1:0:48}@2.2" --send "WIFI|SSID|${S1:48}@2.4" --send "WIFI|PSK|$(hex short12)@2.6" \
	--send "WIFI|APPLY|32|7@2.8" \
	--send "WIFI|BEGIN@3" --send "WIFI|SSID|${S1:0:48}@3.2" --send "WIFI|SSID|${S1:48}@3.4" --send "WIFI|PSK|${P1:0:48}@3.6" \
	--send "WIFI|PSK|${P1:48}@3.8" --send "WIFI|APPLY|32|${#PW}@4" \
	--send "WIFI|BEGIN@5" --send "WIFI|SSID|$(hex X)@5.2" --send "WIFI|PSK|$(hex other-pass-1)@5.4" --send "WIFI|APPLY|1|12@5.6" \
	--send "GET|wifi@6"
pad B 127.0.0.3 --send SUB@1
sleep 8
[ "$(got A 'WIFI|ERR|nobegin')" = 1 ] && pass "APPLY without BEGIN refused" || { fail "nobegin"; cat "$T/A.log"; }
[ "$(got A 'WIFI|ERR|length')" = 1 ] && pass "wrong length refused" || { fail "length"; cat "$T/A.log"; grep -i wifi "$T/events.log"; }
[ "$(got A 'WIFI|ERR|psk')" = 1 ] && pass "7-character password refused" || fail "psk"
[ "$(got A 'WIFI|OK')" = 1 ] && pass "a good profile: WIFI|OK" || fail "no WIFI|OK"
[ "$(got A 'WIFI|ERR|busy')" = 1 ] && pass "a second one within 10 s: busy" || fail "busy"
grep -q 'seq [0-9]*: ST|wifi' "$T/A.log" && pass "the link stayed up after refused lines" || fail "link dropped"
[ "$(cat "$T/run2/lancap-wifi.new" 2>/dev/null)" = "$(printf 'SSID=%s\nPSK=%s' "$S1" "$P1")" ] && pass "profile handed to lancap-wifi" || { fail "/run profile"; cat "$T/run2/lancap-wifi.new"; }
grep -qx apply "$T/run2/lancap-wifi.cmd" && pass "'apply' command written" || fail "no apply command"
[ "$(stat -c %a "$T/ev/wifi.conf" 2>/dev/null)" = 600 ] && grep -q "^SSID=$S1\$" "$T/ev/wifi.conf" && pass "WIFI_FILE saved, 0600" || fail "WIFI_FILE"
[ "$(stat -c %a "$T/run2/lancap-wifi.new")" = 600 ] && pass "/run profile 0600" || fail "/run profile mode $(stat -c %a "$T/run2/lancap-wifi.new")"
grep -qiE "$P1|pass\"|Home Network" "$T/events.log" && fail "profile in the log" || pass "profile not logged"

ip netns exec $NS ${CTL_CMD:-perl $SBIN/lancap-ctl} status 2>/dev/null | grep -q '^wifi: sta network; 1 profile(s) from pads, 4 refused' \
	&& pass "lancap-ctl status shows the Wi-Fi mode and counts" || { fail "status wifi line"; ip netns exec $NS ${CTL_CMD:-perl $SBIN/lancap-ctl} status | grep wifi; }

echo "== 10. mode lines"
for n in A B; do [ "$(got $n "WIFI|MODE|sta|$(hex HomeNet)")" = 1 ] && pass "pad $n got WIFI|MODE|sta on connect" || { fail "pad $n mode"; cat "$T/$n.log"; }; done
printf 'MODE=setup\nSSID=%s\nLAST=fail:wrong_key\nAT=2\n' "$S1" > "$T/run2/lancap-wifi.state"
sleep 3
for n in A B; do
	[ "$(got $n "WIFI|MODE|setup|${S1:0:46}")" = 1 ] && [ "$(got $n 'WIFI|LAST|fail|wrong_key')" = 1 ] \
		&& pass "pad $n got WIFI|MODE|setup (23 bytes) and WIFI|LAST|fail|wrong_key" || { fail "pad $n setup lines"; cat "$T/$n.log"; }
done
pad C 127.0.0.4
sleep 2
[ "$(got C 'WIFI|LAST|fail|wrong_key')" = 1 ] && pass "a pad that joins later gets the last failure" || fail "late pad"
printf 'MODE=try\nSSID=\nLAST=ok\nAT=3\n' > "$T/run2/lancap-wifi.state"
sleep 3
grep -q 'seq [0-9]*: WIFI|MODE|try' "$T/A.log" && fail "MODE=try sent" || pass "MODE=try not sent (no line while trying)"
grep -E 'Use of uninitialized|line [0-9]+\.$|died' "$T/events.log" && fail "Perl warnings (lancap-events)" || pass "no Perl warnings (lancap-events)"
kill -0 $EV && pass "lancap-events still running" || fail "lancap-events died"

[ $RC = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; echo "--- wifi.log"; cat "$T/wifi.log"; echo "--- events.log"; cat "$T/events.log"; }
exit $RC
