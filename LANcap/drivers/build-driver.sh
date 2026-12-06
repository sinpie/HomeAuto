#!/bin/bash
# Cross-build a USB Wi-Fi driver module for any kernel tree, without a vendor SDK.
#
#   ./build-driver.sh <rtl8852au|88x2bu> --ksrc DIR [--arch arm] [--cross arm-linux-gnueabihf-] [--kver X.Y.Z] [--out DIR]
#
# --ksrc   configured kernel tree that the target board runs (needs include/config/kernel.release,
#          i.e. the kernel was built there, or `make modules_prepare` was run with the board's .config)
# --arch   ARCH of the kernel (arm, arm64, riscv, x86_64 ...; default: arm)
# --cross  CROSS_COMPILE prefix (default: empty = native build)
# --kver   kernel release string; default: read from KSRC/include/config/kernel.release
# --out    where the .ko goes (default: ./out)
# The kernel must match the board's running kernel (vermagic), same config and same compiler family.
# rtl8852au gets patches/rtl8852au-lowmem.patch (needed on boards with < ~256 MB RAM; harmless otherwise but
# smaller rings lower peak throughput). 88x2bu is built unmodified.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
NAME="${1:-}"; shift || true
ARCH=arm; CROSS=""; KSRC=""; KVER=""; OUT="$HERE/out"
while [ $# -gt 0 ]; do case "$1" in
  --ksrc) KSRC="$2"; shift 2;; --arch) ARCH="$2"; shift 2;; --cross) CROSS="$2"; shift 2;;
  --kver) KVER="$2"; shift 2;; --out) OUT="$2"; shift 2;; *) echo "unknown option $1" >&2; exit 2;; esac; done
case "$NAME" in rtl8852au|88x2bu) ;; *) sed -n '2,15p' "$0"; exit 2;; esac
[ -n "$KSRC" ] && [ -d "$KSRC" ] || { echo "--ksrc DIR is required" >&2; exit 2; }
[ -n "$KVER" ] || KVER="$(cat "$KSRC/include/config/kernel.release")"

read -r _ URL COMMIT < <(grep -E "^$NAME[[:space:]]" "$HERE/sources.lock")
SRC="$HERE/work/$NAME"
if [ ! -f "$SRC/Makefile" ]; then
  mkdir -p "$HERE/work"; git clone "$URL" "$SRC"
fi
git -C "$SRC" checkout -q "$COMMIT"
git -C "$SRC" reset -q --hard "$COMMIT"; git -C "$SRC" clean -qfdx
if [ "$NAME" = rtl8852au ]; then
  patch -d "$SRC" -p1 --forward --batch < "$HERE/patches/rtl8852au-lowmem.patch"
  grep -q '^#define RTW_MAX_FW_SIZE 0x80000' "$SRC/phl/phl_def.h" || { echo "low-memory patch not applied" >&2; exit 1; }
fi
make -C "$SRC" -j"$(nproc)" ARCH="$ARCH" CROSS_COMPILE="$CROSS" KSRC="$KSRC" KVER="$KVER" modules
mkdir -p "$OUT"; cp "$SRC/$NAME.ko" "$OUT/"
"${CROSS}strip" --strip-unneeded "$OUT/$NAME.ko"
[ "$NAME" = 88x2bu ] && cp "$SRC/88x2bu.conf" "$OUT/"
echo "built: $OUT/$NAME.ko (kernel $KVER)"; ls -l "$OUT"
echo "install: /lib/modules/$KVER/extra/$NAME.ko, run depmod; see README.md section 'Other CPU projects'"
