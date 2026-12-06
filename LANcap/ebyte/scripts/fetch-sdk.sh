#!/bin/bash -e
# Clone the pinned SDK commit (about 1.6 GB) into work/sdk and apply the LANcap overlay.
# Host: x86_64 Linux (the SDK's own dockerfile uses Ubuntu 22.04 "jammy").
HERE="$(cd "$(dirname "$0")/.." && pwd)"
source "$HERE/sdk.lock"
SDK="$HERE/work/sdk"

if [ ! -d "$SDK/.git" ]; then
	mkdir -p "$HERE/work"
	git clone --branch "$SDK_BRANCH" --single-branch "$SDK_URL" "$SDK"
fi
cd "$SDK"
git fetch origin "$SDK_BRANCH"
git checkout --detach "$SDK_COMMIT"
[ "$(git rev-parse HEAD)" = "$SDK_COMMIT" ] || { echo "SDK commit mismatch" >&2; exit 1; }

# Overlay: our board defconfig and kernel fragments (copied, the SDK tree stays otherwise untouched).
cp -v "$HERE/sdk-overlay/device/rockchip/.chips/rk3506/lancap_ebyte_rk3506g_sdmmc_defconfig" \
	device/rockchip/.chips/rk3506/
cp -v "$HERE/sdk-overlay/device/rockchip/.chips/rk3506/parameter-lancap-sdmmc.txt" device/rockchip/.chips/rk3506/
cp -v "$HERE/sdk-overlay/kernel-6.1/arch/arm/configs/"lancap*.config kernel-6.1/arch/arm/configs/
# Patches to SDK files (documented at the top of each patch). Re-running is safe: skip if already applied.
for p in "$HERE"/sdk-overlay/patches/*.patch; do
	if git apply --reverse --check "$p" 2>/dev/null; then
		echo "already applied: $(basename "$p")"
	else
		git apply -v "$p"
	fi
done
# Post-rootfs hooks that build out-of-tree Wi-Fi drivers against the SDK kernel (run after 91-modules).
# Remove hooks of ours that are no longer in the kit (e.g. the old 92-lancap-rtl8852bu.sh) before copying.
rm -f device/rockchip/common/post-hooks/9[0-9]-lancap-*.sh
cp -v "$HERE/sdk-overlay/device/rockchip/common/post-hooks/"9[0-9]-lancap-*.sh device/rockchip/common/post-hooks/
chmod 755 device/rockchip/common/post-hooks/9[0-9]-lancap-*.sh

# Out-of-tree driver sources, pinned (built by the hooks above, not by this script).
fetch_ext() { # name url commit
	local ext="$HERE/work/extmod/$1"
	if [ ! -d "$ext/.git" ]; then
		mkdir -p "$(dirname "$ext")"
		git clone "$2" "$ext"
	fi
	git -C "$ext" fetch origin
	git -C "$ext" checkout --detach "$3"
	[ "$(git -C "$ext" rev-parse HEAD)" = "$3" ] || { echo "$1 commit mismatch" >&2; exit 1; }
}
fetch_ext rtl8852au "$RTL8852AU_URL" "$RTL8852AU_COMMIT"
fetch_ext 88x2bu "$RTL88X2BU_URL" "$RTL88X2BU_COMMIT"
echo "SDK ready at $SDK (commit $SDK_COMMIT), rtl8852au at $RTL8852AU_COMMIT, 88x2bu at $RTL88X2BU_COMMIT"
