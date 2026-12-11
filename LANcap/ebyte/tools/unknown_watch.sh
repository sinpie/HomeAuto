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
# memory (97 MB, no swap) against the budget of STATUS.md "메모리 예산": each part's MB now / its budget, OVER past it,
# LOW when less than 25 MB is available
a=$(awk '/MemAvailable/ {print int($2/1024)}' /proc/meminfo)
m=""
for sb in events:8 relay:4 wifi:4 watch:6 elev-watch:4 ssh:22; do
	s=${sb%%:*}; b=${sb##*:}
	case $s in ssh) d=/sys/fs/cgroup/system.slice/ssh.service ;; *) d=/sys/fs/cgroup/system.slice/lancap-$s.service ;; esac
	c=$(cat $d/memory.current 2>/dev/null) || continue
	c=$((c / 1024 / 1024))
	m="$m $s=$c/$b$([ $c -gt $b ] && echo ' OVER')"
done
t=$(df -m /run /tmp /var/log /var/tmp /dev/shm 2>/dev/null | awk 'NR > 1 {printf " %s=%s/%s", $6, $3, $2}')
echo "mem: $a MB available$([ "$a" -lt 25 ] && echo ' LOW'); MB now/budget:$m; RAM files now/limit:$t"
