#!/bin/sh
# On the board: what lancap-events met that it does not know, over the last N minutes (default 60). Read only.
#   ssh root@<board> sh -s 60 < tools/unknown_watch.sh
# Counts each kind and shows the newest line of each (station numbers, plates and addresses stay on the board's log:
# the lines here show headers and hex only, IPv4 addresses masked).
M=${1:-60}
journalctl -u lancap-events --since "-${M}min" --no-pager -o cat 2>/dev/null | grep -E \
 'NEW packet kind|bell candidate|unknown (request|payload|elevator|command|WIFI)|with unknown floor|not seen before|not handled|payload type [0-9]+ .*not used|annex' \
 | sed -E 's/([0-9]{1,3}\.){3}[0-9]{1,3}/<ip>/g; s/(car: )[^ ]+/\1<car>/' > /tmp/unknown_watch.$$
if [ ! -s /tmp/unknown_watch.$$ ]; then
	echo "unknown: none in the last $M min"
else
	echo "unknown: $(wc -l < /tmp/unknown_watch.$$) line(s) in the last $M min"
	sed -E 's/[0-9a-f]{16,}/<hex>/; s/: .*//' /tmp/unknown_watch.$$ | sort | uniq -c | sort -rn | head -20
	echo "-- newest of each:"
	awk '{k=$0; sub(/: .*/, "", k); last[k]=$0} END {for (k in last) print last[k]}' /tmp/unknown_watch.$$ | cut -c1-200 | head -20
fi
rm -f /tmp/unknown_watch.$$
echo "first kinds since start: $(journalctl -u lancap-events -b --no-pager -o cat 2>/dev/null | grep -c 'first packet kind')"
# memory (97 MB, no swap): what is available, each LANcap service's share, the RAM file systems; LOW below 25 MB
a=$(awk '/MemAvailable/ {print int($2/1024)}' /proc/meminfo)
m=""
for s in lancap-events lancap-relay lancap-wifi lancap-watch lancap-elev-watch; do
	c=$(cat /sys/fs/cgroup/system.slice/$s.service/memory.current 2>/dev/null)
	[ -n "$c" ] && m="$m ${s#lancap-}=$((c / 1024 / 1024))M"
done
t=$(df -m /tmp /run /var/log /dev/shm 2>/dev/null | awk 'NR > 1 {printf " %s=%sM", $6, $3}')
echo "mem: $a MB available$([ "$a" -lt 25 ] && echo ' LOW'); services:$m; ram files:$t"
