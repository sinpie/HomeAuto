#!/bin/bash
# Unit tests of the C lancap-events: run by scripts/build-events.sh test (which builds the binary given here).
# Reference data comes from the real tools at test time: tcpdump -dd for the packet filters, the Perl daemon's own
# tpl_fill for the template cases. Needs tcpdump and perl.
set -euo pipefail
BIN=$1
HERE=$(cd "$(dirname "$0")" && pwd)
SBIN=$HERE/../../rootfs/overlay/usr/local/sbin
D=$(mktemp -d)
trap 'rm -rf "$D"' EXIT
# an empty pcap file (Ethernet, snaplen 262144): tcpdump -dd compiles for its link type without a capture device
printf '\xd4\xc3\xb2\xa1\x02\x00\x04\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x04\x00\x01\x00\x00\x00' >"$D/empty.pcap"
"$BIN" filters | while IFS='|' read -r name expr; do
	tcpdump -dd -r "$D/empty.pcap" "$expr" >"$D/f.$name" 2>/dev/null || { echo "tcpdump could not compile $name: $expr" >&2; exit 1; }
done
perl "$HERE/gen_tpl.pl" "$SBIN/lancap-events" >"$D/tpl.txt"
"$BIN" run "$D"
