import importlib.util
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

MODULE = Path(__file__).with_name("binary_watermark.py")
SPEC = importlib.util.spec_from_file_location("binary_watermark", MODULE)
wm = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(wm)


def _compiler() -> str | None:
    for name in ("clang-21", "cc", "gcc", "clang"):
        path = shutil.which(name)
        if path:
            return path
    return None


def _objcopy() -> str | None:
    for name in ("llvm-objcopy-21", "llvm-objcopy", "objcopy"):
        path = shutil.which(name)
        if path:
            return path
    return None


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

    def test_rejects_duplicate_embed(self):
        compiler = _compiler()
        objcopy = _objcopy()
        if not compiler or not objcopy:
            self.skipTest("compiler or objcopy unavailable")

        with tempfile.TemporaryDirectory(prefix="xollvm-watermark-test-") as tmp:
            source = Path(tmp) / "fixture.c"
            binary = Path(tmp) / "fixture"
            source.write_text("int main(void) { return 0; }\n", encoding="utf-8")
            subprocess.run([compiler, str(source), "-o", str(binary)], check=True)

            metadata = {
                "format": "xollvm-watermark",
                "format_version": wm.FORMAT_VERSION,
                "project": "xOLLVM",
                "watermark_id": "unit-first",
                "project_version": "1",
            }
            wm.embed(binary, objcopy, metadata)
            self.assertEqual(wm.extract(binary, objcopy)["watermark_id"], "unit-first")
            self.assertTrue(wm.section_exists(binary, objcopy))

            with self.assertRaises(ValueError) as raised:
                wm.embed(binary, objcopy, {**metadata, "watermark_id": "duplicate"})
            self.assertIn(".xollvm", str(raised.exception))
            self.assertEqual(wm.extract(binary, objcopy)["watermark_id"], "unit-first")

            rc = wm.main(
                ["--objcopy", objcopy, "embed", str(binary), "--id", "duplicate"]
            )
            self.assertNotEqual(rc, 0)
            self.assertEqual(wm.extract(binary, objcopy)["watermark_id"], "unit-first")


if __name__ == "__main__":
    unittest.main()
