"""HomePanel/lancap_proto.cpp against a Python version of the LANcap link (as LANcap/ebyte/events/crypto.c and
tests/fake_pad.py, fake_viewer.py build it): frames, commands, handshake, keys, video records, and the panel's
handling of bad input (wrong sequence, forged tag, bad hex, too long, not printable, TCP chunks of any size).

Builds tools/lancap_proto_test.cpp with g++ (WSL on Windows); skipped when no g++ is there.
  py -3 -m unittest tools.test_lancap_proto     (or with the others: py -3 -m unittest discover -s tools -p "test_*.py")
"""
import hashlib
import hmac
import os
import random
import shutil
import struct
import subprocess
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
H = lambda k, d: hmac.new(k, d, hashlib.sha256).digest()


def wsl_path(p):
    p = os.path.abspath(p)
    return '/mnt/' + p[0].lower() + p[2:].replace('\\', '/') if os.name == 'nt' else p


def compiler():
    if shutil.which('g++'):
        return []
    if os.name == 'nt' and shutil.which('wsl'):
        r = subprocess.run(['wsl', '-e', 'sh', '-c', 'command -v g++'], capture_output=True, text=True)
        if r.returncode == 0 and r.stdout.strip():
            return ['wsl', '-e']
    return None


# ---- the LANcap side (reference) ----
def kxor(k, prefix, data):
    return b''.join(bytes(x ^ y for x, y in zip(data[b * 32:(b + 1) * 32], H(k, prefix + struct.pack('>I', b))))
                    for b in range((len(data) + 31) // 32))


def seal_line(kenc, kmac, seq, text):   # crypto.c seal_line
    pre = struct.pack('>I', seq & 0xffffffff)
    ct = kxor(kenc, pre, text)
    tag = H(kmac, b'L2P|' + pre + ct)[:16]
    return f'E|{seq}|{ct.hex()}|{tag.hex()}'


def open_command(kenc, kmac, frame):   # padlink.c: C|seq|ct|tag
    _, seq, ct, tag = frame.split('|')
    seq, ct, tag = int(seq), bytes.fromhex(ct), bytes.fromhex(tag)
    assert hmac.compare_digest(H(kmac, b'P2L|' + struct.pack('>I', seq) + ct)[:16], tag), 'bad tag'
    return seq, kxor(kenc, b'P' + struct.pack('>I', seq), ct)


def seal_video(kenc, kmac, seq, pt):   # crypto.c seal_video: head(8) ct tag
    ct = kxor(kenc, b'V' + struct.pack('>I', seq), pt) if pt else b''
    tag = H(kmac, b'VID|' + struct.pack('>I', seq) + ct)[:16]
    return struct.pack('>II', 4 + len(pt) + 16, seq) + ct + tag


class Harness:
    def __init__(self, tc):
        self.dir = tempfile.mkdtemp(prefix='lpt_')
        exe = os.path.join(self.dir, 'lancap_proto_test')
        r = subprocess.run(tc + ['g++', '-O1', '-Wall', '-Wextra', '-std=c++17', '-o', wsl_path(exe),
                                 wsl_path(os.path.join(ROOT, 'tools', 'lancap_proto_test.cpp')),
                                 wsl_path(os.path.join(ROOT, 'HomePanel', 'lancap_proto.cpp'))],
                           capture_output=True, text=True, encoding='utf-8', errors='replace')
        if r.returncode:
            raise RuntimeError('g++: ' + r.stderr)
        self.warnings = r.stderr.strip()
        self.p = subprocess.Popen(tc + [wsl_path(exe)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)

    def ask(self, line):
        self.p.stdin.write(line + '\n'); self.p.stdin.flush()
        return self.p.stdout.readline().strip()

    def close(self):
        self.p.stdin.close(); self.p.wait(10)
        shutil.rmtree(self.dir, ignore_errors=True)


class LancapProtoTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tc = compiler()
        if tc is None:
            raise unittest.SkipTest('no g++ (install it in WSL to run this test)')
        cls.h = Harness(tc)
        rnd = random.Random(7)
        cls.master = bytes(rnd.randrange(256) for _ in range(32))
        cls.kenc = bytes(rnd.randrange(256) for _ in range(32))
        cls.kmac = bytes(rnd.randrange(256) for _ in range(32))
        cls.h.ask(f'KEYS {cls.kenc.hex()} {cls.kmac.hex()} {cls.master.hex()}')

    @classmethod
    def tearDownClass(cls):
        cls.h.close()

    def test_builds_without_warnings(self):
        self.assertEqual(self.h.warnings, '')

    # ---- event lines ----
    def open(self, seq, frame):
        return self.h.ask(f'OPEN {seq} {frame}')

    def test_frames_every_length(self):
        for n in range(1, 64):   # 1..63 bytes, across the 32-byte keystream blocks
            text = bytes(0x21 + (i * 7 + n) % 94 for i in range(n))
            self.assertEqual(self.open(n, seal_line(self.kenc, self.kmac, n, text)), 'OK ' + text.hex(), n)

    def test_real_lines(self):
        for seq, text in enumerate([b'PING', b'DOOR|ring|8003', b'RES|ANSWER|OK', b'SET|loc|10.00000|20.00000',
                                    b'CAR|in|08:15|1234', b'ELEV|5|-1|1'], start=1):
            self.assertEqual(self.open(seq, seal_line(self.kenc, self.kmac, seq, text)), 'OK ' + text.hex())

    def test_wrong_sequence_drops(self):
        f = seal_line(self.kenc, self.kmac, 5, b'PING')
        self.assertEqual(self.open(4, f), 'BAD')   # replay of a later frame / gap
        self.assertEqual(self.open(6, f), 'BAD')   # replay of an earlier one
        # a frame whose number was edited: the tag covers the number
        self.assertEqual(self.open(6, f.replace('E|5|', 'E|6|')), 'BAD')

    def test_forged_or_damaged_frames_drop(self):
        f = seal_line(self.kenc, self.kmac, 3, b'DOOR|ring|8003')
        _, s, ct, tag = f.split('|')
        bad_ct = ct[:-2] + ('00' if ct[-2:] != '00' else '01')
        cases = [
            f'E|3|{bad_ct}|{tag}',                # ciphertext changed
            f'E|3|{ct}|{"0" * 32}',               # tag changed
            f'E|3|{ct}|{tag[:-2]}',               # tag short
            f'E|3|{ct}|{tag}00',                  # tag long
            f'E|3|{ct[:-1]}|{tag}',               # odd hex
            f'E|3|{ct[:-2]}zz|{tag}',             # not hex
            f'E|3||{tag}',                        # empty
            f'E||{ct}|{tag}', f'E|x3|{ct}|{tag}', f'X|3|{ct}|{tag}', f'E|3|{ct}', 'E|3', '',
            f'E|00000000003|{ct}|{tag}',          # more than 10 digits
        ]
        for c in cases:
            self.assertEqual(self.open(3, c or 'E'), 'BAD', c)
        self.assertEqual(self.open(3, seal_line(self.kenc, H(b'x', b'y'), 3, b'PING')), 'BAD')   # another session's MAC key

    def test_genuine_but_unusable_lines_are_skipped(self):
        # a newer LANcap's longer line (up to 255 verified), control characters: skipped, the link stays
        self.assertEqual(self.open(9, seal_line(self.kenc, self.kmac, 9, b'HIST|' + b'x' * 100)), 'SKIP')
        self.assertEqual(self.open(9, seal_line(self.kenc, self.kmac, 9, b'A\x01B')), 'SKIP')
        self.assertEqual(self.open(9, seal_line(self.kenc, self.kmac, 9, b'A\x7fB')), 'SKIP')
        self.assertEqual(self.open(9, seal_line(self.kenc, self.kmac, 9, b'A\tB')), 'SKIP')
        self.assertEqual(self.open(9, seal_line(self.kenc, self.kmac, 9, b'x' * 255)), 'SKIP')
        self.assertEqual(self.open(9, seal_line(self.kenc, self.kmac, 9, b'x' * 259)), 'SKIP')  # the longest a frame holds
        # longer frames do not fit the reader: reported as too long (skipped by number), never opened

    def test_utf8(self):
        # NOTICE titles and bodies come as UTF-8 fragments cut at character boundaries
        for text in ['NOTICE|T|12|0|관리사무소 공지 안내', 'NOTICE|B|7|3|é ü € 𝄞', 'NOTICE|T|1|0|한']:
            b = text.encode()
            self.assertEqual(self.open(9, seal_line(self.kenc, self.kmac, 9, b)), 'OK ' + b.hex(), text)
        for bad in [b'\xed\x95',            # cut inside a character
                    b'x\xc3',               # cut at the end
                    b'\xc0\xaf', b'\xe0\x80\xaf',   # overlong
                    b'\xed\xa0\x80',        # surrogate
                    b'\xf4\x90\x80\x80',    # beyond U+10FFFF
                    b'\x80', b'\xff', b'\xc3\x28', '한\n'.encode()]:
            self.assertEqual(self.open(9, seal_line(self.kenc, self.kmac, 9, b'N|' + bad)), 'SKIP', bad)

    # ---- commands ----
    def test_commands_open_on_the_lancap_side(self):
        for seq, text in enumerate([b'CALL|D', b'ANSWER|8003', b'OPEN', b'HANGUP', b'SET|loc|37.1|127.2', b'x' * 63], 1):
            frame = self.h.ask(f'SEAL {seq} {text.hex()}')
            self.assertEqual(open_command(self.kenc, self.kmac, frame), (seq, text))
        self.assertEqual(self.h.ask(f'SEAL 1 {(b"x" * 64).hex()}'), 'NONE')   # LANcap takes 63 at most
        self.assertEqual(self.h.ask('SEAL 1 '), 'NONE')

    # ---- handshake ----
    def test_handshake(self):
        nl, np_ = bytes(range(8)), bytes(range(8, 16))
        for video in (0, 1):
            p, l, e, m = (b'VP|', b'VL|', b'venc|', b'vmac|') if video else (b'P|', b'L|', b'enc|', b'mac|')
            self.assertEqual(self.h.ask(f'HELLO HELLO|LANcap|{nl.hex()}'), 'NL ' + nl.hex())
            self.assertEqual(self.h.ask(f'AUTH {video} {nl.hex()} {np_.hex()}'),
                             f'AUTH|{np_.hex()}|{H(self.master, p + nl + np_)[:16].hex()}')
            ok = 'OK|' + H(self.master, l + np_ + nl)[:16].hex()
            self.assertEqual(self.h.ask(f'OKV {video} {nl.hex()} {np_.hex()} {ok}'), '1')
            self.assertEqual(self.h.ask(f'OKV {video} {nl.hex()} {np_.hex()} OK|{"0" * 32}'), '0')
            self.assertEqual(self.h.ask(f'OKV {1 - video} {nl.hex()} {np_.hex()} {ok}'), '0')   # the other link's OK
            self.assertEqual(self.h.ask(f'KEYD {video} {nl.hex()} {np_.hex()}'),
                             f'{H(self.master, e + nl + np_).hex()} {H(self.master, m + nl + np_).hex()}')
        for bad in ['HELLO|LANcap|0011', 'HELLO|LANcap|zz11223344556677', 'HELLO|Other|0011223344556677',
                    'HELLO|LANcap|001122334455667788']:
            self.assertEqual(self.h.ask(f'HELLO {bad}'), 'BAD', bad)

    # ---- the stream: lines whatever the chunks ----
    def test_chunks_of_any_size(self):
        frames = [seal_line(self.kenc, self.kmac, i, t) for i, t in
                  enumerate([b'PING', b'DOOR|ring|8003', b'RES|ANSWER|OK', b'x' * 63], 1)]
        stream = ('\r\n'.join(frames) + '\r\n').encode()
        for size in (1, 2, 3, 7, 64, 173, len(stream)):   # also several lines in one chunk
            got = []
            for i in range(0, len(stream), size):
                r = self.h.ask('STREAM ' + stream[i:i + size].hex())
                if r != '-':
                    got += r.split(' ')
            self.assertEqual(got, ['L:' + f.encode().hex() for f in frames], size)

    def test_too_long_line_is_reported_once_and_the_next_line_reads(self):
        long_line = b'E|1|' + b'a' * 2000
        r = self.h.ask('STREAM ' + (long_line + b'\nPING\n').hex())
        self.assertEqual(r, 'T L:' + b'PING'.hex())

    def test_empty_lines(self):
        self.assertEqual(self.h.ask('STREAM ' + b'\n\r\n'.hex()), 'L: L:')

    # ---- video records ----
    def test_video_records(self):
        for seq, pt in enumerate([b'S8003', b'K', b'F\x01\x00\x00\x00\x00' + bytes(range(256)) * 3, b'A' + b'\x00' * 24,
                                  b'Eend'], 1):
            rec = seal_video(self.kenc, self.kmac, seq, pt)
            self.assertEqual(self.h.ask('VHEAD ' + rec[:8].hex()), f'{len(pt)} {seq}')
            self.assertEqual(self.h.ask(f'VOPEN {seq} {rec[8:].hex()}'), 'OK ' + pt.hex())
        rec = seal_video(self.kenc, self.kmac, 2, b'K')
        self.assertEqual(self.h.ask(f'VOPEN 3 {rec[8:].hex()}'), 'BAD')                          # another number
        self.assertEqual(self.h.ask(f'VOPEN 2 {(rec[8:-1] + bytes([rec[-1] ^ 1])).hex()}'), 'BAD')   # tag

    def test_video_lengths(self):
        for n, ok in [(0, False), (20, False), (21, True), (70004, True), (70005, False), (0xffffffff, False)]:
            r = self.h.ask('VHEAD ' + struct.pack('>II', n, 1).hex())
            self.assertEqual(r != 'BAD', ok, n)

    # ---- the RS485 bus through LANcap (WALLPAD_PROXY.md 7.4) ----
    @staticmethod
    def rs(body):
        x = 0
        for b in body:
            x ^= b
        return bytes(body + [x & 0x7f]).hex()

    def test_rs_pairs(self):
        q, r = self.rs([0xAE, 0x7C, 0x01, 0, 0, 0, 0]), self.rs([0xB0, 0x7C, 0x01, 0x01, 23, 21, 0xFF])   # FF as on the bus
        self.assertEqual(self.h.ask(f'RSP RS|P|{q}|{r}'), f'OK {q} {r}')
        ring = self.rs([0xA1, 0x32, 0x00])
        self.assertEqual(self.h.ask(f'RSP RS|P|{ring}|-'), f'OK {ring} -')
        clock = self.rs([0xCC, 0x01, 0x16] + [0x26, 0x12, 0x10, 0x09, 0x30, 0x00, 0x01] + [0] * 12)   # 23 bytes
        self.assertEqual(self.h.ask(f'RSP RS|P|{clock}|-'), f'OK {clock} -')
        self.assertLessEqual(len(f'RS|P|{clock}|-'), 63)
        bad = [f'RS|P|{q[:-2]}00|{r}',            # query checksum
               f'RS|P|{q}|{r[:-2]}00',            # reply checksum
               f'RS|P|{q}|{q}',                   # a reply must start with B0
               f'RS|P|{r}|-',                     # B0 is never a query
               f'RS|P|{q}', f'RS|P|{q}|{r}|x', f'RS|P||-', f'RS|P|{q[:-1]}|-', f'RS|P|zz{q[2:]}|-',
               'RS|P|ae7c|-',                     # too short
               'RS|P|' + self.rs([0xCC] + [1] * 24) + '|-',   # too long
               'RS|P|' + self.rs([0x2E, 0x7C, 0x01]) + '|-',  # no header byte
               f'RS|X|{q}|{r}']
        for b in bad:
            self.assertEqual(self.h.ask(f'RSP {b}'), 'BAD', b)

    def test_rs_status_and_results(self):
        self.assertEqual(self.h.ask('RSS RS|S|up|12345|7|1'), '3 12345 7 1')
        self.assertEqual(self.h.ask('RSS RS|S|quiet|0|0|0'), '2 0 0 0')
        self.assertEqual(self.h.ask('RSS RS|S|down|0|0|0'), '1 0 0 0')
        self.assertEqual(self.h.ask('RSS RS|S|off|0|0|0'), '0 0 0 0')
        for b in ['RS|S|upp|1|1|1', 'RS|S|up|x|1|1', 'RS|S|up|1|1|2', 'RS|S|up|1|1', 'RS|S|up|1|1|1|1', 'RS|S||1|1|1',
                  'RS|S|up|1234567890|1|1']:
            self.assertEqual(self.h.ask(f'RSS {b}'), 'BAD', b)
        self.assertEqual(self.h.ask('RSR RS|R|17|ok|b07d01'), '17 1 -')
        self.assertEqual(self.h.ask('RSR RS|R|99999999|fail|noreply'), '99999999 0 noreply')
        self.assertEqual(self.h.ask('RSR RS|R|3|fail|form'), '3 0 form')
        for b in ['RS|R|x|ok|00', 'RS|R|123456789|ok|00', 'RS|R|1|done|00', 'RS|R|1|ok', 'RS|R||ok|00', 'RS|R|1']:
            self.assertEqual(self.h.ask(f'RSR {b}'), 'BAD', b)

    def test_rs_commands(self):
        self.assertEqual(self.h.ask('RSC 1 ab7800'), 'RS|C|1|ab7800')                     # gas: body without checksum
        self.assertEqual(self.h.ask('RSC 99999999 c66e01010000000000'), 'RS|C|99999999|c66e01010000000000')   # outlet: 9 bytes
        self.assertEqual(self.h.ask('RSC 0 ab7800'), 'NONE')
        self.assertEqual(self.h.ask('RSC 100000000 ab7800'), 'NONE')
        self.assertEqual(self.h.ask('RSC 1 ab'), 'NONE')
        self.assertEqual(self.h.ask('RSC 1 2b7800'), 'NONE')                               # no header byte
        line = self.h.ask('RSC 99999999 ' + 'c6' + '01' * 22)
        self.assertLessEqual(len(line), 63)

    def test_caps(self):
        caps = 'CAPS|1|relay,video,hist,stat,anycall,energy,notice,elog,eday,rs'
        for name, has in [('rs', 1), ('relay', 1), ('eday', 1), ('r', 0), ('elo', 0), ('door2', 0), ('', 0)]:
            self.assertEqual(self.h.ask(f'CAPSHAS {caps} {name}' if name else f'CAPSHAS {caps} x'), str(has) if name else '0', name)
        self.assertEqual(self.h.ask('CAPSHAS CAPS|2|rs rs'), '0')       # another version
        self.assertEqual(self.h.ask('CAPSHAS CAPS|1|relay,rsx rs'), '0')
        self.assertEqual(self.h.ask('CAPSHAS CAPS|1|rs rs'), '1')

    def test_known_events(self):
        for t, ok in [('PING', 1), ('DOOR|idle', 1), ('RES|OPEN|SENT', 1), ('RES|HANGUP|OK', 0), ('HIST|END|0', 1),
                      ('CAPS|1|elog,eday', 1), ('ELOG|S|1|-|-|-|-|-', 1), ('ENERGY|202612|END|5', 1), ('NOTICE|END|0', 1),
                      ('STAT|5|1|-', 1), ('CALLER|8003|x', 1), ('EDAY|END|0', 1), ('PINGX', 0), ('ELEVERR', 1), ('', 0),
                      ('NOTE|x', 0), ('REC|S|ok|2|10|20000', 1), ('ELEVLAST|0|0|0', 1), ('RECX', 0),
                      ('CCTV|S|0100', 1), ('CCTVX', 0), ('OTA|S|p4|0|0', 1), ('OTAX', 0)]:
            self.assertEqual(self.h.ask('EVENT ' + t.encode().hex()), str(ok), t)


if __name__ == '__main__':
    unittest.main()
