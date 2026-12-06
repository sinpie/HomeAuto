#!/bin/bash -e
# LANcap: build the out-of-tree Realtek RTL8852AU USB Wi-Fi driver (Archer TX20U; the user's unit is 2357:013f
# after usb_modeswitch) against the SDK kernel, with the LANcap memory patch, and install it into the rootfs.
# Runs after 91-modules.sh (kernel modules already installed).
# Source: work/extmod/rtl8852au, pinned in sdk.lock and checked out by scripts/fetch-sdk.sh.

source "${RK_POST_HELPER:-$(dirname "$(realpath "$0")")/../post-hooks/post-helper}"
source "$RK_SCRIPTS_DIR/kernel-helper"

KIT="$(realpath "$RK_SDK_DIR/../..")"
SRC="$KIT/work/extmod/rtl8852au"
PATCH="$KIT/sdk-overlay/extmod/rtl8852au-lancap-memory.patch"
[ -f "$SRC/Makefile" ] || { echo "rtl8852au source missing at $SRC (run scripts/fetch-sdk.sh)" >&2; exit 1; }
[ -f "$PATCH" ] || { echo "LANcap memory patch missing: $PATCH" >&2; exit 1; }
KDIR="$RK_SDK_DIR/kernel"
KREL="$(cat "$KDIR/include/config/kernel.release")"
BLD="$RK_OUTDIR/lancap-rtl8852au"

message "LANcap: building rtl8852au for $KREL ..."
rm -rf "$BLD"; cp -a "$SRC" "$BLD"; rm -rf "$BLD/.git"
# Memory limits for the 97 MB board (see the patch header). Without it the driver does not work on the board.
patch -d "$BLD" -p1 --forward --batch < "$PATCH"
grep -q '^#define RTW_MAX_FW_SIZE 0x80000' "$BLD/phl/phl_def.h" || { echo "memory patch not applied" >&2; exit 1; }
# KSRC/KVER on the command line override the driver's host defaults (uname -r, /lib/modules/...).
make -C "$BLD" -j"$(nproc)" ARCH="$RK_KERNEL_ARCH" CROSS_COMPILE="$RK_KERNEL_TOOLCHAIN" \
	KSRC="$KDIR" KVER="$KREL" modules
"${RK_KERNEL_TOOLCHAIN}strip" --strip-unneeded "$BLD/8852au.ko"

install -D -m 644 "$BLD/8852au.ko" "$TARGET_DIR/lib/modules/$KREL/extra/8852au.ko"
depmod -b "$TARGET_DIR" "$KREL"
modinfo -b "$TARGET_DIR" -k "$KREL" 8852au | grep -E '^(filename|vermagic)'
