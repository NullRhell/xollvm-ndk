import importlib.util
import unittest
from pathlib import Path

MODULE = Path(__file__).with_name("binary_watermark.py")
SPEC = importlib.util.spec_from_file_location("binary_watermark", MODULE)
wm = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(wm)


class BinaryWatermarkTests(unittest.TestCase):
    def test_round_trip(self):
        source = {"format": "xollvm-watermark", "watermark_id": "ci-smoke", "project": "xOLLVM"}
        self.assertEqual(wm.decode_payload(wm.encode_payload(source)), source)

    def test_rejects_bad_magic(self):
        with self.assertRaises(ValueError):
            wm.decode_payload(b"NOPE" + b"\x01\x00\x00\x00\x00\x00")

    def test_rejects_truncated_payload(self):
        with self.assertRaises(ValueError):
            wm.decode_payload(b"XOLW")


if __name__ == "__main__":
    unittest.main()
