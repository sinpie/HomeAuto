"""tools/ota_pack.py: package layout, build mark and signature (with a throwaway key, never the real one)."""
import hashlib
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ota_pack  # noqa: E402


class OtaPackTest(unittest.TestCase):
    def setUp(self):
        from ecdsa import SigningKey, NIST256p
        self.key = SigningKey.generate(curve=NIST256p)
        self.app = b'\xe9' + b'x' * 3000 + b'HPBUILD:Dec  2 2026 07:08:09\0' + b'y' * 1000
        self.assets = b'HPA1' + b'\0' * 4 + struct.pack('<I', 64) + b'z' * 52

    def test_build_mark(self):
        self.assertEqual(ota_pack.build_mark(self.app), 20261202070809)
        with self.assertRaises(ValueError):
            ota_pack.build_mark(b'no mark here')

    def test_package(self):
        pkg = ota_pack.make_package(self.key, 'p4', self.app, self.assets)
        self.assertEqual(len(pkg), 256 + len(self.app) + len(self.assets))
        self.assertEqual(pkg[:8], b'HPOTA1\0\0')
        self.assertEqual(struct.unpack_from('<Q', pkg, 16)[0], 20261202070809)   # what LANcap reads
        self.assertEqual(pkg[32:64], hashlib.sha256(self.app).digest())
        self.assertEqual(pkg[96:192], bytes(96))   # no version given
        v = ota_pack.make_package(self.key, 'p4', self.app, self.assets, '1.2.3')
        self.assertEqual(ota_pack.verify(self.key.get_verifying_key(), v)['version'], '1.2.3')
        info = ota_pack.verify(self.key.get_verifying_key(), pkg)
        self.assertTrue(info['signature_ok'] and info['app_sha_ok'] and info['assets_sha_ok'])
        self.assertEqual(info['target'], 'p4')

    def test_tampered(self):
        from ecdsa import BadSignatureError
        pkg = bytearray(ota_pack.make_package(self.key, 'p4', self.app, self.assets))
        pkg[24] ^= 1   # app size in the signed part
        with self.assertRaises((BadSignatureError, ValueError)):
            ota_pack.verify(self.key.get_verifying_key(), bytes(pkg))
        pkg = bytearray(ota_pack.make_package(self.key, 'p4', self.app, self.assets))
        pkg[300] ^= 1   # app body: the signed hash no longer matches
        self.assertFalse(ota_pack.verify(self.key.get_verifying_key(), bytes(pkg))['app_sha_ok'])

    def test_public_header(self):
        h = ota_pack.public_header(self.key.get_verifying_key())
        self.assertIn('OTA_PUBLIC_KEY[65] = {0x04,', h)


if __name__ == '__main__':
    unittest.main()
