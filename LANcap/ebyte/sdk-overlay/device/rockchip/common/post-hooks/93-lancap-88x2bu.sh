#!/bin/bash -e
# LANcap: build the out-of-tree Realtek RTL8812BU/RTL8822BU USB Wi-Fi driver (Archer T3U Plus, 2357:0138)
# against the SDK kernel and install it into the rootfs. Runs after 91-modules.sh and 92-lancap-rtl8852au.sh.
# Source: work/extmod/88x2bu, pinned in sdk.lock and checked out by scripts/fetch-sdk.sh.

source "${RK_POST_HELPER:-$(dirname "$(realpath "$0")")/../post-hooks/post-helper}"
source "$RK_SCRIPTS_DIR/kernel-helper"

KIT="$(realpath "$RK_SDK_DIR/../..")"
SRC="$KIT/work/extmod/88x2bu"
[ -f "$SRC/Makefile" ] || { echo "88x2bu source missing at $SRC (run scripts/fetch-sdk.sh)" >&2; exit 1; }
KDIR="$RK_SDK_DIR/kernel"
KREL="$(cat "$KDIR/include/config/kernel.release")"
BLD="$RK_OUTDIR/lancap-88x2bu"

message "LANcap: building 88x2bu for $KREL ..."
rm -rf "$BLD"; cp -a "$SRC" "$BLD"; rm -rf "$BLD/.git"
make -C "$BLD" -j"$(nproc)" ARCH="$RK_KERNEL_ARCH" CROSS_COMPILE="$RK_KERNEL_TOOLCHAIN" \
	KSRC="$KDIR" KVER="$KREL" modules
"${RK_KERNEL_TOOLCHAIN}strip" --strip-unneeded "$BLD/88x2bu.ko"

install -D -m 644 "$BLD/88x2bu.ko" "$TARGET_DIR/lib/modules/$KREL/extra/88x2bu.ko"
# Driver's own modprobe options: rtw_switch_usb_mode=0 (stay in USB 2 mode; the board port is USB 2 anyway),
# rtw_led_ctrl=1, and blacklist rtw88_8822bu (not in this kernel; harmless).
install -D -m 644 "$SRC/88x2bu.conf" "$TARGET_DIR/etc/modprobe.d/88x2bu.conf"
depmod -b "$TARGET_DIR" "$KREL"
modinfo -b "$TARGET_DIR" -k "$KREL" 88x2bu | grep -E '^(filename|vermagic)'
