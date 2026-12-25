"""Lucia's atlas: real GTA VI locations from community map databases, so she can name, find and mark places.

Sources (all in bridge/data, all in GTA VI world units after conversion):
  - gtadb/landmarks_vi.json   GTA VI Landmarks Data (CC BY 4.0) - https://map.gtadb.org  (buildings, shops, landmarks)
  - og6/locations.json        Map data from Open GTA 6 Map (fbritoferreira), CC BY 4.0  (activities, hunting,
                              collectibles, standout vehicles...). Stored in map units: x*32-16384, 16384-y*32.
  - gtavimap/*.json           GTAVIMap by jeanropke (data reuse allowed, credit given)  (vehicle spawn points)
"""

from __future__ import annotations

import json
import math
import re
from collections import Counter
from pathlib import Path

CREDITS = ("GTA VI Landmarks Data (CC BY 4.0) - https://map.gtadb.org; "
           "Map data from Open GTA 6 Map (fbritoferreira), CC BY 4.0; "
           "vehicle spawns from GTAVIMap by jeanropke")

GTADB_TAGS = {
    "#guns": "gun store", "#clothes": "clothes shop", "#modshop": "mod shop", "#garage": "garage",
    "#gas": "gas station", "#food": "food", "#bar": "bar", "#supermarket": "supermarket", "#hair": "hair salon",
    "#marina": "marina", "#airport": "airport", "#train": "train station", "#safehouse": "safehouse",
    "#bus": "bus stop", "#metromover": "metromover", "hotel": "hotel", "landmark": "landmark",
    "restaurant": "food", "residential": "residential", "leisure": "leisure", "government": "government",
}

# words in a question -> categories they ask about (matched as word prefixes)
SYNONYMS: list[tuple[tuple[str, ...], tuple[str, ...]]] = [
    (("hunt", "animal", "legendary", "pelt", "albino", "panther", "gator", "alligator", "deer"), ("hunting",)),
    (("fish",), ("fishing spot",)),
    (("rare", "unique", "fancy", "exotic", "standout", "supercar", "hypercar", "expensive car", "one-off"),
     ("rare car", "standout vehicle", "car spawn: super", "car spawn: hyper", "car spawn: sport",
      "car spawn: luxury", "car spawn: sport classic")),
    (("car", "vehicle", "ride", "wheels", "drive"), ("rare car", "standout vehicle", "car spawn", "car dealership",
                                                    "vehicle rental", "wyman car")),
    (("boat", "jetski", "yacht"), ("car spawn: boats", "marina")),
    (("plane", "jet", "fly"), ("car spawn: planes", "airport", "helipad")),
    (("heli", "chopper"), ("car spawn: helicopters", "helipad")),
    (("motorbike", "motorcycle", "dirtbike", "bike"), ("car spawn: motorbikes", "car spawn: bicycles")),
    (("quad", "atv"), ("car spawn: quadbikes",)),
    (("gun", "weapon", "ammo", "ammu", "rifle", "pistol", "shotgun"),
     ("ammu-nation", "gun store", "weapon pickup", "unique weapon", "shooting range", "armor spawn")),
    (("armor", "armour"), ("armor spawn",)),
    (("portal", "teleport", "warp", "old game", "gta 3", "gta 4", "gta 5", "substation", "reactor"),
     ("vice city portal",)),
    (("money", "cash", "rich", "loot", "rob", "robb", "steal", "heist", "break", "score", "hustle"),
     ("safe", "treasure", "towable atm", "gang operation", "smash 'n' grab", "luxury watch", "kitty litter lab",
      "fence", "side mission", "yellow loot box")),
    (("safe",), ("safe",)), (("treasure", "doubloon", "shipwreck"), ("treasure", "doubloon", "shipwreck")),
    (("atm",), ("atm", "towable atm")), (("bank",), ("bank",)), (("fence", "sell"), ("fence",)),
    (("gang", "compound", "lab"), ("gang operation", "gang compound", "kitty litter lab")),
    (("mission", "job", "quest", "side", "event", "activity", "something to do", "bored"),
     ("side mission", "random event", "gang operation", "race", "hunting", "stunt jump")),
    (("clothes", "clothing", "outfit", "shoe", "dress"), ("clothes shop", "clothing pickups", "shoe shop")),
    (("hair", "haircut", "barber"), ("hair salon",)), (("tattoo",), ("tattoo parlour", "magazine tattoo")),
    (("food", "eat", "hungry", "snack", "lunch", "dinner"), ("street food", "café and takeout", "food and drink",
                                                             "food", "cafe takeout")),
    (("drink", "bar", "beer"), ("bar", "nightclub")), (("club", "party", "dance"), ("nightclub", "bar")),
    (("gas", "fuel", "petrol"), ("gas station",)),
    (("spray", "respray", "paint", "repair", "fix"), ("pay 'n' spray", "mod shop")),
    (("mod", "tune", "custom", "upgrade"), ("mod shop",)),
    (("race", "racing", "street race"), ("race", "drone race", "car meet")),
    (("meet",), ("car meet",)),
    (("jump", "stunt", "parachute", "skydive", "base"), ("stunt jump", "base jump", "parachuting")),
    (("house", "home", "mansion", "property", "villa", "crib"), ("safehouse", "residential")),
    (("hotel", "motel"), ("hotel",)), (("hospital", "heal", "health", "doctor"), ("hospital",)),
    (("police", "cop"), ("police station",)), (("airport",), ("airport",)),
    (("gym", "workout"), ("gym",)), (("golf",), ("golf", "mini golf")), (("arcade",), ("arcade",)),
    (("collectible", "collect"), ("hidden package", "meteorite", "magazine", "collectible card", "treasure")),
    (("store", "shop", "buy"), ("convenience store", "supermarket", "liquor store", "electronics")),
    (("landmark", "sight", "tourist", "tour", "sightsee"), ("landmark", "waink landmark", "hotel", "leisure")),
]

# step-by-step chains: shown whole and in their order (start -> ... -> finish), never just "the 3 nearest"
ORDERED_CATS = {"vice city portal"}

# a kind of place with this few entries (the five 1010 murals) is listed whole when it's asked for by name: "the 3
# nearest" cut the very mural the player wanted, and she said she had no pin for it
SMALL_SET = 8

# Open GTA 6 Map's 1010 murals have no how-to; GTAVIMap has the hints without coordinates. Paired by the building each
# hint names (Parlor Apartments, New Quay Plaza, Piker Financial Center, the metro station), the fifth by elimination.
MURAL_HINTS = {"mural-003": "mural_1010_01", "mural-004": "mural_1010_02", "mural-005": "mural_1010_03",
               "mural-001": "mural_1010_04", "mural-002": "mural_1010_05"}

# one nearest place per category, always shown (what's around you)
AROUND = ("ammu-nation", "gun store", "clothes shop", "mod shop", "pay 'n' spray", "gas station", "hospital",
          "hunting", "rare car", "standout vehicle", "safe", "gang operation", "side mission", "race")

STOP = set("where what which with from that this there have your about near nearest closest find show take mark something anything nearby stuff thing things lets let's maybe could would should "
           "please lucia want need some good best place places around go going get give me can you the and for "
           "back like heard location think seen people post many really just tell know said also them they "
           "true read more look online which though told when will been were here it's that's "
           "again once more first next last still already done".split())


def _num(v):
    return float(v) if isinstance(v, (int, float)) else None


class Atlas:
    def __init__(self, data_dir: Path):
        self.items: list[dict] = []
        self.counts: dict[str, int] = {}
        self.model_names: dict[int, str] = {}  # vehicle model hash -> display name (GTAVIMap locale)
        self.hide = None  # optional callable(item) -> True to leave an item out of the lists (done places)
        self._load(Path(data_dir))

    def _add(self, name, cat, x, y, z=0.0, desc="", src="", rw=""):
        if not name or name.strip().startswith("?") or x is None or y is None:
            return
        it = {"n": name.strip(), "c": cat, "x": x, "y": y, "z": z or 0.0, "d": (desc or "").strip(), "s": src}
        if rw:
            it["rw"] = rw
        self.items.append(it)
        self.counts[src] = self.counts.get(src, 0) + 1

    def _load(self, d: Path):
        try:  # gtadb: {id: [name, [x, y], ..., tags, ...]}
            for v in json.loads((d / "gtadb/landmarks_vi.json").read_text(encoding="utf-8")).values():
                if len(v) < 7 or not isinstance(v[1], list) or len(v[1]) != 2:
                    continue
                tags = v[6] or []
                cat = next((GTADB_TAGS[t] for t in tags if t.startswith("#") and t in GTADB_TAGS), None) \
                    or next((GTADB_TAGS[t] for t in tags if t in GTADB_TAGS), "place")
                note = ", ".join(t for t in tags if t in ("enterable", "closed", "unconfirmed"))
                rw = v[3].strip() if isinstance(v[3], str) else ""
                if rw:
                    from life import rw_short
                    note = f"{note}; " if note else ""
                    note += f"real-world counterpart: {rw_short(rw)}"
                self._add(v[0], cat, _num(v[1][0]), _num(v[1][1]), 0.0, note, "gtadb", rw)
        except Exception as e:  # noqa: BLE001
            print(f"atlas: gtadb not loaded: {e}")
        try:
            hints = json.loads((d / "gtavimap/en.json").read_text(encoding="utf-8"))
        except (OSError, ValueError):
            hints = {}
        try:  # Open GTA 6 Map: map units -> world units
            for v in json.loads((d / "og6/locations.json").read_text(encoding="utf-8")):
                x, y = _num(v.get("x")), _num(v.get("y"))
                if x is None or y is None:
                    continue
                desc = v.get("description") or ""
                if v.get("area"):
                    desc = f"{v['area']}. {desc}" if desc else v["area"]
                how = hints.get(f"base.{MURAL_HINTS.get(v.get('id'), '')}.hint")
                if how:
                    desc = f"{desc} {how}" if desc.endswith(".") else f"{desc}. {how}"
                self._add(v.get("name"), (v.get("type") or "place").lower(), x * 32 - 16384, 16384 - y * 32, 0.0,
                          desc, "og6")
        except Exception as e:  # noqa: BLE001
            print(f"atlas: Open GTA 6 Map not loaded: {e}")
        try:  # GTAVIMap vehicle spawns (x, y, z world units); model names from its English locale
            loc = json.loads((d / "gtavimap/en.json").read_text(encoding="utf-8"))
            for k, v in loc.items():
                if k.startswith("base.native_vehicle_model_") and k.endswith(".name") and isinstance(v, str):
                    try:
                        self.model_names[int(k[len("base.native_vehicle_model_"):-len(".name")], 16)] = v
                    except ValueError:
                        pass
            for g in json.loads((d / "gtavimap/native-vehicle-spawns.json").read_text(encoding="utf-8")):
                name = loc.get(f"base.{g['key']}.name") or loc.get(f"{g['key']}.name")
                if not name:
                    continue
                grp = g.get("group", "").replace("native_vehicle_", "").replace("cars_", "").replace("_", " ")
                cat = "rare car" if grp == "unique" else f"car spawn: {grp}"
                for m in g.get("markers", []):
                    self._add(name, cat, _num(m.get("x")), _num(m.get("y")), _num(m.get("z")) or 0.0,
                              "one-off vehicle" if grp == "unique" else f"{grp} spawn point", "gtavimap")
        except Exception as e:  # noqa: BLE001
            print(f"atlas: GTAVIMap not loaded: {e}")

    # ---- queries
    @staticmethod
    def _dist(p, it):
        return math.hypot(it["x"] - p[0], it["y"] - p[1])

    def matched_groups(self, q: str) -> list[int]:
        ql = q.lower()
        words = re.findall(r"[a-z0-9'-]+", ql)
        out = []
        for gi, (keys, _cs) in enumerate(SYNONYMS):
            if any((" " in k and k in ql) or any(self._kw(w, k) for w in words) for k in keys):
                out.append(gi)
        rare, vehicle_groups = 2, set(range(3, 9))
        if rare in out and not (set(out) & vehicle_groups) and len(out) > 1:
            out.remove(rare)  # "hunt something rare" is about animals, not cars
        return out

    @staticmethod
    def _kw(w: str, k: str) -> bool:
        # short keys must match whole words ("car" not "cards", "gun" not "gunther"); longer ones as prefixes
        return w in (k, k + "s", k + "es") if len(k) <= 3 else w.startswith(k)

    def cat_words(self, q: str) -> set[str]:
        """Question words that name a category ("meteorites", "cards"), so they aren't also used as name words."""
        qw = {w for w in re.findall(r"[a-z]+", q.lower()) if len(w) >= 4 and w not in STOP}
        out = set()
        for c in self.all_cats():
            cw = {x.rstrip("s") for x in re.findall(r"[a-z]+", c) if len(x) >= 4}
            out |= {w for w in qw if w.rstrip("s") in cw}
        return out

    def categories_for(self, q: str) -> set[str]:
        groups = self.matched_groups(q)
        cats = {c.lower() for gi in groups for c in SYNONYMS[gi][1]}
        # any category named in the question ("meteorites", "cards", "hidden packages", "doubloons"...)
        qw = {w.rstrip("s") for w in re.findall(r"[a-z]+", q.lower()) if len(w) >= 4 and w not in STOP}
        for c in self.all_cats():
            if qw & {w.rstrip("s") for w in re.findall(r"[a-z]+", c) if len(w) >= 4}:
                cats.add(c)
        if 2 in groups:
            cats.discard("car spawn")  # rare/fancy: only one-offs, standouts and the high-end spawn classes
        return cats

    def all_cats(self) -> set[str]:
        if not hasattr(self, "_cats"):
            self._cats = {it["c"] for it in self.items}
        return self._cats

    def _cat_match(self, item_cat: str, cats: set[str]) -> bool:
        return item_cat in cats or ("car spawn" in cats and item_cat.startswith("car spawn:"))

    def search(self, q: str, pos, limit: int = 8) -> list[dict]:
        """Places the question asks about: by category words and by name words, nearest first."""
        cats = self.categories_for(q)
        keyw = {k for gi in self.matched_groups(q) for k in SYNONYMS[gi][0]}
        keyw |= {w for k in keyw if " " in k and k in q.lower() for w in k.split()}  # "old game" -> not "game"
        cw = self.cat_words(q)
        words = [w for w in re.findall(r"[a-z0-9'&-]+", q.lower())
                 if len(w) >= 4 and w not in STOP and w not in cw and not any(self._kw(w, k) for k in keyw)]
        named, by_cat = [], []
        for it in self.items:
            nl = it["n"].lower()
            if words and sum(w in nl for w in words) >= max(1, min(2, len(words))):
                named.append(it)  # asked for by name: listed even if done (the bridge tags it)
            elif self.hide and self.hide(it):
                continue
            elif cats and self._cat_match(it["c"], cats):
                by_cat.append(it)
        named.sort(key=lambda it: self._dist(pos, it))
        if any(it["c"] in ORDERED_CATS for it in named + by_cat):  # the whole chain, in atlas (= chain) order
            cs = {it["c"] for it in named + by_cat if it["c"] in ORDERED_CATS}
            chain = [it for it in self.items if it["c"] in cs and not (self.hide and self.hide(it))]
        else:
            chain = []
        named = [it for it in named if it["c"] not in ORDERED_CATS]
        by_cat = [it for it in by_cat if it["c"] not in ORDERED_CATS]
        by_cat.sort(key=lambda it: self._dist(pos, it))
        if chain:
            return chain + [it for it in named[:3] if it not in chain]
        out, per = [], {}
        whole = self.small_sets(q)
        for it in named[:4] + by_cat:
            key = it["c"].split(":")[0]
            if per.get(key, 0) >= (SMALL_SET if it["c"] in whole else 3) or any(o["n"] == it["n"] and abs(o["x"] - it["x"]) < 30 for o in out):
                continue
            per[key] = per.get(key, 0) + 1
            out.append(it)
            if len(out) >= limit:
                break
        return out

    def small_sets(self, q: str) -> set[str]:
        """Categories named in the question that have only a few places in all."""
        if not hasattr(self, "_cat_n"):
            self._cat_n = Counter(it["c"] for it in self.items)
        qw = {w.rstrip("s") for w in re.findall(r"[a-z]+", q.lower()) if len(w) >= 4 and w not in STOP}
        return {c for c, n in self._cat_n.items()
                if n <= SMALL_SET and qw & {w.rstrip("s") for w in re.findall(r"[a-z]+", c) if len(w) >= 4}}

    @staticmethod
    def _name_words(text: str) -> set[str]:
        words = re.findall(r"[a-z0-9&]+", text.lower().replace("'s", "").replace("'", ""))
        return {w.rstrip("s") if len(w) > 3 else w for w in words if len(w) >= 3 and w not in STOP}

    def lookup(self, name: str, pos, limit: int = 6) -> list[dict]:
        """Places by name, best match first (search() goes by kind and distance). Rare words count most, so
        "1010 mural Loophole Architecture Vice City" finds that mural, not everything in Vice City."""
        if not hasattr(self, "_names"):
            self._names = [self._name_words(it["n"]) for it in self.items]
            self._df = Counter(w for ws in self._names for w in ws)
        want = {w for w in self._name_words(name) if w in self._df}
        if not want:
            return []
        weight = {w: math.log(1 + len(self.items) / self._df[w]) for w in want}
        scored = [(sum(weight[w] for w in ws & want), it) for ws, it in zip(self._names, self.items) if ws & want]
        top = max(s for s, _ in scored)
        scored = [(s, it) for s, it in scored if s >= 0.6 * top]
        scored.sort(key=lambda si: (-si[0], self._dist(pos, si[1])))
        out, per = [], Counter()
        for _s, it in scored:
            if per[it["n"]] < 2:
                per[it["n"]] += 1
                out.append(it)
            if len(out) >= limit:
                break
        return out

    def around(self, pos) -> list[dict]:
        best: dict[str, dict] = {}
        for it in self.items:
            if it["c"] in AROUND and not (self.hide and self.hide(it)):
                b = best.get(it["c"])
                if b is None or self._dist(pos, it) < self._dist(pos, b):
                    best[it["c"]] = it
        return sorted(best.values(), key=lambda it: self._dist(pos, it))

    def nearest_named(self, label: str, pos) -> dict | None:
        """The listed place a marker label refers to (exact name first, then containment), nearest first."""
        ll = (label or "").lower().strip()
        if not ll:
            return None
        hits = [it for it in self.items if it["n"].lower() == ll] or \
               [it for it in self.items if ll in it["n"].lower() or it["n"].lower() in ll]
        return min(hits, key=lambda it: self._dist(pos, it)) if hits else None


def fmt(it: dict, d: dict) -> str:
    miles = d["distance_m"] / 1609.34
    dist = f"{d['distance_m']} m" if d["distance_m"] < 1000 else f"{miles:.1f} mi"
    note = f"; {it['d'][:500]}" if it["d"] else ""  # whole note (longest is ~460): a cut one lost codes/steps
    return (f"  - {it['n']} [{it['c']}] ({it['x']:.0f},{it['y']:.0f},{it['z']:.0f}) -> {dist} {d['compass']}, "
            f"{d['relative_to_facing']}{note}")
