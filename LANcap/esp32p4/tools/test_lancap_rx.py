"""Tests for lancap_rx.py and (if a C compiler exists) main/frame.c, main/pkt_summary.c.

Run:  py -3 -m unittest discover -s LANcap/esp32p4/tools -p "test_*.py"
"""
import os
import shutil
import struct
import subprocess
import tempfile
import unittest

import lancap_rx as rx

HERE = os.path.dirname(os.path.abspath(__file__))
MAIN = os.path.join(HERE, "..", "main")


def pkt_payload(port, flags, ts, data):
    return bytes([port, flags]) + struct.pack("<qH", ts, len(data)) + data


class DecoderTest(unittest.TestCase):
    def test_crc_reference(self):
        self.assertEqual(rx.crc16(b"123456789"), 0x29B1)  # CRC-16/CCITT-FALSE check value

    def test_packet_and_text_with_garbage_and_split(self):
        stream = b"ESP-ROM boot\r\n" + rx.encode(rx.T_PKT, pkt_payload(1, 1, 42, b"\x01" * 60))
        stream += b"\xa5" + rx.encode(rx.T_TEXT, b"STAT ok")
        d = rx.Decoder()
        ev = []
        for i in range(0, len(stream), 7):  # arbitrary split
            ev += d.feed(stream[i : i + 7])
        pk = [e for e in ev if e[0] == "pkt"]
        tx = [e for e in ev if e[0] == "text"]
        raw = b"".join(e[1] for e in ev if e[0] == "raw")
        self.assertEqual(len(pk), 1)
        self.assertEqual(pk[0][1:5], (1, 1, 42, 60))
        self.assertEqual(tx[0][1], "STAT ok")
        self.assertIn(b"ESP-ROM boot", raw)

    def test_bad_crc_is_skipped(self):
        bad = bytearray(rx.encode(rx.T_TEXT, b"x" * 10))
        bad[-1] ^= 0xFF
        d = rx.Decoder()
        ev = d.feed(bytes(bad) + rx.encode(rx.T_TEXT, b"good"))
        self.assertEqual([e[1] for e in ev if e[0] == "text"], ["good"])
        self.assertEqual(d.crc_errors, 1)


class PcapngTest(unittest.TestCase):
    def walk(self, blob):
        off, types = 0, []
        while off < len(blob):
            t, n = struct.unpack_from("<II", blob, off)
            self.assertEqual(n % 4, 0)
            self.assertEqual(struct.unpack_from("<I", blob, off + n - 4)[0], n)
            types.append(t)
            off += n
        self.assertEqual(off, len(blob))
        return types

    def test_structure(self):
        w = rx.PcapngWriter(["A", "B"])
        blob = w.header() + w.packet(0, 1, 1000, 61, b"\x00" * 61) + w.packet(1, 4, 2000, 60, b"\x00" * 60)
        self.assertEqual(self.walk(blob), [0x0A0D0D0A, 1, 1, 6, 6])

    @unittest.skipUnless(shutil.which("tshark") or os.path.exists(r"C:\Program Files\Wireshark\tshark.exe"),
                         "tshark not installed")
    def test_tshark_reads_it(self):
        exe = shutil.which("tshark") or r"C:\Program Files\Wireshark\tshark.exe"
        w = rx.PcapngWriter(["A", "B"])
        frame = bytes.fromhex("ffffffffffff021122334455") + b"\x08\x06" + b"\x00" * 46
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "t.pcapng")
            with open(p, "wb") as f:
                f.write(w.header() + w.packet(0, 1, 5, len(frame), frame))
            out = subprocess.run([exe, "-r", p], capture_output=True, text=True, timeout=60)
            self.assertEqual(out.returncode, 0, out.stderr)
            self.assertIn("ARP", out.stdout)


CC = shutil.which("gcc") or shutil.which("cc")


@unittest.skipUnless(CC, "no C compiler")
class FirmwareCodeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp()
        cls.exe = os.path.join(cls.tmp, "harness")
        srcs = [os.path.join(HERE, "host", "host_harness.c"),
                os.path.join(MAIN, "frame.c"), os.path.join(MAIN, "pkt_summary.c")]
        subprocess.run([CC, "-std=c99", "-Wall", "-Wextra", "-Werror", "-I", MAIN, "-o", cls.exe] + srcs,
                       check=True)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_c_encoder_matches_python_decoder(self):
        out = os.path.join(self.tmp, "frames.bin")
        subprocess.run([self.exe, "frames", out], check=True)
        with open(out, "rb") as f:
            ev = rx.Decoder().feed(f.read())
        self.assertEqual([e[0] for e in ev], ["pkt", "text"])
        self.assertEqual(ev[0][1:5], (1, 1, 123456789, 46))
        self.assertEqual(ev[1][1], "hello text")

    def test_summaries(self):
        lines = subprocess.run([self.exe, "summary"], check=True, capture_output=True,
                               text=True).stdout.splitlines()
        self.assertEqual(lines[0], "02:11:22:33:44:55 > ff:ff:ff:ff:ff:ff IPv4 UDP "
                                   "10.0.0.2:5000 > 10.0.0.1:5001 len=4 (46 B)")
        self.assertEqual(lines[1], "02:11:22:33:44:55 > ff:ff:ff:ff:ff:ff ARP who-has "
                                   "192.168.0.1 tell 192.168.0.10 (42 B)")
        self.assertEqual(lines[2], "02:00:00:00:00:02 > 02:00:00:00:00:01 vlan=5 IPv4 TCP "
                                   "172.16.0.5:1234 > 172.16.0.9:80 [SA] len=4 (62 B)")
        self.assertEqual(lines[3], "short frame 10 B")
        self.assertEqual(len(lines[4]), 7)  # truncated safely to cap-1


if __name__ == "__main__":
    unittest.main()
