#!/usr/bin/env python3
"""Keep the lobby calls' packets on the PC (user 2026-12-11: "통화 패킷 기록은 pc에 저장해줘").

Runs tcpdump on LANcap over ssh and writes what it sees to one pcap file a day on the PC:
  <out>/callcap-YYYYMMDD.pcap   (default out: work/callcap, git-excluded: these files hold addresses)

Only the call signalling: H.225/Q.931 (tcp 1720) and RAS (udp 1719), on every port of the board (-i any),
so a call the broker takes shows both sides: the station's on the apartment port and the wallpad's on the home port.
Voice and pictures are not here (the board records them: .lcr, tools/lcr2mp4.py).

Nothing is kept on the board (no RAM used for files; tcpdump itself about 3 MB) and nothing is sent anywhere:
tcpdump only listens. When the link drops (board restart, PC asleep), it connects again every 15 s.

  py -3 tools/callcap.py --host <board> [-i ~/.ssh/lancap_root] [--out DIR]
  py -3 tools/callcap.py --summary [--out DIR]       (packets and calls per file, read with tshark if there is one)
"""
import argparse
import datetime
import os
import struct
import subprocess
import sys
import time

FILTER = "tcp port 1720 or udp port 1719"
HERE = os.path.dirname(os.path.abspath(__file__))
DEF_OUT = os.path.join(os.path.dirname(HERE), "work", "callcap")


def log(msg):
    print(time.strftime("%Y-%m-%d %H:%M:%S ") + msg, flush=True)


def read_exact(f, n):
    b = b""
    while len(b) < n:
        c = f.read(n - len(b))
        if not c:
            return None
        b += c
    return b


class DayFile:
    """one pcap a day; the stream's global header starts each new file (or an empty one)"""

    def __init__(self, out, ghdr):
        self.out, self.ghdr, self.day, self.f, self.n = out, ghdr, None, None, 0

    def write(self, rec_hdr, data, ts):
        day = datetime.datetime.fromtimestamp(ts).strftime("%Y%m%d")
        if day != self.day:
            self.close()
            path = os.path.join(self.out, "callcap-%s.pcap" % day)
            new = not os.path.exists(path) or os.path.getsize(path) == 0
            self.f = open(path, "ab")
            if new:
                self.f.write(self.ghdr)
            self.day, self.n = day, 0
            log("writing %s" % path)
        self.f.write(rec_hdr)
        self.f.write(data)
        self.f.flush()
        self.n += 1

    def close(self):
        if self.f:
            self.f.close()
            self.f = None


def same_header(path, ghdr):
    try:
        with open(path, "rb") as f:
            return f.read(24) == ghdr
    except OSError:
        return False


def run_once(args):
    exe = r"C:\Windows\System32\OpenSSH\ssh.exe"
    ssh = [exe if os.path.exists(exe) else "ssh", "-o", "BatchMode=yes", "-o", "ServerAliveInterval=15", "-o", "ServerAliveCountMax=3"]
    if args.identity:
        ssh += ["-i", os.path.expanduser(args.identity)]
    # tcpdump ends with the link: its stdin is ours, never written; at EOF (ssh gone) it is killed (a quiet capture
    # never writes, so it would not see a broken pipe and stay on the board)
    remote = "tcpdump -i any -n -U -s 0 -B 256 -w - '%s' 2>/dev/null & p=$!; cat >/dev/null; kill $p" % FILTER
    p = subprocess.Popen(ssh + ["root@" + args.host, remote], stdout=subprocess.PIPE, stdin=subprocess.PIPE)
    total = 0
    try:
        ghdr = read_exact(p.stdout, 24)
        if not ghdr:
            log("no capture from the board (ssh or tcpdump failed)")
            return
        magic = struct.unpack("<I", ghdr[:4])[0]
        if magic not in (0xA1B2C3D4, 0xA1B23C4D):
            log("not a pcap stream (magic %08x)" % magic)
            return
        log("capturing (%s)" % FILTER)
        df = DayFile(args.out, ghdr)
        while True:
            h = read_exact(p.stdout, 16)
            if not h:
                break
            sec, frac, incl, orig = struct.unpack("<IIII", h)
            if incl > 262144:
                log("broken record (length %d): reconnecting" % incl)
                break
            d = read_exact(p.stdout, incl)
            if d is None:
                break
            path = os.path.join(args.out, "callcap-%s.pcap" % datetime.datetime.fromtimestamp(sec).strftime("%Y%m%d"))
            if df.day is None and os.path.exists(path) and os.path.getsize(path) and not same_header(path, ghdr):
                log("%s has another link type: writing beside it" % path)
                df.out = os.path.join(args.out, "b")
                os.makedirs(df.out, exist_ok=True)
            df.write(h, d, sec)
            total += 1
        df.close()
    finally:
        if p.poll() is None:
            p.kill()
        p.wait()
        log("link ended after %d packets" % total)


def summary(out):
    files = sorted(x for x in os.listdir(out) if x.endswith(".pcap")) if os.path.isdir(out) else []
    if not files:
        print("no files in %s" % out)
        return
    for name in files:
        path = os.path.join(out, name)
        n = setups = 0
        with open(path, "rb") as f:
            g = f.read(24)
            if len(g) < 24:
                continue
            while True:
                h = f.read(16)
                if len(h) < 16:
                    break
                incl = struct.unpack("<IIII", h)[2]
                d = f.read(incl)
                n += 1
                # a Q.931 SETUP inside TPKT: 03 00 len 08 <crl> ... 05
                i = d.find(b"\x03\x00")
                while i >= 0 and i + 7 < len(d):
                    if d[i + 4] == 0x08:
                        crl = d[i + 5] & 0x0F
                        if i + 6 + crl < len(d) and d[i + 6 + crl] == 0x05:
                            setups += 1
                            break
                    i = d.find(b"\x03\x00", i + 1)
        print("%s  %d packets, %d SETUP (calls; a call the broker takes shows its SETUP twice)" % (name, n, setups))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host")
    ap.add_argument("-i", "--identity", default="~/.ssh/lancap_root")
    ap.add_argument("--out", default=DEF_OUT)
    ap.add_argument("--summary", action="store_true")
    ap.add_argument("--once", action="store_true", help="do not reconnect (for tests)")
    args = ap.parse_args()
    if args.summary:
        summary(args.out)
        return
    if not args.host:
        ap.error("--host is needed")
    os.makedirs(args.out, exist_ok=True)
    while True:
        try:
            run_once(args)
        except KeyboardInterrupt:
            return
        except Exception as e:   # keep running: a bad moment must not end the record
            log("error: %s" % e)
        if args.once:
            return
        time.sleep(15)


if __name__ == "__main__":
    main()
