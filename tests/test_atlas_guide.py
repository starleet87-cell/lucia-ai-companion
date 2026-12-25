import time
import unittest
from pathlib import Path

import helpers  # noqa: F401  (sets up paths first)
from atlas import Atlas
from guide import DoneStore, Guide, is_one_time

import tempfile


class AtlasGuideTest(unittest.TestCase):
    def setUp(self):
        self.atlas = Atlas(helpers.make_map_data())
        self.store = DoneStore(Path(tempfile.mkdtemp()) / "done.json")
        self.atlas.hide = lambda it: is_one_time(it["c"]) and self.store.is_done(it)
        self.guide = Guide(self.atlas, self.store, {})

    def test_loads_and_converts_coordinates(self):
        stormy = next(i for i in self.atlas.items if i["n"] == "Safe - Stormy")
        self.assertAlmostEqual(stormy["x"], 0, delta=1)
        self.assertAlmostEqual(stormy["y"], 100, delta=1)

    def test_search_nearest_atm(self):
        found = self.atlas.search("where's the nearest atm", [0, 0, 0])
        self.assertEqual(found[0]["n"], "ATM: Capri #4")

    def test_chain_listed_in_order(self):
        found = self.atlas.search("let's do the portal, the first one", [0, 0, 0])
        names = [i["n"] for i in found if i["c"] == "vice city portal"]
        self.assertEqual(names[0], "Badger R&D Tower")
        self.assertEqual(len(names), 3)

    def test_done_safe_hidden_from_category_but_found_by_name(self):
        stormy = next(i for i in self.atlas.items if i["n"] == "Safe - Stormy")
        self.store.mark(stormy)
        by_cat = [i["n"] for i in self.atlas.search("any safes around", [0, 0, 0])]
        self.assertNotIn("Safe - Stormy", by_cat)
        by_name = [i["n"] for i in self.atlas.search("the stormy safe again", [0, 0, 0])]
        self.assertIn("Safe - Stormy", by_name)

    def test_small_set_listed_whole_with_hint(self):
        found = [i for i in self.atlas.search("I can't find the first mural", [0, 0, 0]) if i["c"] == "1010 mural"]
        self.assertEqual(len(found), 5)  # not just the three nearest
        self.assertIn("From the Parlor Apartments roof", found[-1]["d"])

    def test_lookup_by_name(self):
        def first(q):
            return next((i["n"] for i in self.atlas.lookup(q, [0, 0, 0])), None)
        self.assertEqual(first("GTA 6 1010 mural Loophole exact location Vice City"), "1010 Mural: Loophole")
        self.assertEqual(first("Parlor Apartments"), "Parlor Apartments Rockridge, Vice City")
        self.assertEqual(first("aunties place"), "Auntie's Place, La Perle, Vice City")
        self.assertIsNone(first("Moonlight Pancake Factory"))

    def _arrive(self, x, y):
        self.guide.on_state({"pos": [x + 500, y, 0], "waypoint": [x, y, 0]}, False)
        return self.guide.on_state({"pos": [x + 5, y, 0], "waypoint": None}, False)

    def test_plain_marker_clears_on_arrival(self):
        self.guide.set_target("ATM: Capri #4", 20, 20, 0)
        ev = self._arrive(20, 20)
        self.assertEqual(ev[0][0], "high")
        self.assertIsNone(self.guide.target)

    def test_chain_step_held_until_done_then_next(self):
        tower = next(i for i in self.atlas.items if i["n"] == "Badger R&D Tower")
        self.guide.set_target(tower["n"], tower["x"], tower["y"], 0)
        ev = self._arrive(tower["x"], tower["y"])
        self.assertIn("stays right here", ev[0][1])
        self.assertTrue(self.guide.target["arrived"])
        self.assertEqual(self.guide.busy_with({}), "Badger R&D Tower")  # still on it
        it = self.guide.mark_by_label("", [tower["x"], tower["y"]], True)
        nxt = self.guide.after_done(it)
        self.assertEqual(nxt["label"], "LPL Substation 01 (L)")
        self.assertEqual(self.guide.active_chain()["next"]["n"], "LPL Substation 01 (L)")

    def test_route_put_back_once_then_dropped(self):
        self.guide.set_target("ATM: Capri #4", 2000, 2000, 0)
        self.guide.on_state({"pos": [0, 0, 0], "waypoint": [1, 1, 1]}, False)
        self.guide.target["wp_gone"] = time.time() - 7
        ev = self.guide.on_state({"pos": [0, 0, 0], "waypoint": None}, False)
        self.assertEqual([e[0] for e in ev], ["reroute"])
        self.guide.on_state({"pos": [0, 0, 0], "waypoint": [1, 1, 1]}, False)
        self.guide.on_state({"pos": [0, 0, 0], "waypoint": None}, False)
        self.guide.target["wp_gone"] = time.time() - 16
        ev = self.guide.on_state({"pos": [0, 0, 0], "waypoint": None}, False)
        self.assertIn("info", [e[0] for e in ev])  # dropped (free roam again: a heads-up may follow)
        self.assertIsNone(self.guide.target)

    def test_queue_skips_duplicates(self):
        self.guide.set_target("A", 0, 0, 0)
        self.guide.queue("B", 900, 900, 0)
        self.guide.queue("B again", 905, 900, 0)
        self.assertEqual(len(self.guide.run), 1)


if __name__ == "__main__":
    unittest.main()
