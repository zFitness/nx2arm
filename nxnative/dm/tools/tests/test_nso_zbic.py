import unittest
import lz4.block

try:
    import zbic
except ImportError:
    zbic = None

from nxnative.dm.tools.nso import decompress_segment

class TestNsoZbic(unittest.TestCase):
    def test_uncompressed_segment(self):
        raw = b"hello world" * 10
        self.assertEqual(decompress_segment(raw, len(raw), False, False), raw)

    def test_lz4_segment(self):
        orig = b"A" * 256 + b"B" * 256
        comp = lz4.block.compress(orig, store_size=False)
        self.assertEqual(decompress_segment(comp, len(orig), True, False), orig)

    @unittest.skipIf(zbic is None, "zbic not installed")
    def test_zbic_segment_roundtrip(self):
        if hasattr(zbic, "compress"):
            orig = b"NSO_TEXT_SEGMENT_" * 64
            comp = zbic.compress(orig)
            self.assertEqual(comp[:4], b"ZBIC")
            self.assertEqual(decompress_segment(comp, len(orig), True, True), orig)
            self.assertEqual(decompress_segment(comp, len(orig), True, False), orig)

    @unittest.skipIf(zbic is None, "zbic not installed")
    def test_zbic_invalid_payload_raises(self):
        with self.assertRaises(Exception):
            decompress_segment(b"ZBIC\x00\x00\x00\x00invalid", 16, True, True)

if __name__ == "__main__":
    unittest.main()
