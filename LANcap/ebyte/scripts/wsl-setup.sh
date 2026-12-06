#!/bin/bash
# One-time setup of a WSL2 Ubuntu 22.04 distro as the minimal build host for the RK3506 SDK.
# Package list = the SDK's own rk3506-ubuntu.dockerfile (pinned commit, see sdk.lock),
# installed without recommended packages, plus what this kit's scripts use (curl, xz, sha256sum).
# Run once as root:  wsl -d Ubuntu-22.04 -u root bash /mnt/d/Project/HomeAuto/LANcap/ebyte/scripts/wsl-setup.sh <user>
set -euo pipefail
U="${1:-builder}"
[ "$(id -u)" = 0 ] || { echo "run as root" >&2; exit 1; }

# Build user (the SDK should not be built as root). Passwordless sudo, like the SDK's dockerfile.
if ! id "$U" >/dev/null 2>&1; then
	useradd -m -s /bin/bash -G sudo "$U"
	passwd -l "$U" >/dev/null   # no password login; use sudo
fi
echo "$U ALL=(ALL) NOPASSWD: ALL" > "/etc/sudoers.d/90-$U"
chmod 440 "/etc/sudoers.d/90-$U"

# WSL: default user, keep Windows PATH out of the build (spaces in it break some build scripts).
cat > /etc/wsl.conf <<EOF
[user]
default=$U
[interop]
appendWindowsPath=false
[boot]
systemd=true
EOF

export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get -y --no-install-recommends install \
	sudo tzdata ca-certificates curl xz-utils file cpio python3 \
	git ssh make gcc libssl-dev \
	liblz4-tool expect expect-dev g++ patchelf chrpath gawk texinfo \
	diffstat binfmt-support qemu-user-static live-build bison flex fakeroot \
	cmake unzip device-tree-compiler ncurses-dev libelf-dev bsdmainutils \
	libgucharmap-2-90-dev bzip2 expat gpgv2 cpp-aarch64-linux-gnu libgmp-dev \
	gcc-arm-linux-gnueabihf libmpc-dev bc python-is-python3 python2 rsync \
	p7zip-full
# Kit tests without the board (scripts/test-bridge-netns.sh)
apt-get -y --no-install-recommends install iproute2 tcpdump ethtool iputils-ping
apt-get clean
echo "WSL build host ready (user $U). Restart the distro: wsl --terminate Ubuntu-22.04"
