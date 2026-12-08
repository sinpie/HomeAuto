#!/bin/bash
# Build lancap-relay (relay/lancap-relay.c, WALLPAD_PROXY.md):
#   scripts/build-relay.sh          board (armhf, the SDK toolchain, static) -> work/relay-build/lancap-relay
#   scripts/build-relay.sh host     this machine (netns tests)               -> work/relay-build/lancap-relay-host
# lancap_deploy.py copies work/relay-build/lancap-relay to the board as /usr/local/sbin/lancap-relay.
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
OUT=$HERE/work/relay-build
mkdir -p "$OUT"
SRC=$HERE/relay/lancap-relay.c
if [ "${1:-board}" = host ]; then
	gcc -O2 -Wall -Wextra -Werror -o "$OUT/lancap-relay-host" "$SRC"
	echo "$OUT/lancap-relay-host"
	exit 0
fi
SDK=${SDK:-$HOME/lancap-ebyte/work/sdk}
TC=$(ls -d "$SDK"/prebuilts/gcc/linux-x86/arm/gcc-arm-10.3-*/bin 2>/dev/null | head -1)
[ -x "$TC/arm-none-linux-gnueabihf-gcc" ] || { echo "SDK toolchain not found under $SDK/prebuilts (set SDK=)" >&2; exit 1; }
"$TC/arm-none-linux-gnueabihf-gcc" -O2 -Wall -Wextra -Werror -static -o "$OUT/lancap-relay" "$SRC"
"$TC/arm-none-linux-gnueabihf-strip" "$OUT/lancap-relay"
echo "$OUT/lancap-relay"
