#!/bin/bash
# Host test of the OTA pieces (no board): lancap-ota stage/refusals and the ota-init flasher in test mode.
# Run in WSL/Linux:  ota/test-ota.sh   (needs gcc, libssl-dev, libcrypt, python3 + cryptography, openssl)
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail=0
ok()  { echo "PASS $*"; }
bad() { echo "FAIL $*"; fail=1; }
check() { local what=$1; shift; if "$@"; then ok "$what"; else bad "$what"; fi; }

gcc -O2 -Wall -o "$T/lancap-ota" "$HERE/lancap-ota.c" -l:libcrypto.so.3 -lcrypt || { echo "build lancap-ota failed"; exit 1; }
gcc -O2 -Wall -o "$T/ota-init" "$HERE/ota-init.c" || { echo "build ota-init failed"; exit 1; }
gcc -O2 -Wall -static -o "$T/ota-init-static" "$HERE/ota-init.c" 2>/dev/null && ok "ota-init builds static" || echo "SKIP static build (no static libc here)"

head -c 300000 /dev/urandom > "$T/boot.img"
head -c 2600000 /dev/urandom > "$T/rootfs.ext4"
cat "$T/boot.img" "$T/rootfs.ext4" > "$T/plain.img"
RIGHT='correct horse'
echo "root:$(openssl passwd -6 "$RIGHT"):19000:0:99999:7:::" > "$T/shadow"
echo 1 > "$T/version"
mkdir -p "$T/mnt"
truncate -s 12M "$T/bootdev"; truncate -s 64M "$T/rootdev"

export LOTA_SHADOW="$T/shadow" LOTA_LOCK="$T/lock" LOTA_MNT="$T/mnt" LOTA_NOMOUNT=1 LOTA_VERSION_FILE="$T/version" \
       LOTA_BOOT="$T/bootdev" LOTA_ROOT="$T/rootdev" LOTA_LOCK_SEC=600
pack() { LANCAP_OTA_PASSWORD="$1" python3 "$HERE/lancap_ota.py" pack --boot "$T/boot.img" --rootfs "$T/rootfs.ext4" --version "$2" -o "$3" >/dev/null; }
stage() { { printf '%s\n' "$1"; cat "$2"; } | "$T/lancap-ota" stage >"$T/out" 2>"$T/err"; }
reset() { rm -f "$T/mnt"/* "$T/lock"; echo 1 > "$T/version"; }

echo "== good package"
pack "$RIGHT" 2 "$T/good.lota"
stage "$RIGHT" "$T/good.lota"; rc=$?
check "good package staged (rc=$rc: $(cat "$T/err"))" test $rc -eq 0
check "pending.img equals boot||rootfs" cmp -s "$T/mnt/pending.img" "$T/plain.img"
check "PENDING marker written" test -s "$T/mnt/PENDING"
check "marker lists version 2" test "$(head -1 "$T/mnt/PENDING")" = 2
check "no .part file left" test ! -e "$T/mnt/pending.img.part"
check "the package is not the plain image (encrypted)" bash -c '! grep -qF "$(head -c 64 "$0" | tail -c 32)" "$1"' "$T/boot.img" "$T/good.lota"

echo "== refusals"
reset
stage "wrong" "$T/good.lota"; rc=$?
check "wrong password refused (rc=$rc)" test $rc -eq 3
check "wrong password stages nothing" test ! -e "$T/mnt/PENDING"
pack "other password" 2 "$T/otherpw.lota"
stage "$RIGHT" "$T/otherpw.lota"; rc=$?
check "package from another password refused (rc=$rc)" test $rc -eq 5
check "…and left nothing" test ! -e "$T/mnt/PENDING" -a ! -e "$T/mnt/pending.img.part"
stage "$RIGHT" "$T/good.lota"; check "good package works again after refusals" test $? -eq 0
# a bad attempt after a good stage must remove the old marker (never a half-new stage)
stage "$RIGHT" "$T/otherpw.lota"
check "failed stage removed the previous marker" test ! -e "$T/mnt/PENDING"

python3 - "$T/good.lota" "$T" <<'EOF'
import sys, shutil
src, t = sys.argv[1], sys.argv[2]
d = bytearray(open(src, 'rb').read())
def w(name, data): open(f"{t}/{name}", 'wb').write(bytes(data))
x = bytearray(d); x[128 + 5000] ^= 1; w("flip.lota", x)                    # ciphertext bit
x = bytearray(d); x[16] ^= 1; w("hdrflip.lota", x)                         # header (authenticated as AAD)
w("cut.lota", d[:len(d) - 20])                                            # truncated
w("extra.lota", d + b"x")                                                 # trailing byte
c = (1 << 20) + 16
x = bytearray(d); a = x[128:128 + c]; b = x[128 + c:128 + 2 * c]; x[128:128 + c] = b; x[128 + c:128 + 2 * c] = a; w("swap.lota", x)  # chunks swapped
w("nochunk.lota", d[:128])
w("garbage.lota", b"hello" * 100)
EOF
for n in flip hdrflip cut extra swap nochunk garbage; do
  reset; stage "$RIGHT" "$T/$n.lota"; rc=$?
  check "$n refused (rc=$rc: $(tr -d '\n' < "$T/err" | cut -c1-70))" test $rc -ne 0
  check "$n staged nothing" test ! -e "$T/mnt/PENDING" -a ! -e "$T/mnt/pending.img"
done
reset; echo 2 > "$T/version"; stage "$RIGHT" "$T/good.lota"; rc=$?
check "version 2 refused when 2 is installed (rc=$rc)" test $rc -eq 4

echo "== lock after 5 wrong passwords"
reset
for i in 1 2 3 4 5; do stage "bad$i" "$T/good.lota"; done
stage "$RIGHT" "$T/good.lota"; rc=$?
check "right password refused while locked (rc=$rc)" test $rc -eq 2
check "locked: nothing staged" test ! -e "$T/mnt/PENDING"
LOTA_LOCK_SEC=0 stage "$RIGHT" "$T/good.lota"; check "lock expires" test $? -eq 0

echo "== ota-init flasher (test mode)"
export OTA_INIT_TEST=1 OTA_INIT_MNT="$T/mnt" OTA_INIT_ROOT="$T/iroot" OTA_INIT_BOOT="$T/iboot"
rm -f "$T/iroot" "$T/iboot"; truncate -s 64M "$T/iroot"; truncate -s 12M "$T/iboot"
reset; stage "$RIGHT" "$T/good.lota"
"$T/ota-init" 2>"$T/ierr"; rc=$?
check "flasher applied the staged image (rc=$rc)" test $rc -eq 0
check "rootfs written" cmp -s -n 2600000 "$T/iroot" "$T/rootfs.ext4"
check "boot written" cmp -s -n 300000 "$T/iboot" "$T/boot.img"
check "marker and image removed after success" test ! -e "$T/mnt/PENDING" -a ! -e "$T/mnt/pending.img"
"$T/ota-init" 2>/dev/null; check "nothing pending: normal boot path (rc=3)" test $? -eq 3

reset; stage "$RIGHT" "$T/good.lota"
rm -f "$T/iroot" "$T/iboot"; truncate -s 64M "$T/iroot"; truncate -s 12M "$T/iboot"
printf 'X' | dd of="$T/mnt/pending.img" bs=1 seek=1000000 conv=notrunc 2>/dev/null
"$T/ota-init" 2>/dev/null; rc=$?
check "damaged staged image discarded (rc=$rc)" test $rc -eq 3
check "damaged image: marker gone" test ! -e "$T/mnt/PENDING"
check "damaged image: nothing written" bash -c 'test -z "$(head -c 64M "$0" | tr -d "\0" | head -c 1)"' "$T/iroot"

reset; stage "$RIGHT" "$T/good.lota"
OTA_INIT_ROOT="$T/missing/dir/root" "$T/ota-init" 2>/dev/null; rc=$?
check "write failure keeps the update staged (rc=$rc)" test $rc -eq 2 -a -s "$T/mnt/PENDING" -a -s "$T/mnt/pending.img"
unset OTA_INIT_TEST OTA_INIT_MNT OTA_INIT_ROOT OTA_INIT_BOOT

echo "== sha256 of the flasher against sha256sum (2.9 MB image)"
reset; stage "$RIGHT" "$T/good.lota"; rm -f "$T/iroot" "$T/iboot"; truncate -s 64M "$T/iroot"; truncate -s 12M "$T/iboot"
OTA_INIT_TEST=1 OTA_INIT_MNT="$T/mnt" OTA_INIT_ROOT="$T/iroot" OTA_INIT_BOOT="$T/iboot" "$T/ota-init" 2>/dev/null
check "boot hash equals sha256sum" test "$(head -c 300000 "$T/iboot" | sha256sum | cut -d' ' -f1)" = "$(sha256sum < "$T/boot.img" | cut -d' ' -f1)"

[ $fail = 0 ] && echo "ALL PASSED" || echo "SOME FAILED"
exit $fail
