#!/bin/bash
# Corner cases of lancap-wifi (WIFI_SETUP.md), and the C port against the Perl reference: the same scenario is run with
# WIFI_CMD (default: perl .../lancap-wifi) and REF_CMD (default: the Perl version), and what each one did is compared:
# the log lines, and every wpa_cli command that changes something (queries left out: their count depends on timing).
# Fake wpa_cli/iw/networkctl (tests/fake_wpa_cli.pl, wifi/tests/bin), LANCAP_WIFI_FAST=1. No network namespace needed;
# run it like the others: flock /tmp/lancap-netns.lock bash scripts/test-wifi-corner-netns.sh
#
# Shared scenario (each step waits for the state, so both versions see the same thing; nothing here is meant to differ):
#   1. no home network -> setup network;
#   2. one command batch "setup 0045 / sta / bogus / sta" while open: extended (as written: 0045), closed, the second
#      "sta" ignored (already trying), the bogus line ignored; then the try fails (fail:timeout) -> setup again;
#   3. one batch "apply / setup 5": the pad's profile is added and tried, and the setup network opens again at once;
#   4. "sta" -> the pad's profile joins -> sta;
#   5. the home network goes away -> setup network after SETUP_AFTER; "setup 30" keeps it open through 6 and 7
#      (without it the 4 s period sometimes ended during step 6: one more "home network" line and one more
#      enable_network at the stop, 14 lines / 73 commands instead of 13 / 72, in both versions alike);
#   6. an empty command file (left alone), a profile file with a bad PSK (removed, nothing else);
#   7. SIGTERM in setup mode: setup network removed, state file removed, "stopped".
# Fixed in the C version (checked for WIFI_CMD unless it is the Perl version; FIXED=1 runs them anyway, FIXED=0 never):
#   8. a profile wpa_supplicant refuses: the setup network stays, LAST=fail:refused, the SSID unchanged
#      (Perl: on to the home network with LAST=ok and the new SSID);
#   9. a line appended by a writer that opened the command file before the daemon took it is still handled
#      (Perl: lost).
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
SBIN="$HERE/rootfs/overlay/usr/local/sbin"
for t in perl; do command -v $t >/dev/null || { echo "missing: $t" >&2; exit 1; }; done
WIFI_CMD=${WIFI_CMD:-perl $SBIN/lancap-wifi}
REF_CMD=${REF_CMD:-perl $SBIN/lancap-wifi}
case "$WIFI_CMD" in perl*) FIXED=${FIXED:-0} ;; *) FIXED=${FIXED:-1} ;; esac
T="$(mktemp -d)"
RC=0
PIDS=()
fail() { echo "FAIL $*"; RC=1; }
pass() { echo "PASS $*"; }
cleanup() {
	for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
	wait 2>/dev/null || true
	rm -rf "$T"
}
trap cleanup EXIT
hex() { printf '%s' "$1" | od -An -tx1 | tr -d ' \n'; }

# launch NAME COMMAND: a fresh directory $D, the daemon $P; helpers below use $D and $N
launch() {
	N=$1 D="$T/$1"
	mkdir -p "$D/wpa" "$D/run"
	printf 'SETUP_AFTER=3\nSETUP_AP_SEC=4\nSTA_TRY=3\nWIFI_FILE=%s/wifi.conf\n' "$D" > "$D/wifi.conf.cfg"
	echo "SETUP_PSK=setup-test-pass1" > "$D/panel.conf"
	printf '0\tssid="ImageNet"\tpsk="imagepass1"\n' > "$D/wpa/nets"
	echo not_found > "$D/wpa/home"
	env PATH="$HERE/wifi/tests/bin:$PATH" FAKE_WPA="$D/wpa" FAKE_PERL="$HERE/tests/fake_wpa_cli.pl" \
		LANCAP_WIFI_FAST=1 LANCAP_CONF="$D/wifi.conf.cfg" LANCAP_LOCAL_CONF="$D/none" LANCAP_PANEL_CONF="$D/panel.conf" \
		LANCAP_WIFI_RUN="$D/run" LANCAP_WPA_CLI="$HERE/wifi/tests/bin/wpa_cli" $2 >>"$D/wifi.log" 2>&1 &
	P=$!
	PIDS+=($P)
}
st() { sed -n "s/^$1=//p" "$D/run/lancap-wifi.state" 2>/dev/null; }
waitfor() { local i; for ((i = 0; i < $3 * 10; i++)); do [ "$(st "$1")" = "$2" ] && return 0; sleep 0.1; done; echo "  ($N: no $1=$2 within $3 s)"; return 1; }
waitlog() { local i; for ((i = 0; i < $2 * 10; i++)); do grep -q -- "$1" "$D/wifi.log" && return 0; sleep 0.1; done; echo "  ($N: no '$1' within $2 s)"; return 1; }
cmds() { printf "$1" > "$D/run/c.tmp"; mv "$D/run/c.tmp" "$D/run/lancap-wifi.cmd"; }   # one batch, at once
stop() {
	kill -TERM $P
	wait $P 2>/dev/null || true
}

scenario() {   # name, command
	launch "$1" "$2"
	waitfor MODE setup 10 || fail "$N: 1. no setup network"
	cmds 'setup 0045\nsta\nbogus\nsta\n'
	waitlog 'home network (asked)' 5 || fail "$N: 2. batch"
	waitfor LAST fail:timeout 10 && waitfor MODE setup 5 || fail "$N: 2. try did not fail into setup"
	echo ok > "$D/wpa/home"
	printf 'SSID=%s\nPSK=%s\n' "$(hex PadNet)" "$(hex pad-pass-1)" > "$D/run/lancap-wifi.new"
	cmds 'apply\nsetup 5\n'
	waitlog "on (asked), for 5s" 5 || fail "$N: 3. apply + setup"
	waitfor MODE setup 5 || fail "$N: 3. not setup after apply + setup"
	[ "$(st SSID)" = "$(hex PadNet)" ] || fail "$N: 3. SSID in the state: $(st SSID)"
	cmds 'sta\n'
	waitfor MODE sta 10 || fail "$N: 4. not joined"
	echo not_found > "$D/wpa/home"
	echo 'wpa_state=SCANNING' > "$D/wpa/status"
	waitfor MODE setup 15 || fail "$N: 5. no setup network after the home network went away"
	cmds 'setup 30\n'
	waitlog 'open for 30s more' 5 || fail "$N: 5. not extended"
	: > "$D/run/lancap-wifi.cmd"   # empty: ignored, left as it is
	sleep 1.5
	[ -e "$D/run/lancap-wifi.cmd" ] || fail "$N: 6. empty command file taken"
	printf 'SSID=%s\nPSK=%s\n' "$(hex X)" "$(hex short)" > "$D/run/lancap-wifi.new"
	cmds 'apply\n'
	sleep 2
	[ -e "$D/run/lancap-wifi.new" ] && fail "$N: 6. bad profile file left" || true
	[ "$(st MODE)" = setup ] || fail "$N: 6. setup network closed before the stop"
	stop
	grep -q 'mode=2' "$D/wpa/nets" && fail "$N: 7. setup network left after SIGTERM" || true
	[ -e "$D/run/lancap-wifi.state" ] && fail "$N: 7. state file left" || true
	tail -1 "$D/wifi.log" | grep -qx 'lancap-wifi: stopped' || fail "$N: 7. last line: $(tail -1 "$D/wifi.log")"
	grep -vE '^(status|list_networks|get_network|scan_results|ping)( |$)' "$D/wpa/log" > "$D/changes" || true
}

fixed() {   # command
	launch fixed "$1"
	waitfor MODE setup 10 || fail "fixed: no setup network"
	cmds 'setup 60\n'
	waitlog 'on (asked)\|open for 60s more' 5 || true
	touch "$D/wpa/refuse_psk"
	echo ok > "$D/wpa/home"
	printf 'SSID=%s\nPSK=%s\n' "$(hex PadNet)" "$(hex pad-pass-1)" > "$D/run/lancap-wifi.new"
	cmds 'apply\n'
	waitlog 'pad profile not accepted' 5 || fail "8. no refusal"
	sleep 1.5
	[ "$(st MODE)" = setup ] && [ "$(st LAST)" = fail:refused ] && [ -z "$(st SSID)" ] \
		&& pass "8. refused profile: setup network stays, LAST=fail:refused, SSID unchanged" \
		|| fail "8. refused profile: $(tr '\n' ' ' < "$D/run/lancap-wifi.state")"
	rm -f "$D/wpa/refuse_psk"
	exec 9>>"$D/run/lancap-wifi.cmd"   # a writer that opened the file before the daemon takes it
	echo 'setup 40' >> "$D/run/lancap-wifi.cmd"
	waitlog 'open for 40s more' 5 || fail "9. batch not read"
	echo sta >&9
	exec 9>&-
	waitlog 'home network (asked)' 4 && pass "9. a line appended after the hand-off is handled" \
		|| fail "9. a late line was lost"
	stop
	grep -iE 'AddressSanitizer|runtime error|LeakSanitizer' "$D/wifi.log" && fail "fixed: sanitizer report" || true
}

echo "== reference: $REF_CMD"
scenario ref "$REF_CMD"
echo "== tested:    $WIFI_CMD"
scenario new "$WIFI_CMD"
if diff "$T/ref/wifi.log" "$T/new/wifi.log" > "$T/log.diff"; then
	pass "log lines identical ($(wc -l < "$T/new/wifi.log") lines)"
else
	fail "log lines differ:"; cat "$T/log.diff"
fi
if diff "$T/ref/changes" "$T/new/changes" > "$T/changes.diff"; then
	pass "wpa_cli changes identical ($(wc -l < "$T/new/changes") commands)"
else
	fail "wpa_cli changes differ:"; cat "$T/changes.diff"
fi
grep -q 'open for 0045s more' "$T/new/wifi.log" && pass "setup 0045: extended, the number as written" || fail "0045"
[ "$(grep -c 'home network (asked)' "$T/new/wifi.log")" = 2 ] && pass "second 'sta' in the batch ignored" || fail "sta count"
grep -q 'pad profile added (6-byte name)' "$T/new/wifi.log" && pass "apply + setup in one batch" || fail "apply"
grep -qE 'setup-test-pass1|pad-pass-1' "$T/new/wifi.log" && fail "a password in the log" || pass "no password in the log"
grep -iE 'AddressSanitizer|runtime error|LeakSanitizer' "$T/new/wifi.log" && fail "sanitizer report" || pass "no sanitizer report"
if [ "$FIXED" = 1 ]; then
	echo "== fixed in C: $WIFI_CMD"
	fixed "$WIFI_CMD"
fi
[ $RC = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; for n in ref new fixed; do [ -e "$T/$n/wifi.log" ] || continue; echo "--- $n wifi.log"; cat "$T/$n/wifi.log"; done; }
exit $RC
