#!/bin/bash
# Build lancap-relay (relay/*.c, WALLPAD_PROXY.md):
#   scripts/build-relay.sh          board (armhf, the SDK toolchain, static) -> work/relay-build/lancap-relay
#   scripts/build-relay.sh host     this machine (netns tests)               -> work/relay-build/lancap-relay-host
#   scripts/build-relay.sh asan     this machine, AddressSanitizer + UBSan  -> work/relay-build/lancap-relay-asan
#   scripts/build-relay.sh unit     unit tests (relay/test_unit.c, ASan + UBSan), built and run -> lancap-relay-unit
# lancap_deploy.py copies work/relay-build/lancap-relay to the board as /usr/local/sbin/lancap-relay.
# RELAY_OUT=dir: build there instead of work/relay-build.
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
OUT=${RELAY_OUT:-$HERE/work/relay-build}
mkdir -p "$OUT"
R=$HERE/relay
# the modules (relay/*.h: their interfaces; state.h: the shared state; ringback.h: relay/make-ringback.sh)
SRC=()
for m in main state util ports broker learned flow tcp take elev ras script ep ep_msg tpl ring media ctl stats cctv; do
	SRC+=("$R/$m.c")
done
CFLAGS=(-Wall -Wextra -Werror -I"$R")
case "${1:-board}" in
host)
	gcc -O2 "${CFLAGS[@]}" -o "$OUT/lancap-relay-host" "${SRC[@]}"
	echo "$OUT/lancap-relay-host"
	exit 0 ;;
asan)
	gcc -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined "${CFLAGS[@]}" \
		-o "$OUT/lancap-relay-asan" "${SRC[@]}"
	echo "$OUT/lancap-relay-asan"
	exit 0 ;;
unit)
	gcc -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined "${CFLAGS[@]}" \
		-o "$OUT/lancap-relay-unit" "${SRC[@]:1}" "$R/test_unit.c"
	exec "$OUT/lancap-relay-unit" ;;
board) ;;
*) echo "usage: $0 [board|host|asan|unit]" >&2; exit 2 ;;
esac
SDK=${SDK:-$HOME/lancap-ebyte/work/sdk}
TC=$(ls -d "$SDK"/prebuilts/gcc/linux-x86/arm/gcc-arm-10.3-*/bin 2>/dev/null | head -1)
[ -x "$TC/arm-none-linux-gnueabihf-gcc" ] || { echo "SDK toolchain not found under $SDK/prebuilts (set SDK=)" >&2; exit 1; }
"$TC/arm-none-linux-gnueabihf-gcc" -O2 "${CFLAGS[@]}" -static -o "$OUT/lancap-relay" "${SRC[@]}"
"$TC/arm-none-linux-gnueabihf-strip" "$OUT/lancap-relay"
echo "$OUT/lancap-relay"
