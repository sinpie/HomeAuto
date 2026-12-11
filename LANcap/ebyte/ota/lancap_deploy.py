#!/usr/bin/env python3
"""LANcap deploy: copy changed scripts, service units and settings to the board over SSH and reboot it (no OTA).

  lancap_deploy.py --host ADDR            show what differs, copy it, reboot
  lancap_deploy.py --host ADDR --dry-run  only show what differs
  lancap_deploy.py --host ADDR --no-reboot  copy, then restart the services that changed (no reboot)

For changes to the script/settings files of rootfs/overlay (usr/local/sbin/*, etc/systemd/system/lancap-*.service,
etc/lancap/lancap.conf). Anything else (kernel, drivers, binaries such as lancap-ota, new packages) needs a full
image: lancap_ota.py update. The root file system is read-only; it is made writable for the copy only and is
set read-only again afterwards, also when the copy fails. The next OTA replaces the whole root file system, so keep
rootfs/overlay as the single source (the board then gets the same files from the image).
Settings kept on the config partition (/var/lib/lancap: local.conf, learned.conf, plates.conf) are never touched.
SSH uses ~/.ssh/lancap_root (--key); it has a passphrase, so load it into ssh-agent first.
"""
import argparse
import hashlib
import io
import subprocess
import sys
import tarfile
import time
from pathlib import Path

_PARENTS = Path(__file__).resolve().parents
ROOT = _PARENTS[3] if len(_PARENTS) > 3 else Path.cwd()
OVERLAY = ROOT / "LANcap" / "ebyte" / "rootfs" / "overlay"
PATTERNS = [("usr/local/sbin", "*", 0o755), ("etc/systemd/system", "lancap-*.service", 0o644),
            ("etc/lancap", "lancap.conf", 0o644), ("etc/systemd/network", "*-lancap-*.network", 0o644),
            ("etc/systemd/system/dev-shm.mount.d", "*.conf", 0o644), ("etc/systemd/system/ssh.service.d", "*.conf", 0o644),
            ("etc/systemd/journald.conf.d", "*.conf", 0o644), ("etc/ssh/sshd_config.d", "lancap.conf", 0o644),
            ("etc/sysctl.d", "90-lancap-*.conf", 0o644)]
TEXT_NOTE = "lancap-ota (a binary) and the kernel are not part of this: use lancap_ota.py update"
# Built, not in git (scripts/build-relay.sh in WSL): copied when present.
_WORK = ROOT / "LANcap" / "ebyte" / "work"
BUILT = [(_WORK / "relay-build" / "lancap-relay", "usr/local/sbin/lancap-relay", 0o755),
         # the C daemons (scripts/build-events.sh, build-wifi.sh): the Perl files of the same name hand over to them
         (_WORK / "events-build" / "lancap-events", "usr/local/sbin/lancap-events-c", 0o755),
         (_WORK / "events-build" / "lancap-ctl", "usr/local/sbin/lancap-ctl-c", 0o755),
         (_WORK / "wifi-build" / "lancap-wifi", "usr/local/sbin/lancap-wifi-c", 0o755)]


def local_files():
    """{path on the board (no leading /): (bytes, mode)} - text files with LF line ends."""
    out = {}
    for sub, pat, mode in PATTERNS:
        for p in sorted((OVERLAY / sub).glob(pat)):
            if p.is_file():
                data = p.read_bytes().replace(b"\r\n", b"\n")
                out[f"{sub}/{p.name}"] = (data, mode)
    for src, dst, mode in BUILT:
        if src.is_file():
            out[dst] = (src.read_bytes(), mode)
        else:
            print(f"note: {src} not built (scripts/build-*.sh): /{dst} is not copied")
    return out


def ssh(args, remote, **kw):
    cmd = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10"]
    if args.key:
        cmd += ["-i", str(Path(args.key).expanduser())]
    return subprocess.run(cmd + [f"root@{args.host}", remote], **kw)


def remote_hashes(args, names):
    r = ssh(args, "cd / && sha256sum " + " ".join(f"'{n}'" for n in names) + " 2>/dev/null", capture_output=True, text=True, timeout=40)
    if r.returncode not in (0, 1):
        sys.exit(f"ssh failed ({r.returncode}): {r.stderr.strip()}")
    have = {}
    for line in r.stdout.splitlines():
        h, _, n = line.partition("  ")
        have[n.strip()] = h
    return have


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", required=True)
    ap.add_argument("--key", default="~/.ssh/lancap_root")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--no-reboot", action="store_true", help="restart the changed services instead of rebooting")
    ap.add_argument("--no-wait", action="store_true")
    args = ap.parse_args()

    files = local_files()
    if not files:
        sys.exit(f"no overlay files found under {OVERLAY}")
    have = remote_hashes(args, list(files))
    changed = {n: v for n, v in files.items() if have.get(n) != hashlib.sha256(v[0]).hexdigest()}
    print(f"{len(files)} files checked, {len(changed)} differ on the board:")
    for n in changed:
        print(f"  {'new ' if n not in have else 'changed'}  /{n}")
    print(f"({TEXT_NOTE})")
    if not changed or args.dry_run:
        return

    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w") as tf:
        for n, (data, mode) in changed.items():
            ti = tarfile.TarInfo(n)
            ti.size, ti.mode, ti.uid, ti.gid, ti.uname, ti.gname, ti.mtime = len(data), mode, 0, 0, "root", "root", int(time.time())
            tf.addfile(ti, io.BytesIO(data))
    # read-only again afterwards in every case; tar failure is reported
    # A running program that was replaced (lancap-relay) keeps its old, now deleted file open: the root cannot go back
    # to read-only until that program is restarted (seen 2026-12-09).
    remote = ("mount -o remount,rw / || exit 90; tar -xpf - -C /; rc=$?; sync; mount -o remount,ro / || echo 'WARNING: the root "
              "stays writable: a replaced program still runs from its old file. Restart it (systemctl restart lancap-relay), "
              "then: mount -o remount,ro /' >&2; exit $rc")
    r = ssh(args, remote, input=buf.getvalue())
    if r.returncode != 0:
        sys.exit(f"copy failed (exit {r.returncode}); the root file system was set read-only again")
    print("copied; root file system read-only again.")
    check = remote_hashes(args, list(changed))
    bad = [n for n, v in changed.items() if check.get(n) != hashlib.sha256(v[0]).hexdigest()]
    if bad:
        sys.exit("hash mismatch after the copy: " + ", ".join(bad))
    print("verified: the board's files match.")
    if args.no_reboot:
        units = sorted({Path(n).stem for n in changed if n.startswith("usr/local/sbin/lancap-") or n.endswith(".service")})
        print("not rebooting; restart the changed services by hand (e.g. systemctl daemon-reload; systemctl restart lancap-events)")
        return
    print("rebooting the board...")
    ssh(args, "systemctl reboot", check=False)
    if args.no_wait:
        return
    time.sleep(25)
    start = time.time()
    while time.time() - start < 300:
        try:
            r = ssh(args, "systemctl is-active lancap-bridge lancap-events lancap-watch lancap-elev-watch; cat /etc/lancap/ota-version",
                    capture_output=True, text=True, timeout=30)
        except subprocess.TimeoutExpired:
            r = None
        if r is not None and r.returncode in (0, 3) and r.stdout.strip():
            print("the board is back:\n" + r.stdout.strip())
            return
        time.sleep(8)
    sys.exit("the board did not answer within 5 minutes")


if __name__ == "__main__":
    main()
