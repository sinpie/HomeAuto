#!/bin/bash
# Build lancap-events and lancap-ctl in C (events/, common/; the Perl programs in rootfs/ stay the reference):
#   scripts/build-events.sh          board (armhf, the SDK toolchain, static, stripped) -> work/events-build/lancap-events, lancap-ctl
#   scripts/build-events.sh host     this machine (netns tests)    -> work/events-build/lancap-events-host, lancap-ctl-host
#   scripts/build-events.sh asan     this machine with AddressSanitizer/UBSan -> work/events-build/lancap-events-asan
#   scripts/build-events.sh test     the unit tests (events/tests), built and run on this machine
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
OUT=$HERE/work/events-build
mkdir -p "$OUT"
SRC=("$HERE"/events/*.c "$HERE"/common/*.c)
EV=()
for f in "${SRC[@]}"; do [ "$(basename "$f")" = lancap-ctl.c ] || EV+=("$f"); done
# the EUC-KR table of the page text (events/euckr.c) is made here from Python's cp949 codec, never kept in the repository
mkdir -p "$OUT/gen"
python3 "$HERE/scripts/gen-euckr.py" "$OUT/gen/euckr_table.h"
CFLAGS=(-std=gnu11 -O2 -Wall -Wextra -Werror -Wno-format-truncation -D_GNU_SOURCE -D_TIME_BITS=64 -D_FILE_OFFSET_BITS=64 -I"$OUT/gen")
SBIN=/usr/local/sbin
case "${1:-board}" in
host)
	CFLAGS+=(-DLANCAP_SBIN="\"$HERE/rootfs/overlay/usr/local/sbin\"" -DLANCAP_TEST_HOOKS)
	gcc "${CFLAGS[@]}" -o "$OUT/lancap-events-host" "${EV[@]}"
	gcc "${CFLAGS[@]}" -o "$OUT/lancap-ctl-host" "$HERE/events/lancap-ctl.c"
	echo "$OUT/lancap-events-host"; echo "$OUT/lancap-ctl-host"
	;;
asan)
	CFLAGS+=(-DLANCAP_SBIN="\"$HERE/rootfs/overlay/usr/local/sbin\"" -DLANCAP_TEST_HOOKS -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined
		-fno-sanitize-recover=undefined)
	gcc "${CFLAGS[@]}" -o "$OUT/lancap-events-asan" "${EV[@]}"
	echo "$OUT/lancap-events-asan"
	;;
test)
	CFLAGS+=(-DLANCAP_SBIN="\"$SBIN\"" -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -I"$HERE/events")
	LIB=()
	for f in "${EV[@]}"; do [ "$(basename "$f")" = main.c ] || LIB+=("$f"); done
	gcc "${CFLAGS[@]}" -o "$OUT/events-unit" "$HERE"/events/tests/*.c "${LIB[@]}"
	"$HERE/events/tests/run.sh" "$OUT/events-unit"
	;;
board)
	SDK=${SDK:-$HOME/lancap-ebyte/work/sdk}
	TC=$(ls -d "$SDK"/prebuilts/gcc/linux-x86/arm/gcc-arm-10.3-*/bin 2>/dev/null | head -1)
	[ -x "$TC/arm-none-linux-gnueabihf-gcc" ] || { echo "SDK toolchain not found under $SDK/prebuilts (set SDK=)" >&2; exit 1; }
	CFLAGS+=(-DLANCAP_SBIN="\"$SBIN\"" -static)
	"$TC/arm-none-linux-gnueabihf-gcc" "${CFLAGS[@]}" -o "$OUT/lancap-events" "${EV[@]}"
	"$TC/arm-none-linux-gnueabihf-gcc" "${CFLAGS[@]}" -o "$OUT/lancap-ctl" "$HERE/events/lancap-ctl.c"
	"$TC/arm-none-linux-gnueabihf-strip" "$OUT/lancap-events" "$OUT/lancap-ctl"
	echo "$OUT/lancap-events"; echo "$OUT/lancap-ctl"
	;;
*) echo "usage: $0 [board|host|asan|test]" >&2; exit 2 ;;
esac
