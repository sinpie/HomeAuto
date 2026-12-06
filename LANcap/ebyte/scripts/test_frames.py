#!/usr/bin/env python3
"""Helpers for test-bridge-netns.sh (Linux, run as root inside a network namespace).

  send <ifname>                       send test frames (LLDP, EAPOL, STP, IPv4 multicast) from <ifname>
  check <srv.pcap> <wp.pcap> <box.pcap> <srv_mac> <wp_mac>
                                      verify what the endpoints and the board capture saw
Only the standard library is used.
"""
import socket
import struct
import sys

LLDP_DST = bytes.fromhex("0180c200000e")
EAPOL_DST = bytes.fromhex("0180c2000003")
STP_DST = bytes.fromhex("0180c2000000")
MCAST_DST = bytes.fromhex("01005e010203")  # 239.1.2.3
MARK = b"LANCAP-TEST"


def mac(s):
    return bytes.fromhex(s.replace(":", ""))


def send(ifname):
    s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW)
    s.bind((ifname, 0))
    src = s.getsockname()[4][:6]
    pad = MARK + b"\0" * 40
    frames = [
        LLDP_DST + src + struct.pack("!H", 0x88CC) + pad,
        EAPOL_DST + src + struct.pack("!H", 0x888E) + pad,
        # STP BPDU (802.3 length + LLC 42 42 03)
        STP_DST + src + struct.pack("!H", 3 + len(pad)) + b"\x42\x42\x03" + pad,
        MCAST_DST + src + struct.pack("!H", 0x0800) + ipv4_udp(pad),
    ]
    for f in frames:
        s.send(f)
    print(f"sent {len(frames)} test frames from {ifname} {src.hex(':')}")


def ipv4_udp(payload):
    udp = struct.pack("!HHHH", 40000, 40000, 8 + len(payload), 0) + payload
    hdr = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(udp), 0, 0, 1, 17, 0,
                      bytes([10, 99, 0, 2]), bytes([239, 1, 2, 3]))
    csum = 0
    for i in range(0, 20, 2):
        csum += (hdr[i] << 8) | hdr[i + 1]
    csum = (csum & 0xFFFF) + (csum >> 16)
    csum = ~((csum & 0xFFFF) + (csum >> 16)) & 0xFFFF
    return hdr[:10] + struct.pack("!H", csum) + hdr[12:] + udp


def read_pcap(path):
    with open(path, "rb") as f:
        data = f.read()
    magic = struct.unpack("<I", data[:4])[0]
    if magic in (0xA1B2C3D4, 0xA1B23C4D):
        e = "<"
    elif magic in (0xD4C3B2A1, 0x4D3CB2A1):
        e = ">"
    else:
        raise SystemExit(f"{path}: not a pcap file")
    linktype = struct.unpack(e + "I", data[20:24])[0]
    if linktype != 1:
        raise SystemExit(f"{path}: link type {linktype}, expected Ethernet")
    off, out = 24, []
    while off + 16 <= len(data):
        incl = struct.unpack(e + "I", data[off + 8:off + 12])[0]
        out.append(data[off + 16:off + 16 + incl])
        off += 16 + incl
    return out


def check(srv_pcap, wp_pcap, box_pcap, srv_mac, wp_mac):
    srv, wp, box = read_pcap(srv_pcap), read_pcap(wp_pcap), read_pcap(box_pcap)
    allowed = {mac(srv_mac), mac(wp_mac)}
    fails = []

    def ok(cond, msg):
        print(("PASS " if cond else "FAIL ") + msg)
        if not cond:
            fails.append(msg)

    for name, frames in (("server side", srv), ("wallpad side", wp)):
        foreign = sorted({f[6:12].hex(":") for f in frames if f[6:12] not in allowed})
        ok(not foreign, f"{name}: every frame comes from the server or the wallpad"
           + (f" (foreign source MACs: {', '.join(foreign)})" if foreign else f" ({len(frames)} frames)"))

    marked = [f for f in srv if MARK in f and f[6:12] == mac(wp_mac)]
    dsts = {f[:6] for f in marked}
    ok(LLDP_DST in dsts, "LLDP from the wallpad reaches the server")
    ok(EAPOL_DST in dsts, "802.1X EAPOL from the wallpad reaches the server")
    ok(MCAST_DST in dsts, "IPv4 multicast from the wallpad reaches the server (snooping off)")
    # With STP disabled the Linux bridge floods BPDUs like normal frames.
    print("INFO STP BPDU forwarded: " + ("yes" if STP_DST in dsts else "no"))

    for name, src in (("wallpad", wp_mac), ("server", srv_mac)):
        n = sum(1 for f in box if f[6:12] == mac(src))
        ok(n > 0, f"board capture has frames from the {name} ({n})")
    foreign = sorted({f[6:12].hex(":") for f in box if f[6:12] not in allowed})
    ok(not foreign, "board capture contains only server/wallpad frames"
       + (f" (foreign: {', '.join(foreign)})" if foreign else ""))
    return 1 if fails else 0


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "send":
        send(sys.argv[2])
    elif len(sys.argv) == 7 and sys.argv[1] == "check":
        sys.exit(check(*sys.argv[2:]))
    else:
        sys.exit(__doc__)
