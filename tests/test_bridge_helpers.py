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


class MarkerTest(unittest.TestCase):
    """The mod's BLIP command crashed the game in 3 of 81 calls: markers may only use the game's own waypoint."""

    def place(self, state):
        import asyncio
        from unittest import mock
        import lucia_bridge
        b = lucia_bridge.Bridge.__new__(lucia_bridge.Bridge)
        b.state, sent = state, []

        async def send(line):
            sent.append(line)

        async def no_wait(_seconds):
            sent.append("wait")

        b.send, b.push = send, lambda *a, **k: None
        with mock.patch.object(lucia_bridge.asyncio, "sleep", no_wait), mock.patch.object(lucia_bridge, "log"):
            asyncio.run(b.mark_and_route(-989, 1405, 0, "Test place"))
        return sent

    def test_new_marker_is_only_a_waypoint(self):
        self.assertEqual(self.place({}), ["NATIVE _0x43D5F41AED047FF0 f:-989.0 f:1405.0 f:0.0 i:0"])

    def test_replacing_clears_and_waits_first(self):
        self.assertEqual(self.place({"waypoint": [1, 2, 3]}),
                         ["NATIVE SET_WAYPOINT_OFF", "CLEARBLIP", "wait",
                          "NATIVE _0x43D5F41AED047FF0 f:-989.0 f:1405.0 f:0.0 i:0"])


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
