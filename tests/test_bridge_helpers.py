import array
import io
import os
import tempfile
import unittest
from pathlib import Path

import helpers  # noqa: F401


class EnvTest(unittest.TestCase):
    def test_env_file_parsing(self):
        import config
        f = Path(tempfile.mkdtemp()) / ".env"
        f.write_text('A_ONE=1.2.3.4   # comment\nA_TWO="quoted value"\n# A_THREE=no\nA_FOUR=\n', encoding="utf-8")
        for k in ("A_ONE", "A_TWO", "A_THREE", "A_FOUR"):
            os.environ.pop(k, None)
        config.load_env(f)
        self.assertEqual(os.environ["A_ONE"], "1.2.3.4")
        self.assertEqual(os.environ["A_TWO"], "quoted value")
        self.assertNotIn("A_THREE", os.environ)
        self.assertEqual(os.environ["A_FOUR"], "")


class AudioImageTest(unittest.TestCase):
    def test_upsample_doubles_and_interpolates(self):
        import lucia_bridge
        pcm = array.array("h", [0, 100, -100]).tobytes()
        out = array.array("h")
        out.frombytes(lucia_bridge.upsample_2x(pcm))
        self.assertEqual(list(out), [0, 50, 100, 0, -100, -100])

    def test_bmp_to_jpeg(self):
        from PIL import Image
        import lucia_bridge
        d = Path(tempfile.mkdtemp())
        Image.new("RGB", (1920, 1080), (200, 30, 30)).save(d / "s.bmp")
        jpg = lucia_bridge.bmp_to_jpeg(d / "s.bmp")
        with Image.open(io.BytesIO(jpg)) as im:
            self.assertEqual(im.format, "JPEG")
            self.assertEqual(max(im.size), 1568)


class SecretScanTest(unittest.TestCase):
    def test_repo_is_clean(self):
        import subprocess
        import sys
        if not (helpers.ROOT / ".git").exists():
            self.skipTest("not a git checkout")
        r = subprocess.run([sys.executable, str(helpers.ROOT / "scripts/scan_secrets.py")], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout)


if __name__ == "__main__":
    unittest.main()
