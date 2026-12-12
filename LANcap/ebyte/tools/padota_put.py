"""Put a pad update (the tab app's APK, the P4 panel's package) on LANcap for the pads to fetch (events/padota.c).

Usage: py -3 tools/padota_put.py --host HOST --target tab|p4 --build DIGITS --name TEXT FILE   [--key ~/.ssh/lancap_root]
       py -3 tools/padota_put.py --host HOST --target tab|p4 --remove        (no update offered any more)

Writes REC_DIR/app/<target>-<build>.bin (tmp + mv), then <target>.txt "<build>|<size>|<sha256>|<name>" (tmp + mv, last),
then removes older <target>-*.bin except the one before (a pad may still be fetching it). The pads hear OTA|H/OTA|S within
5 s. Nothing else on the board changes (the card partition is writable: no remount, no restart). The board's REC_DIR is
read from its lancap.conf (default /run/lancap-rec); its storage must be mounted (lancap-ctl status: rec: ok)."""
import argparse, hashlib, re, subprocess, sys
from pathlib import Path


def ssh(a, remote, **kw):
    # Windows: its own ssh, which talks to the Windows ssh-agent (the key has a passphrase); Git's ssh does not
    win = Path(r"C:\Windows\System32\OpenSSH\ssh.exe")
    cmd = [str(win) if win.exists() else "ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10"]
    if a.key:
        cmd += ["-i", str(Path(a.key).expanduser())]
    return subprocess.run(cmd + [f"root@{a.host}", remote], **kw)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", required=True)
    ap.add_argument("--target", required=True, choices=["tab", "p4"])
    ap.add_argument("--build")
    ap.add_argument("--name")
    ap.add_argument("--remove", action="store_true")
    ap.add_argument("--key", default="~/.ssh/lancap_root")
    ap.add_argument("file", nargs="?")
    a = ap.parse_args()
    find_dir = ("d=$(sed -n 's/^REC_DIR=\"\\?\\([^\"#[:space:]]*\\).*/\\1/p' /etc/lancap/lancap.conf /var/lib/lancap/local.conf "
                "2>/dev/null | tail -1); d=${d:-/run/lancap-rec}; mountpoint -q \"$d\" || { echo 'the recording storage is "
                "not mounted' >&2; exit 3; }; mkdir -p \"$d/app\" && chmod 700 \"$d/app\" && cd \"$d/app\" || exit 3; ")
    t = a.target
    if a.remove:
        r = ssh(a, find_dir + f"rm -f {t}.txt {t}-*.bin {t}-*.bin.tmp && echo removed")
        sys.exit(r.returncode)
    if not (a.build and a.name and a.file):
        ap.error("--build, --name and FILE are needed (or --remove)")
    if not re.fullmatch(r"\d{1,20}", a.build):
        ap.error("--build: digits only, at most 20")
    if not re.fullmatch(r"[A-Za-z0-9 ._+()-]{1,39}", a.name):   # goes into a shell line on the board and a pad line
        ap.error("--name: letters, digits, space and ._+()- only, 1..39 characters")
    data = Path(a.file).read_bytes()
    if not 0 < len(data) <= 64 << 20:
        sys.exit("the file must be 1 byte .. 64 MB")
    sha = hashlib.sha256(data).hexdigest()
    line = f"{a.build}|{len(data)}|{sha}|{a.name}"
    b = f"{t}-{a.build}.bin"
    # the file through stdin; the size and SHA-256 checked on the board before the txt names it
    remote = (find_dir + f"cat > {b}.tmp && [ \"$(wc -c < {b}.tmp)\" = {len(data)} ] && "
              f"[ \"$(sha256sum {b}.tmp | cut -c1-64)\" = {sha} ] && mv -f {b}.tmp {b} && "
              f"printf '%s\\n' '{line}' > {t}.txt.tmp && mv -f {t}.txt.tmp {t}.txt && "
              f"ls -t {t}-*.bin | grep -vx '{b}' | tail -n +2 | xargs -r rm -f && sync && ls -l {t}-*.bin {t}.txt")
    r = ssh(a, remote, input=data, capture_output=True, timeout=600)
    sys.stdout.write(r.stdout.decode(errors="replace"))
    if r.returncode:
        sys.exit(f"failed ({r.returncode}): {r.stderr.decode(errors='replace').strip()}")
    print(f"put {b}: {len(data)} bytes, sha256 {sha}; the pads hear it within 5 s (OTA|S|{t}|{a.build}|{len(data)}|...)")


if __name__ == "__main__":
    main()
