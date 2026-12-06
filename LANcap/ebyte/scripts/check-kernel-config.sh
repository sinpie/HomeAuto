#!/bin/bash
# Check a built kernel .config (default work/sdk/kernel-6.1/.config, or /proc/config.gz on the board)
# for what LANcap and systemd need. Prints OK / MISSING per symbol; exit 1 if anything required is missing.
CFG="${1:-$(cd "$(dirname "$0")/.." && pwd)/work/sdk/kernel-6.1/.config}"
if [ "$CFG" = /proc/config.gz ]; then TEXT="$(zcat "$CFG")"; else TEXT="$(cat "$CFG")"; fi
fail=0
need() { # symbol, reason
	if echo "$TEXT" | grep -qE "^CONFIG_$1=(y|m)$"; then echo "OK       $1"
	else echo "MISSING  $1  ($2)"; fail=1; fi
}
info() { echo "INFO     $(echo "$TEXT" | grep -E "^(# )?CONFIG_$1[ =]" || echo "CONFIG_$1 not present")"; }

for s in DEVTMPFS CGROUPS INOTIFY_USER SIGNALFD TIMERFD EPOLL UNIX SYSFS PROC_FS FHANDLE; do need $s systemd; done
need PACKET "LANcap forwarding/capture"
need STMMAC_ETH "RK3506 GMAC"
need WATCHDOG "watchdog"
need USB "USB Wi-Fi"
need CFG80211 "Wi-Fi"
need MAC80211 "Wi-Fi"
need IKCONFIG_PROC "on-board config check"
info IPV6            # expected: not set
info MT7601U         # set only if the dongle is MT7601U
info BRIDGE
exit $fail
