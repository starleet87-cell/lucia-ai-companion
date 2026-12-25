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


class HonestMarkerTest(unittest.TestCase):
    """On her own events Lucia can't touch the marker: she must ask, never claim, and "yes" must mark that place."""

    def fix(self, say, offer=""):
        import lucia_bridge
        return lucia_bridge.honest_marker_line(say, offer)

    def test_claims_become_an_offer(self):
        self.assertEqual(self.fix("Pay 'n' Spray is 870 meters behind us. I marked it.", "Pay 'n' Spray"),
                         "Pay 'n' Spray is 870 meters behind us. Want me to mark it?")
        self.assertEqual(self.fix("It's a mile west. I marked it, so cut through the alleys.", "x"),
                         "It's a mile west. Cut through the alleys. Want me to mark it?")
        self.assertEqual(self.fix("The safe has code 4124, and I've marked it for you.", "x"),
                         "The safe has code 4124. Want me to mark it?")
        self.assertEqual(self.fix("Skip the Pay 'n' Spray, I cleared the marker. Nice driving."),
                         "Skip the Pay 'n' Spray. Nice driving.")
        self.assertEqual(self.fix("I marked it.", "ATM - Salton"), "Want me to mark ATM - Salton?")

    def test_honest_lines_stay(self):
        for s in ("It's close by. Want me to mark it?", "If you want, I'll mark it.", "I'll set you up.",
                  "I cleared my schedule for you."):
            self.assertEqual(self.fix(s), s)

    def event(self, text, task=None):
        import asyncio
        from types import SimpleNamespace
        from unittest import mock
        import lucia_bridge
        b = lucia_bridge.Bridge.__new__(lucia_bridge.Bridge)
        spoken, marked = [], []
        spray = {"type": "set_blip", "x": -1571, "y": -1632, "z": 0, "label": "Pay 'n' Spray - Salton"}

        async def reply(_system, _messages, **_k):
            return {"say": "Cops! The Pay 'n' Spray is behind us. I marked it.", "actions": [dict(spray)]}

        async def speak(line, **_k):
            spoken.append(line)

        async def mark(x, y, z, label):
            marked.append(label)

        async def go():
            b.lock = asyncio.Lock()
            await b.proactive(text, "high")

        b.args, b.state, b.history = SimpleNamespace(), {}, []
        b.guide = SimpleNamespace(target=None, busy_with=lambda _s: task)
        b.backend, b.speak, b.mark_and_route = SimpleNamespace(name="test", reply=reply), speak, mark
        with mock.patch.object(lucia_bridge, "log"), \
                mock.patch.object(lucia_bridge.Bridge, "companion", "Lucia"), \
                mock.patch.object(lucia_bridge.Bridge, "context_block", lambda *_a: ""):
            asyncio.run(go())
        self.assertEqual(marked, [])
        return spoken[0], getattr(b, "_offer", None)

    def test_wanted_event_offers_and_holds_the_place(self):
        for task in (None, "Antique store"):
            said, offer = self.event("Their WANTED level just rose to 2 stars (in a car).", task)
            self.assertEqual(said, "Cops! The Pay 'n' Spray is behind us. Want me to mark it?")
            self.assertEqual((offer["label"], offer["x"], offer["y"]), ("Pay 'n' Spray - Salton", -1571, -1632))

    def test_no_other_offers_during_a_task(self):
        said, offer = self.event("Their HEALTH just dropped low.", "Antique store")
        self.assertEqual(said, "Cops! The Pay 'n' Spray is behind us.")
        self.assertIsNone(offer)


class FollowUpTest(unittest.TestCase):
    """A place found by name must end in a marker on that place, also when the name only turned up online."""

    def ask(self, replies):
        import asyncio
        from types import SimpleNamespace
        from unittest import mock
        import lucia_bridge
        from atlas import Atlas
        b = lucia_bridge.Bridge.__new__(lucia_bridge.Bridge)
        prompts = []

        async def reply(_system, messages, **_k):
            prompts.append(messages[-1]["content"])
            return replies.pop(0)

        async def send(_line):
            pass

        b.state, b.last_places, b.guide = {"pos": [0, 0, 0], "fwd": [0, 1]}, [], None
        b.atlas = Atlas(helpers.make_map_data())
        b.backend, b.send, b.push = SimpleNamespace(name="test", reply=reply), send, lambda *_a, **_k: None
        with mock.patch.object(lucia_bridge, "log"):
            out = asyncio.run(b.follow_up("", [{"role": "user", "content": "q"}], replies.pop(0), "game", ""))
        return out, prompts

    @staticmethod
    def act(kind, label, say="..."):
        return {"say": say, "actions": [{"type": kind, "x": None, "y": None, "z": None, "label": label}]}

    def test_find_place_gets_coordinates(self):
        out, prompts = self.ask([self.act("find_place", "Aunties Place"), self.act("set_blip", "Auntie's Place")])
        self.assertIn("(-989,1405,0)", prompts[0])
        self.assertEqual([a["type"] for a in out["actions"]], ["set_blip"])

    def test_name_found_online_is_looked_up(self):
        out, prompts = self.ask([self.act("search_web", "rainbow roof"),
                                 self.act("find_place", "Parlor Apartments", "Elevator to the roof."),
                                 self.act("set_blip", "Parlor Apartments")])
        self.assertIn("(9000,10,0)", prompts[1])
        self.assertIn("Elevator to the roof.", prompts[1])
        self.assertEqual(out["actions"][0]["type"], "set_blip")

    def test_never_loops(self):
        out, prompts = self.ask([self.act("find_place", "x")] * 5)
        self.assertEqual((len(prompts), out["actions"]), (2, []))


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
