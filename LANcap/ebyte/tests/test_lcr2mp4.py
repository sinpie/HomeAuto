"""tools/lcr2mp4.py: reading .lcr files (no ffmpeg needed).  cd tests; py -3 -m unittest test_lcr2mp4"""
import os, struct, sys, tempfile, unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "tools"))
import lcr2mp4  # noqa: E402


def lcr(recs, ms=0, flags=0, station=b"9003"):
    b = b"LCR1" + struct.pack("<IQ", 1, 1765000000) + station.ljust(16, b"\0") + struct.pack("<IIIII", ms, flags, 0, 0, 0) + bytes(12)
    for k, t, d in recs:
        b += k + struct.pack("<I", len(d))[:3] + struct.pack("<I", t) + d
    return b


class Read(unittest.TestCase):
    def file(self, b):
        f = tempfile.NamedTemporaryFile(delete=False, suffix=".lcr")
        f.write(b)
        f.close()
        self.addCleanup(os.remove, f.name)
        return f.name

    def test_whole(self):
        h, r = lcr2mp4.read_lcr(self.file(lcr([(b"F", 0, b"\1" + bytes(4) + b"\0\0\x80x"), (b"A", 30, bytes(24)), (b"B", 60, bytes(20))], ms=2000, flags=7)))
        self.assertEqual((h["id"], h["station"], h["ms"], h["flags"], h["cut"]), (1765000000, "9003", 2000, 7, False))
        self.assertEqual([x[0] for x in r], [b"F", b"A", b"B"])

    def test_cut_short(self):   # a power cut: the last record half written, the header's time not to be believed
        b = lcr([(b"A", 0, bytes(24)), (b"A", 1500, bytes(24))], ms=60000, flags=2 | 64)
        h, r = lcr2mp4.read_lcr(self.file(b[:-10]))
        self.assertTrue(h["cut"])
        self.assertEqual((len(r), h["ms"]), (1, 0))

    def test_running_flag(self):
        h, _ = lcr2mp4.read_lcr(self.file(lcr([(b"A", 0, bytes(24)), (b"A", 4000, bytes(24))], ms=10000, flags=2 | 64)))
        self.assertEqual(h["ms"], 4000)

    def test_not_a_recording(self):
        with self.assertRaises(ValueError):
            lcr2mp4.read_lcr(self.file(b"XXXX" + bytes(80)))

    def test_g723_frames(self):   # 24 (6.3k), 20 (5.3k), 4 (SID) bytes, chosen by the first byte's 2 low bits
        p = bytes([0]) + bytes(23) + bytes([1]) + bytes(19) + bytes([2, 0, 0, 0])
        self.assertEqual([len(f) for f in lcr2mp4.g723_frames(p)], [24, 20, 4])
        self.assertEqual(lcr2mp4.g723_frames(bytes([0]) + bytes(10)), [])   # a frame cut off is dropped


if __name__ == "__main__":
    unittest.main()
