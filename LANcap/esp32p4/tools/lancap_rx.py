#!/usr/bin/env python3
"""LANcap 7-inch board: read the device stream and feed Wireshark.

Device stream (see main/frame.h):
    A5 5A | type | len(LE16) | payload | crc16(LE, CCITT-FALSE over type,len,payload)
    type 1 = packet: port, flags, ts_us(LE64), orig_len(LE16), frame bytes
    type 2 = text line (logs, per-packet summary, STAT counters)

Output: pcapng with two interfaces (0 = port A, 1 = port B), one packet per
received frame, marked inbound on the port it arrived on.

Examples (Windows):
    py -3 lancap_rx.py COM7 --wireshark            # live in Wireshark
    py -3 lancap_rx.py COM7 --out cap.pcapng       # save to file
    py -3 lancap_rx.py COM7 --wireshark --out cap.pcapng
    py -3 lancap_rx.py COM7 --stdout | "C:\\Program Files\\Wireshark\\Wireshark.exe" -k -i -
Requires: pip install pyserial
"""
import argparse
import os
import shutil
import struct
import subprocess
import sys
import time

MAGIC = b"\xa5\x5a"
T_PKT = 1
T_TEXT = 2
MAX_PAYLOAD = 4096
F_FWD_OK, F_FWD_FAIL, F_NO_LINK = 0x01, 0x02, 0x04


def crc16(data, crc=0xFFFF):
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def encode(typ, payload):
    """Reference encoder (mirrors main/frame.c); used by tests."""
    body = bytes([typ]) + struct.pack("<H", len(payload)) + payload
    return MAGIC + body + struct.pack("<H", crc16(body))


class Decoder:
    """Incremental decoder. feed() returns a list of events:
    ("pkt", port, flags, ts_us, orig_len, data) | ("text", str) | ("raw", bytes)"""

    def __init__(self):
        self.buf = bytearray()
        self.crc_errors = 0

    def feed(self, data):
        self.buf += data
        ev = []
        buf = self.buf
        while True:
            i = buf.find(MAGIC)
            if i < 0:
                keep = 1 if buf[-1:] == MAGIC[:1] else 0
                if len(buf) > keep:
                    ev.append(("raw", bytes(buf[: len(buf) - keep])))
                    del buf[: len(buf) - keep]
                break
            if i:
                ev.append(("raw", bytes(buf[:i])))
                del buf[:i]
            if len(buf) < 5:
                break
            typ = buf[2]
            n = buf[3] | (buf[4] << 8)
            if typ not in (T_PKT, T_TEXT) or n > MAX_PAYLOAD:
                ev.append(("raw", bytes(buf[:1])))
                del buf[:1]
                continue
            need = 5 + n + 2
            if len(buf) < need:
                break
            got = buf[5 + n] | (buf[6 + n] << 8)
            if crc16(buf[2 : 5 + n]) != got:
                self.crc_errors += 1
                ev.append(("raw", bytes(buf[:1])))
                del buf[:1]
                continue
            p = bytes(buf[5 : 5 + n])
            del buf[:need]
            if typ == T_TEXT:
                ev.append(("text", p.decode("utf-8", "replace")))
            elif len(p) >= 12:
                port, flags = p[0], p[1]
                ts_us = struct.unpack_from("<q", p, 2)[0]
                orig = struct.unpack_from("<H", p, 10)[0]
                ev.append(("pkt", port, flags, ts_us, orig, p[12:]))
        return ev


def _pad4(b):
    return b + b"\0" * (-len(b) % 4)


def _opt(code, value):
    return struct.pack("<HH", code, len(value)) + _pad4(value)


def _block(btype, body):
    total = 12 + len(body)
    return struct.pack("<II", btype, total) + body + struct.pack("<I", total)


class PcapngWriter:
    def __init__(self, names):
        self.names = names
        self.t0_host = None
        self.t0_dev = None

    def header(self):
        shb = struct.pack("<IHHq", 0x1A2B3C4D, 1, 0, -1) + _opt(4, b"LANcap esp32p4") + _opt(0, b"")
        out = _block(0x0A0D0D0A, shb)
        for name in self.names:
            idb = struct.pack("<HHI", 1, 0, 0)  # LINKTYPE_ETHERNET, snaplen unlimited
            idb += _opt(2, name.encode()) + _opt(9, b"\x06") + _opt(0, b"")  # if_tsresol = us
            out += _block(0x00000001, idb)
        return out

    def packet(self, port, flags, ts_us, orig_len, data):
        if self.t0_host is None:
            self.t0_host = int(time.time() * 1e6)
            self.t0_dev = ts_us
        ts = self.t0_host + (ts_us - self.t0_dev)
        body = struct.pack("<IIIII", port, ts >> 32, ts & 0xFFFFFFFF, len(data), orig_len)
        body += _pad4(data)
        body += _opt(2, struct.pack("<I", 1))  # epb_flags: inbound
        if not flags & F_FWD_OK:
            why = "NOT forwarded: other port link down" if flags & F_NO_LINK else "NOT forwarded: transmit failed"
            body += _opt(1, why.encode())
        body += _opt(0, b"")
        return _block(0x00000006, body)


def find_wireshark(explicit):
    if explicit:
        return explicit
    for c in (shutil.which("wireshark"), r"C:\Program Files\Wireshark\Wireshark.exe"):
        if c and os.path.exists(c):
            return c
    return None


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("port", help="serial port, e.g. COM7 or /dev/ttyACM0")
    ap.add_argument("--baud", type=int, default=2000000, help="UART mode only (USB-Serial-JTAG ignores it)")
    ap.add_argument("--out", help="write pcapng file")
    ap.add_argument("--wireshark", nargs="?", const="", default=None, metavar="EXE",
                    help="launch Wireshark reading the live stream (optional path to Wireshark.exe)")
    ap.add_argument("--stdout", action="store_true", help="write pcapng to stdout (text goes to stderr)")
    ap.add_argument("--names", default="A-onboard,B-w5500", help="interface names for port A,B")
    ap.add_argument("--no-text", action="store_true", help="hide device text lines")
    a = ap.parse_args(argv)

    import serial  # pyserial

    text_out = sys.stderr if a.stdout else sys.stdout
    writer = PcapngWriter(a.names.split(",", 1))
    sinks = []
    procs = []
    if a.out:
        sinks.append(open(a.out, "wb"))
    if a.wireshark is not None:
        exe = find_wireshark(a.wireshark)
        if not exe:
            sys.exit("Wireshark not found; pass --wireshark \"C:\\path\\Wireshark.exe\"")
        p = subprocess.Popen([exe, "-k", "-i", "-"], stdin=subprocess.PIPE)
        procs.append(p)
        sinks.append(p.stdin)
    if a.stdout:
        sinks.append(sys.stdout.buffer)

    def emit(b):
        for s in list(sinks):
            try:
                s.write(b)
                s.flush()
            except (BrokenPipeError, OSError):
                sinks.remove(s)  # Wireshark closed

    emit(writer.header())
    dec = Decoder()
    ser = serial.Serial(a.port, a.baud, timeout=0.1)
    n_pkt = 0
    try:
        while True:
            chunk = ser.read(65536)
            if not chunk:
                continue
            for e in dec.feed(chunk):
                if e[0] == "pkt":
                    n_pkt += 1
                    emit(writer.packet(*e[1:]))
                elif not a.no_text:
                    s = e[1] if e[0] == "text" else e[1].decode("utf-8", "replace")
                    if e[0] == "text":
                        print(s, file=text_out, flush=True)
                    else:
                        text_out.write(s)
                        text_out.flush()
    except KeyboardInterrupt:
        pass
    finally:
        ser.close()
        for s in sinks:
            if s is not sys.stdout.buffer:
                try:
                    s.close()
                except OSError:
                    pass
        print(f"\n{n_pkt} packets, {dec.crc_errors} CRC errors", file=sys.stderr)


if __name__ == "__main__":
    main()
