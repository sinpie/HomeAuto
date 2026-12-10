#!/bin/bash
# Build lancap-wifi (wifi/*.c, the C port of rootfs/overlay/usr/local/sbin/lancap-wifi, WIFI_SETUP.md):
#   scripts/build-wifi.sh          board (armhf, the SDK toolchain, static) -> work/wifi-build/lancap-wifi
#   scripts/build-wifi.sh host     this machine (netns tests)               -> work/wifi-build/lancap-wifi-host
#   scripts/build-wifi.sh asan     this machine, AddressSanitizer + UBSan   -> work/wifi-build/lancap-wifi-asan
# Tests: WIFI_CMD=work/wifi-build/lancap-wifi-host scripts/test-wifi-netns.sh; unit tests: wifi/tests/run.sh
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
OUT=$HERE/work/wifi-build
mkdir -p "$OUT"
SRC=("$HERE"/wifi/*.c)
FLAGS=(-std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror)
case "${1:-board}" in
host)
	gcc -O2 "${FLAGS[@]}" -o "$OUT/lancap-wifi-host" "${SRC[@]}"
	echo "$OUT/lancap-wifi-host"
	exit 0 ;;
asan)
	gcc -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined "${FLAGS[@]}" \
		-o "$OUT/lancap-wifi-asan" "${SRC[@]}"
	echo "$OUT/lancap-wifi-asan"
	exit 0 ;;
board) ;;
*) echo "usage: $0 [board|host|asan]" >&2; exit 2 ;;
esac
SDK=${SDK:-$HOME/lancap-ebyte/work/sdk}
TC=$(ls -d "$SDK"/prebuilts/gcc/linux-x86/arm/gcc-arm-10.3-*/bin 2>/dev/null | head -1)
[ -x "$TC/arm-none-linux-gnueabihf-gcc" ] || { echo "SDK toolchain not found under $SDK/prebuilts (set SDK=)" >&2; exit 1; }
"$TC/arm-none-linux-gnueabihf-gcc" -O2 "${FLAGS[@]}" -static -o "$OUT/lancap-wifi" "${SRC[@]}"
"$TC/arm-none-linux-gnueabihf-strip" "$OUT/lancap-wifi"
echo "$OUT/lancap-wifi"
