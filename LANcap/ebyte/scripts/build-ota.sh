#!/bin/bash
# Build the OTA pieces for the board (armhf): lancap-ota (dynamic, uses the rootfs's libcrypto/libcrypt)
# and ota-init (static, the initramfs /init), plus the initramfs file list the kernel embeds.
#   scripts/build-ota.sh [ROOTFS_DIR]     (default work/rootfs)
# Output: work/ota-build/{lancap-ota,ota-init,list}. make-rootfs.sh installs lancap-ota; the kernel
# config (sdk-overlay/.../lancap.config) points CONFIG_INITRAMFS_SOURCE at work/ota-build/list, so
# run this BEFORE the kernel/firmware build.
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
ROOT=${1:-$HERE/work/rootfs}
OUT=$HERE/work/ota-build
# The SDK's own toolchain (has the armhf glibc headers and libc.a; the distro cross gcc here has no libc).
TC=$(ls -d "$HERE"/work/sdk/prebuilts/gcc/linux-x86/arm/gcc-arm-10.3-*/bin | head -1)
[ -x "$TC/arm-none-linux-gnueabihf-gcc" ] || { echo "SDK toolchain not found under work/sdk/prebuilts" >&2; exit 1; }
CC=$TC/arm-none-linux-gnueabihf-gcc
L=$ROOT/usr/lib/arm-linux-gnueabihf
for f in "$L/libcrypto.so.3" "$L/libcrypt.so.1"; do [ -e "$f" ] || { echo "missing $f (make-rootfs first)" >&2; exit 1; }; done
mkdir -p "$OUT"
$CC -O2 -Wall -Wl,--allow-shlib-undefined -o "$OUT/lancap-ota" "$HERE/ota/lancap-ota.c" "$L/libcrypto.so.3" "$L/libcrypt.so.1"
$CC -O2 -Wall -static -o "$OUT/ota-init" "$HERE/ota/ota-init.c"
"$TC/arm-none-linux-gnueabihf-strip" "$OUT/lancap-ota" "$OUT/ota-init"
cat > "$OUT/list" <<LIST
dir /dev 755 0 0
nod /dev/console 600 0 0 c 5 1
dir /proc 755 0 0
dir /sys 755 0 0
dir /ota 755 0 0
dir /newroot 755 0 0
file /init $OUT/ota-init 755 0 0
LIST
file "$OUT/lancap-ota" "$OUT/ota-init" | cut -c1-150
echo "OTA pieces built in $OUT"
