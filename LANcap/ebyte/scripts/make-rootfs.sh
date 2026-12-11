#!/bin/bash
# Build the minimal LANcap root filesystem from OFFICIAL Ubuntu Base 24.04 armhf and place it where the
# SDK's mk-ubuntu.sh expects it (work/sdk/ubuntu/ubuntu_24.04.3.tar.gz -- the SDK hard-codes that name;
# the content is the Ubuntu Base version pinned in sdk.lock).
#
# Host: x86_64 Linux with sudo, qemu-user-static and binfmt-support (both are in the SDK's dockerfile list).
# Run: sudo scripts/make-rootfs.sh        (asks for the board's root password at the end)
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
source "$HERE/sdk.lock"
[ -r "$HERE/local.env" ] || { echo "Copy local.env.example to local.env and fill it in" >&2; exit 1; }
source "$HERE/local.env"
[ "$(id -u)" = 0 ] || { echo "Run with sudo (chroot and root-owned files)" >&2; exit 1; }
QEMU="$(command -v qemu-arm-static || true)"
[ -n "$QEMU" ] || { echo "qemu-arm-static not found (apt install qemu-user-static binfmt-support)" >&2; exit 1; }

# Root password FIRST, read straight from the terminal (/dev/tty) with echo off. It used to be asked by
# "passwd" at the end, behind the caller's output filter: the prompt showed late and keys typed early were
# echoed on screen (seen twice, 2026-12-05/06). ASCII only: a Korean IME state produced a wrong password.
ROOT_PW=
if [ "${LANCAP_TEST_NO_PASSWD:-0}" != 1 ]; then
	for try in 1 2 3; do
		# Prompts go to /dev/tty too ("read -p" writes to stderr, which the caller may filter).
		printf 'Board root password (ASCII, typing is hidden): ' >/dev/tty
		IFS= read -rs p1 </dev/tty; echo >/dev/tty
		printf 'Again: ' >/dev/tty
		IFS= read -rs p2 </dev/tty; echo >/dev/tty
		if [ -z "$p1" ] || [ "$p1" != "$p2" ]; then
			echo "Empty or not the same. Try again." >/dev/tty
		elif [ -n "$(printf '%s' "$p1" | LC_ALL=C tr -d ' -~')" ]; then
			echo "Non-ASCII characters (Korean input mode?). Switch to English and try again." >/dev/tty
		else
			ROOT_PW=$p1; break
		fi
		[ "$try" = 3 ] && { echo "root password not set: stopping (no rootfs written)" >&2; exit 1; }
	done
	unset p1 p2
	echo "Password accepted; building the rootfs (no more input needed)." >/dev/tty
fi

SDK="$HERE/work/sdk"
[ -d "$SDK/ubuntu" ] || mkdir -p "$SDK/ubuntu"
OUT="$SDK/ubuntu/ubuntu_24.04.3.tar.gz"
# Remove the previous output first: if this run fails, the SDK must not silently build from an old rootfs.
rm -f "$OUT"

DL="$HERE/work/dl"; ROOT="$HERE/work/rootfs"
mkdir -p "$DL"
TARBALL="$DL/$(basename "$UBUNTU_BASE_URL")"
[ -r "$TARBALL" ] || curl -fL -o "$TARBALL" "$UBUNTU_BASE_URL"
echo "$UBUNTU_BASE_SHA256  $TARBALL" | sha256sum -c -

cleanup() {
	for m in dev/pts dev proc sys; do mountpoint -q "$ROOT/$m" && umount "$ROOT/$m" || true; done
}
trap cleanup EXIT

rm -rf "$ROOT"; mkdir -p "$ROOT"
tar -xpf "$TARBALL" -C "$ROOT" --numeric-owner

# Keep the image small: no docs/man/locales, no recommended packages (dpkg path-exclude, apt options).
cat > "$ROOT/etc/dpkg/dpkg.cfg.d/01-lancap-nodoc" <<'EOF'
path-exclude=/usr/share/doc/*
path-include=/usr/share/doc/*/copyright
path-exclude=/usr/share/man/*
path-exclude=/usr/share/info/*
path-exclude=/usr/share/locale/*
EOF
cat > "$ROOT/etc/apt/apt.conf.d/99-lancap" <<'EOF'
APT::Install-Recommends "false";
APT::Install-Suggests "false";
EOF

# Temporary chroot plumbing (removed below)
cp "$QEMU" "$ROOT/usr/bin/"
printf '#!/bin/sh\nexit 101\n' > "$ROOT/usr/sbin/policy-rc.d"; chmod 755 "$ROOT/usr/sbin/policy-rc.d"
rm -f "$ROOT/etc/resolv.conf"; cp -L /etc/resolv.conf "$ROOT/etc/resolv.conf"
mount -t proc proc "$ROOT/proc"; mount -t sysfs sys "$ROOT/sys"
mount --bind /dev "$ROOT/dev"; mount --bind /dev/pts "$ROOT/dev/pts"

PKGS="$(grep -v '^\s*#' "$HERE/rootfs/packages.txt" | xargs)"
[ "${WITH_SSH:-1}" = 1 ] && PKGS="$PKGS openssh-server"
chroot "$ROOT" /usr/bin/env DEBIAN_FRONTEND=noninteractive apt-get update
chroot "$ROOT" /usr/bin/env DEBIAN_FRONTEND=noninteractive apt-get install -y $PKGS

# Wi-Fi dongle firmware: only the one file the MT7601U driver loads (not the whole linux-firmware package).
FW="$DL/mt7601u.bin"
[ -r "$FW" ] || curl -fL -o "$FW" "$FW_MT7601U_URL"
echo "$FW_MT7601U_SHA256  $FW" | sha256sum -c -
install -D -m 644 "$FW" "$ROOT/lib/firmware/mediatek/mt7601u.bin"
ln -sf mediatek/mt7601u.bin "$ROOT/lib/firmware/mt7601u.bin"
# Other mt76 USB dongles (kernel fragment lancap.config): only the files their drivers load, hash-checked.
LF=https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain
echo "$FW_MT76_FILES" | while read -r path sum; do
	[ -n "$path" ] || continue
	f="$DL/fw-$FW_LINUX_FIRMWARE_ID-$(basename "$path")"
	[ -r "$f" ] || curl -fL -o "$f" "$LF/$path?id=$FW_LINUX_FIRMWARE_ID"
	echo "$sum  $f" | sha256sum -c -
	install -D -m 644 "$f" "$ROOT/lib/firmware/$path"
done
# mt76x2u asks for the top-level names (linux-firmware WHENCE links them the same way).
ln -sf mediatek/mt7662.bin "$ROOT/lib/firmware/mt7662.bin"
ln -sf mediatek/mt7662_rom_patch.bin "$ROOT/lib/firmware/mt7662_rom_patch.bin"

# Network: wired ports unmanaged, Wi-Fi via wpa_supplicant@wlan0 + networkd DHCP
cp -rv "$HERE/rootfs/overlay/." "$ROOT/"
# Copies from a Windows drive (NTFS via WSL) arrive with every bit set: give overlay files fixed modes.
(cd "$HERE/rootfs/overlay" && find . -type d) | while read -r d; do chmod 755 "$ROOT/$d"; done
(cd "$HERE/rootfs/overlay" && find . -type f) | while read -r f; do chmod 644 "$ROOT/$f"; done
# The C programs (built, not in git: scripts/build-relay.sh, build-events.sh, build-wifi.sh; the same list as
# ota/lancap_deploy.py). The Perl files lancap-events/-ctl/-wifi hand over to the "-c" files when they are there.
for b in relay-build/lancap-relay:lancap-relay events-build/lancap-events:lancap-events-c \
	events-build/lancap-ctl:lancap-ctl-c wifi-build/lancap-wifi:lancap-wifi-c; do
	if [ -f "$HERE/work/${b%%:*}" ]; then
		install -m 755 "$HERE/work/${b%%:*}" "$ROOT/usr/local/sbin/${b##*:}"
	else
		echo "note: work/${b%%:*} not built: /usr/local/sbin/${b##*:} is not in this image"
	fi
done
# Nothing is written to the SD card / NAND while running (user requirement 2026-12-05): / stays read-only,
# everything that must change at run time lives in RAM. The Ubuntu Base fstab has no "/" line (the SDK only
# fixes up an existing one), so add it explicitly. To update software: mount -o remount,rw /  ... then reboot.
grep -qE '^[^#[:space:]]+[[:space:]]+/[[:space:]]' "$ROOT/etc/fstab" || cat >> "$ROOT/etc/fstab" <<'EOF'
/dev/mmcblk0p3	/	ext4	ro,noatime	0 1
tmpfs	/tmp	tmpfs	nosuid,nodev,size=16m	0 0
tmpfs	/var/tmp	tmpfs	nosuid,nodev,size=4m	0 0
tmpfs	/var/log	tmpfs	nosuid,nodev,mode=0755,size=8m	0 0
tmpfs	/var/lib/systemd/timesync	tmpfs	nosuid,nodev,mode=0755,size=1m	0 0
EOF
install -d -m 755 "$ROOT/etc/wpa_supplicant"
umask 077
# Control socket in /run (tmpfs) so "wpa_cli -i wlan0 status" works for diagnosis; nothing is written.
{
	echo 'ctrl_interface=/run/wpa_supplicant'
	chroot "$ROOT" wpa_passphrase "$WIFI_SSID" "$WIFI_PSK" | grep -v '^\s*#psk='
} > "$ROOT/etc/wpa_supplicant/wpa_supplicant-wlan0.conf"
umask 022
# wpa_supplicant@wlan0 is NOT enabled at boot: without a dongle, boot waited 90 s for wlan0 (seen on the
# board). The udev rule 80-lancap-wlan.rules starts it when the dongle appears (at boot or plugged in later).
chroot "$ROOT" systemctl enable systemd-networkd.service
chroot "$ROOT" systemctl mask systemd-networkd-wait-online.service

# LANcap stage 1: transparent bridge (always). Packet capture = lancap-stream, run from the PC over SSH.
chmod 755 "$ROOT/usr/local/sbin/lancap-bridge" "$ROOT/usr/local/sbin/lancap-stream"
chroot "$ROOT" systemctl enable lancap-bridge.service
install -d -m 755 "$ROOT/var/lib/systemd/timesync"   # tmpfs mount point (fstab above)

# Minimal running system (board has 97 MB RAM, no display): keep bridge, Wi-Fi, SSH, time sync and the
# serial console. Seen running/enabled on the first board boot and not needed:
#  - getty on tty1..6 (getty-static starts tty2-6 when there is no D-Bus): no display; ttyFIQ0 console stays.
#  - D-Bus wpa_supplicant.service (we use wpa_supplicant@wlan0).
#  - unattended apt runs and maintenance timers: an inline device must not change itself; update by hand.
#  - fstrim/e2scrub: maintenance writes on a read-only root.
#  - systemd-rfkill: saves the radio switch state under /var/lib (read-only root; failed on the board).
#  - ldconfig.service: /etc/ld.so.cache is made at build time. On the first boot the SDK resize helper remounts
#    the root rw for a moment, ldconfig started then and failed when the root was ro again (seen on the board).
#    Updates by hand (remount rw + apt) run ldconfig through apt's own triggers.
#  - systemd-backlight@: the DTS has a display backlight (no display here); saving its brightness under
#    /var/lib failed on the read-only root (status 238/STATE_DIRECTORY, seen on the board).
# Masked, not disabled: an earlier "list-unit-files | grep -q" check silently skipped all of these
# (grep -q exits early, systemctl gets SIGPIPE, pipefail makes the test false) and they ran on the board.
# Masking a unit that does not exist is fine.
chroot "$ROOT" systemctl mask getty-static.service getty@tty1.service \
	wpa_supplicant.service apt-daily.timer apt-daily.service apt-daily-upgrade.timer apt-daily-upgrade.service \
	dpkg-db-backup.timer dpkg-db-backup.service motd-news.timer motd-news.service \
	e2scrub_all.timer e2scrub_all.service e2scrub_reap.service fstrim.timer fstrim.service \
	systemd-rfkill.service systemd-rfkill.socket ldconfig.service systemd-backlight@.service

# OTA (OTA.md): lancap-ota (stage an update), the format service for the ota partition, and the image version
# (unix time at build; an OTA package must carry a larger number, also saved in work/ota-version).
"$HERE/scripts/build-ota.sh" "$ROOT"
install -m 755 "$HERE/work/ota-build/lancap-ota" "$ROOT/usr/local/sbin/lancap-ota"
install -m 755 "$HERE/rootfs/overlay/usr/local/sbin/lancap-config" "$ROOT/usr/local/sbin/lancap-config"
install -d -m 700 "$ROOT/var/lib/lancap"   # mount point of the config partition (OTA.md)
chroot "$ROOT" systemctl enable lancap-config.service
# Read-only monitors (all packets + plates, elevator bytes): started at boot while WATCH=1 in lancap.conf (lancap-watch-run)
for f in lancap-watch lancap-elev-watch lancap-watch-run; do install -m 755 "$HERE/rootfs/overlay/usr/local/sbin/$f" "$ROOT/usr/local/sbin/$f"; done
chroot "$ROOT" systemctl enable lancap-watch.service lancap-elev-watch.service
OTA_VERSION=$(date +%s)
printf '%s
' "$OTA_VERSION" > "$ROOT/etc/lancap/ota-version"
printf '%s
' "$OTA_VERSION" > "$HERE/work/ota-version"

# HomePanel event link (lancap-events.service): only when local.env has PANEL_KEY (64 hex chars).
# /etc/lancap/panel.conf holds the key: root only, never committed (local.env is git-ignored).
if [ -n "${PANEL_KEY:-}" ]; then
	[[ "$PANEL_KEY" =~ ^[0-9a-fA-F]{64}$ ]] || { echo "PANEL_KEY must be 64 hex characters (32 bytes)" >&2; exit 1; }
	[ "$PANEL_KEY" != "$(printf '0%.0s' $(seq 64))" ] || { echo "PANEL_KEY is still the example value" >&2; exit 1; }
	(umask 077; printf 'PANEL_PORT=%s\nPANEL_KEY=%s\n' "${PANEL_PORT:-8891}" "$PANEL_KEY" > "$ROOT/etc/lancap/panel.conf")
	# Wi-Fi setup network (WIFI_SETUP.md): its password, private like the key; without it lancap-wifi opens nothing
	if [ -n "${SETUP_PSK:-}" ]; then
		[[ "$SETUP_PSK" =~ ^[!-~]{16,63}$ ]] || { echo "SETUP_PSK must be 16-63 printable characters without spaces (a short one can be guessed from a captured handshake)" >&2; exit 1; }
		(umask 077; printf 'SETUP_PSK=%s\n' "$SETUP_PSK" >> "$ROOT/etc/lancap/panel.conf")
	fi
	chmod 755 "$ROOT/usr/local/sbin/lancap-events" "$ROOT/usr/local/sbin/lancap-ctl" "$ROOT/usr/local/sbin/lancap-wifi"
	chroot "$ROOT" systemctl enable lancap-events.service lancap-wifi.service
	echo "lancap-events enabled (tcp ${PANEL_PORT:-8891}, key from local.env)"
else
	echo "PANEL_KEY not set in local.env: lancap-events not enabled"
fi

# SSH (Wi-Fi only: the wired side has no address). Key login for root; password login stays off (Ubuntu default).
if [ "${WITH_SSH:-1}" = 1 ]; then
	[ -n "${SSH_AUTHORIZED_KEYS:-}" ] && [ -r "$SSH_AUTHORIZED_KEYS" ] ||
		{ echo "WITH_SSH=1 needs SSH_AUTHORIZED_KEYS=<public key file> in local.env" >&2; exit 1; }
	install -d -m 700 "$ROOT/root/.ssh"
	install -m 600 "$SSH_AUTHORIZED_KEYS" "$ROOT/root/.ssh/authorized_keys"
fi

if [ "${LANCAP_TEST_NO_PASSWD:-0}" = 1 ]; then
	# Test builds only (no prompt): root password login stays locked. Do not flash such an image.
	chroot "$ROOT" passwd -l root
	echo "TEST BUILD: root password locked" > "$ROOT/etc/lancap/TEST-BUILD"
else
	# chpasswd reads "user:password" on stdin (bash builtin printf: the password is never on a command line).
	printf 'root:%s\n' "$ROOT_PW" | chroot "$ROOT" chpasswd
	unset ROOT_PW
	chroot "$ROOT" passwd -S root | grep '^root P ' >/dev/null || { echo "root password not set: stopping" >&2; exit 1; }
	echo "root password set"
fi

chroot "$ROOT" dpkg-query -W -f='${Package} ${Version}\n' > "$HERE/work/rootfs-packages.txt"

# Remove chroot plumbing and caches
chroot "$ROOT" apt-get clean
rm -rf "$ROOT/var/lib/apt/lists/"* "$ROOT/usr/bin/$(basename "$QEMU")" "$ROOT/usr/sbin/policy-rc.d"
: > "$ROOT/etc/resolv.conf"
cleanup; trap - EXIT

tar -C "$ROOT" --numeric-owner -czpf "$OUT.tmp" .
mv "$OUT.tmp" "$OUT"
du -sh "$ROOT" "$OUT"
echo "Rootfs written to $OUT (installed package list: work/rootfs-packages.txt)"
