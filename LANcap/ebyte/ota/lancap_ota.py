#!/usr/bin/env python3
"""LANcap OTA app: encrypt an image and send it to the board, apply it and verify the result.

  lancap_ota.py update --host ADDR [--boot boot.img --rootfs rootfs.ext4 --version N]
        everything in one run: ask the password once, encrypt, upload, reboot the board, wait for it and
        check that the new version is running. Defaults: LANcap/ebyte/work/ota/{boot.img,rootfs.ext4,ota-version}.
  lancap_ota.py pack  --boot boot.img --rootfs rootfs.ext4 --version N -o lancap.lota     (file only)
  lancap_ota.py push  lancap.lota --host ADDR [--apply]                                    (a packed file)
  lancap_ota.py status --host ADDR

The password is the board's root password. It is asked for on the terminal (hidden), never put on a command line
and never written to a file. The image is encrypted with a key derived from it (scrypt) and AES-256-GCM per 1 MiB
chunk and streamed through SSH to `lancap-ota stage` on the board, which checks the password against the root hash
and the package against its tags. Nothing is written to the boot or rootfs partitions until the board reboots, see
../OTA.md. SSH uses the key ~/.ssh/lancap_root (--key); it has a passphrase, so load it into ssh-agent first.
Format: lota.h. Needs the 'cryptography' package (the project venv: .tools/ota-venv).
"""
import argparse
import getpass
import hashlib
import os
import struct
import subprocess
import sys
import time
from pathlib import Path

try:
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
except ImportError:  # pragma: no cover
    sys.exit("The 'cryptography' package is needed: pip install cryptography")

MAGIC = b"LOTA0001"
HDR = 128
CHUNK = 1 << 20
SCRYPT = dict(n=1 << 14, r=8, p=3, maxmem=64 << 20, dklen=32)   # 16 MB: the board has ~30 MB free (see lota.h)
_PARENTS = Path(__file__).resolve().parents
ROOT = _PARENTS[3] if len(_PARENTS) > 3 else Path.cwd()   # repo root (the app may be copied elsewhere for tests)
DEFAULT_DIR = ROOT / "LANcap" / "ebyte" / "work" / "ota"
BOARD_CHECK = ("cat /etc/lancap/ota-version; /usr/local/sbin/lancap-ota status; "
               "systemctl is-active lancap-bridge lancap-events; grep -E '^ELEV_(POLL|CALL)=' /etc/lancap/lancap.conf")


def password(prompt="LANcap root password: "):
    env = os.environ.get("LANCAP_OTA_PASSWORD")   # for automated tests only
    pw = env if env is not None else getpass.getpass(prompt)
    if not pw or "\n" in pw or len(pw.encode()) > 256:
        sys.exit("The password is empty, has a newline, or is longer than 256 bytes.")
    return pw


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.digest()


def build_header(version, boot, rootfs, salt):
    hdr = (MAGIC + struct.pack(">IIQQ", version, CHUNK, boot.stat().st_size, rootfs.stat().st_size)
           + sha256_file(boot) + sha256_file(rootfs) + salt + bytes(16))
    assert len(hdr) == HDR
    return hdr


def plain_stream(boot, rootfs):
    """boot || rootfs as CHUNK-sized pieces (the last one may be short)."""
    buf = b""
    for path in (boot, rootfs):
        with open(path, "rb") as f:
            while True:
                data = f.read(CHUNK - len(buf))
                if not data:
                    break
                buf += data
                if len(buf) == CHUNK:
                    yield buf
                    buf = b""
    if buf:
        yield buf


def package_stream(boot, rootfs, version, pw):
    """Yield the package bytes: the header, then each encrypted chunk (ciphertext || 16-byte tag)."""
    if not 0 < version < 1 << 32:
        sys.exit("version must be 1..4294967295")
    for p in (boot, rootfs):
        if not p.is_file():
            sys.exit(f"{p} not found")
    salt = os.urandom(16)
    key = hashlib.scrypt(pw.encode(), salt=salt, **SCRYPT)
    hdr = build_header(version, boot, rootfs, salt)
    aes = AESGCM(key)
    total = boot.stat().st_size + rootfs.stat().st_size
    n = (total + CHUNK - 1) // CHUNK
    yield hdr
    for i, plain in enumerate(plain_stream(boot, rootfs)):
        final = 1 if i == n - 1 else 0
        nonce = bytes(8) + struct.pack(">I", i)
        yield aes.encrypt(nonce, plain, hdr + struct.pack(">IB", i, final))


def package_size(boot, rootfs):
    total = boot.stat().st_size + rootfs.stat().st_size
    return HDR + total + 16 * ((total + CHUNK - 1) // CHUNK)


def pack(boot, rootfs, version, out, pw):
    with open(out, "wb") as o:
        for block in package_stream(boot, rootfs, version, pw):
            o.write(block)
    print(f"packed {out} ({Path(out).stat().st_size >> 20} MB, version {version})")


def ssh_cmd(args, remote):
    cmd = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10"]
    if args.key:
        cmd += ["-i", str(Path(args.key).expanduser())]
    return cmd + [f"root@{args.host}", remote]


def stage(args, pw, blocks, size):
    """Send "password\\n" and the package blocks to `lancap-ota stage`. Returns the ssh exit code."""
    env = f"LOTA_PART={args.part} " if args.part else ""   # boards with the older SD layout (ota = p4)
    proc = subprocess.Popen(ssh_cmd(args, f"{env}{args.tool} stage"), stdin=subprocess.PIPE)
    sent = 0
    try:
        proc.stdin.write(pw.encode() + b"\n")
        for block in blocks:
            proc.stdin.write(block)
            sent += len(block)
            print(f"\r  sent {sent >> 20} / {size >> 20} MB", end="", flush=True)
        proc.stdin.close()
    except BrokenPipeError:
        pass   # the board refused early; its message is on stderr
    rc = proc.wait()
    print()
    return rc


def upload_tool(args):
    """Put a newer lancap-ota on the board's tmpfs (/tmp) and use it for this run (boards with an older tool)."""
    data = Path(args.tool_file).read_bytes()
    if data[:4] != b"ELF":
        sys.exit(f"{args.tool_file} is not an executable")
    remote = "/tmp/lancap-ota.new"
    r = subprocess.run(ssh_cmd(args, f"cat > {remote} && chmod 755 {remote}"), input=data)
    if r.returncode != 0:
        sys.exit("could not upload the tool to the board")
    args.tool = remote
    print(f"using the uploaded tool {remote} ({len(data) >> 10} KB)")


def reboot(args):
    print("rebooting the board: the initramfs writes rootfs, then boot (1-2 minutes, do not power off)")
    subprocess.run(ssh_cmd(args, "systemctl reboot"), check=False)


def board_info(args):
    r = subprocess.run(ssh_cmd(args, BOARD_CHECK), capture_output=True, text=True, timeout=40)
    return r.returncode, r.stdout.strip()


def wait_and_verify(args, version, timeout=600):
    """Wait for the board to come back and report the running image version. True when it is `version`."""
    print("waiting for the board (it goes offline while flashing)...")
    time.sleep(25)
    start = time.time()
    seen_down = False
    while time.time() - start < timeout:
        try:
            rc, out = board_info(args)
        except subprocess.TimeoutExpired:
            rc, out = 255, ""
        if rc == 0 and out:
            running = out.splitlines()[0].strip()
            if running == str(version):
                print(f"VERIFIED: the board runs image version {running}\n{out}")
                return True
            if seen_down or time.time() - start > 120:
                print(f"The board is up but runs version {running}, expected {version}.\n{out}")
                return False
            # still the old system (reboot not started yet): keep waiting
        else:
            seen_down = True
        time.sleep(10)
    print("The board did not come back within the time limit. Power-cycle it; if it does not boot, write the SD card again.")
    return False


def update(args):
    boot, rootfs = args.boot, args.rootfs
    version = args.version
    if version is None:
        vf = args.boot.parent / "ota-version"
        if not vf.is_file():
            sys.exit("--version is needed (no ota-version file next to boot.img)")
        version = int(vf.read_text().strip())
    if args.tool_file:
        upload_tool(args)
    pw = password()
    print(f"encrypting and sending version {version} ({boot.stat().st_size >> 20} + {rootfs.stat().st_size >> 20} MB) to {args.host}")
    blocks = package_stream(boot, rootfs, version, pw)
    rc = stage(args, pw, blocks, package_size(boot, rootfs))
    if rc != 0:
        sys.exit(f"The board refused or failed (exit {rc}); nothing was changed.")
    print("staged and verified on the board.")
    if args.no_apply:
        print("not applied (--no-apply). Reboot the board to flash it.")
        return
    reboot(args)
    if args.no_wait:
        return
    if not wait_and_verify(args, version):
        sys.exit(1)


def push(args):
    pkg = Path(args.package)
    with open(pkg, "rb") as f:
        if f.read(8) != MAGIC:
            sys.exit(f"{pkg} is not a LANcap OTA package")
    if args.tool_file:
        upload_tool(args)
    pw = password()

    def blocks():
        with open(pkg, "rb") as f:
            yield from iter(lambda: f.read(1 << 20), b"")
    rc = stage(args, pw, blocks(), pkg.stat().st_size)
    if rc != 0:
        sys.exit(f"The board refused or failed (exit {rc}); nothing was changed.")
    if args.apply:
        reboot(args)
    else:
        print("staged. Run again with --apply (or reboot the board) to flash it.")


def status(args):
    sys.exit(subprocess.run(ssh_cmd(args, "/usr/local/sbin/lancap-ota status")).returncode)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("pack")
    p.add_argument("--boot", required=True, type=Path)
    p.add_argument("--rootfs", required=True, type=Path)
    p.add_argument("--version", required=True, type=int)
    p.add_argument("-o", "--out", required=True, type=Path)
    u = sub.add_parser("update", help="encrypt, upload, apply and verify in one run")
    u.add_argument("--boot", type=Path, default=DEFAULT_DIR / "boot.img")
    u.add_argument("--rootfs", type=Path, default=DEFAULT_DIR / "rootfs.ext4")
    u.add_argument("--version", type=int, default=None)
    u.add_argument("--no-apply", action="store_true", help="stage only, do not reboot")
    u.add_argument("--no-wait", action="store_true", help="do not wait for the board after the reboot")
    for name in ("push", "status", "update"):
        s = u if name == "update" else sub.add_parser(name)
        if name == "push":
            s.add_argument("package")
            s.add_argument("--apply", action="store_true")
        s.add_argument("--host", required=True)
        s.add_argument("--key", default="~/.ssh/lancap_root")
        s.add_argument("--tool", default="/usr/local/sbin/lancap-ota", help="lancap-ota on the board")
        if name != "status":
            s.add_argument("--part", default=None, help="ota partition device on the board (default: the tool's own, /dev/mmcblk0p5)")
            s.add_argument("--tool-file", default=None, help="upload this lancap-ota to the board's /tmp and use it")
    args = ap.parse_args()
    if args.cmd == "pack":
        pack(args.boot, args.rootfs, args.version, args.out, password())
    elif args.cmd == "update":
        update(args)
    elif args.cmd == "push":
        push(args)
    else:
        status(args)


if __name__ == "__main__":
    main()
