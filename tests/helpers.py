"""Shared test setup: point Lucia's data folder at a temporary place and make bridge/ importable."""
import json
import os
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
os.environ["LUCIA_HOME"] = tempfile.mkdtemp(prefix="lucia_test_home_")
sys.path.insert(0, str(ROOT / "bridge"))


def og6(x: float, y: float) -> tuple[float, float]:
    """World coordinates -> Open GTA 6 Map units (atlas.py does the reverse)."""
    return (x + 16384) / 32, (16384 - y) / 32


def make_map_data() -> Path:
    """A tiny map: three safes, an ATM and a three-step portal chain, in Open GTA 6 Map format."""
    d = Path(tempfile.mkdtemp(prefix="lucia_test_map_"))
    places = [("Safe - Stormy", "Safe", 0, 100, "Safe code: 7869."),
              ("Safe (second floor)", "Safe", 50, 0, "On the shelf."),
              ("Safe - Far Away", "Safe", 5000, 5000, ""),
              ("ATM: Capri #4", "ATM", 20, 20, ""),
              ("Badger R&D Tower", "Vice City Portal", -2650, -6030, "Start here."),
              ("LPL Substation 01 (L)", "Vice City Portal", -940, -652, "Press D."),
              ("LPL Substation 02 (iF)", "Vice City Portal", -2710, 973, "Press D.")]
    rows = []
    for n, t, x, y, desc in places:
        mx, my = og6(x, y)
        rows.append({"name": n, "type": t, "x": mx, "y": my, "description": desc})
    (d / "og6").mkdir()
    (d / "og6" / "locations.json").write_text(json.dumps(rows), encoding="utf-8")
    return d
