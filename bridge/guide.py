"""Lucia's guide brain: done-tracking, arrival tips, multi-stop runs, heads-up alerts and car awareness.

It watches the live game state (state.json, about once a second) and turns changes into short "events" that the
bridge hands to Lucia to speak up about on her own. Everything here is bookkeeping; the words are Lucia's.
"""

from __future__ import annotations

import json
import math
import time
from pathlib import Path

from atlas import ORDERED_CATS

# places you only do once: reaching one marks it done, and done places are no longer suggested
ONE_TIME = {
    "safe", "rare car", "standout vehicle", "treasure", "doubloon", "shipwreck", "hidden package", "meteorite",
    "yellow loot box", "luxury watch", "towable atm", "unique weapon", "magazine", "collectible card", "hunting",
    "scoop container", "clothing pickups", "gang operation", "side mission", "smash 'n' grab", "kitty litter lab",
    "message in a bottle", "underwater discovery", "stunt jump", "cocaine flamingo", "comics", "easter egg",
    "wyman car", "armor spawn",
}
# worth a heads-up when you pass close by
ALERT_CATS = {"rare car", "standout vehicle", "safe", "hunting", "treasure", "gang operation", "luxury watch",
              "unique weapon", "shipwreck", "smash 'n' grab"}


def is_one_time(cat: str) -> bool:
    return cat in ONE_TIME or cat.endswith(" card")


def item_key(it: dict) -> str:
    return f"{it['s']}|{it['n']}|{round(it['x'])}|{round(it['y'])}"


class DoneStore:
    def __init__(self, path: Path):
        self.path = path
        try:
            self.d = json.loads(path.read_text(encoding="utf-8"))
        except Exception:  # noqa: BLE001
            self.d = {}
        self.d.setdefault("done", {})
        self.d.setdefault("alerts", True)

    def save(self) -> None:
        tmp = self.path.with_suffix(".tmp")
        tmp.write_text(json.dumps(self.d, indent=1), encoding="utf-8")
        tmp.replace(self.path)

    def is_done(self, it: dict) -> bool:
        return item_key(it) in self.d["done"]

    def mark(self, it: dict, done: bool = True) -> None:
        k = item_key(it)
        if done:
            self.d["done"][k] = {"n": it["n"], "c": it["c"], "at": time.time()}
        else:
            self.d["done"].pop(k, None)
        self.save()

    def recent(self, n: int = 6) -> list[dict]:
        return sorted(self.d["done"].values(), key=lambda v: -v["at"])[:n]

    def recent_keys(self, n: int = 6) -> list[tuple[str, dict]]:
        return sorted(self.d["done"].items(), key=lambda kv: -kv[1]["at"])[:n]


def dist2(a, b) -> float:
    return math.hypot(a[0] - b[0], a[1] - b[1])


class Guide:
    ARRIVE_FOOT, ARRIVE_CAR = 30.0, 60.0
    ALERT_FOOT, ALERT_CAR = 110.0, 180.0
    ALERT_GAP = 120.0  # seconds between "passing by" heads-ups
    CHAIN_IDLE = 90 * 60.0  # a chain (the portal run) counts as in progress this long after its last step

    def __init__(self, atlas, store: DoneStore, vehicle_names: dict[int, str]):
        self.atlas, self.store, self.vehicle_names = atlas, store, vehicle_names
        self.target: dict | None = None  # {label, x, y, z, item}
        self.run: list[dict] = []  # further stops after the target
        self.alerted: set[str] = set()
        self.last_alert = 0.0
        self.last_scan = 0.0
        self.prev: dict = {}
        self.max_health = 0
        self.last_wanted_alert = 0.0
        self.chain_stopped_at = 0.0  # they called the chain off (clear_blip / clear_run)

    # ---- target & runs
    def item_at(self, label: str, x: float, y: float) -> dict | None:
        """The atlas entry a marker points at: same spot (within 25 m), preferring a name match."""
        ll = (label or "").lower()
        near = [(math.hypot(it["x"] - x, it["y"] - y) - (5 if ll and it["n"].lower() == ll else 0), i)
                for i, it in enumerate(self.atlas.items) if math.hypot(it["x"] - x, it["y"] - y) < 25]
        return self.atlas.items[min(near)[1]] if near else None

    def set_target(self, label: str, x: float, y: float, z: float) -> None:
        self.target = {"label": label or "the marker", "x": x, "y": y, "z": z, "item": self.item_at(label, x, y),
                       "set_at": time.time()}

    def clear(self) -> None:
        self.target, self.run = None, []

    def stop_chain(self) -> None:
        self.chain_stopped_at = time.time()

    # ---- chains (ordered sequences like the Vice City portal: tower, substations 01-12, reactor)
    def chain_items(self, cat: str) -> list[dict]:
        return [it for it in self.atlas.items if it["c"] == cat]

    def chain_next(self, cat: str) -> dict | None:
        """The step after the furthest one done (a step undone earlier doesn't send them back), else the first
        one not done."""
        items = self.chain_items(cat)
        done = [i for i, it in enumerate(items) if self.store.is_done(it)]
        last = max(done, default=-1)
        rest = [it for it in items[last + 1:] if not self.store.is_done(it)] or \
               [it for it in items if not self.store.is_done(it)]
        return rest[0] if rest else None

    def chain_after(self, it: dict) -> dict | None:
        """The step that comes after this one (not done yet), for "next: X" while they're still on it."""
        items = self.chain_items(it["c"])
        k = item_key(it)
        idx = next((i for i, x in enumerate(items) if item_key(x) == k), -1)
        rest = [x for x in items[idx + 1:] if not self.store.is_done(x)] or \
               [x for x in items if not self.store.is_done(x) and item_key(x) != k]
        return rest[0] if rest else None

    def active_chain(self) -> dict | None:
        """The chain they're working through right now: the marker / a queued stop is a chain step, or they did a
        step in the last CHAIN_IDLE seconds (and haven't called it off). None when finished."""
        cat = None
        t = self.target
        if t and t.get("item") is not None and t["item"]["c"] in ORDERED_CATS:
            cat = t["item"]["c"]
        if cat is None:
            for s in self.run:
                it = self.item_at(s["label"], s["x"], s["y"])
                if it is not None and it["c"] in ORDERED_CATS:
                    cat = it["c"]
                    break
        if cat is None:
            since = max(time.time() - self.CHAIN_IDLE, self.chain_stopped_at)
            recent = [v for v in self.store.d["done"].values() if v.get("c") in ORDERED_CATS and v["at"] > since]
            if recent:
                cat = max(recent, key=lambda v: v["at"])["c"]
        if cat is None:
            return None
        nxt = self.chain_next(cat)
        if nxt is None:
            return None
        return {"cat": cat, "items": self.chain_items(cat), "next": nxt}

    def after_done(self, it: dict | None) -> dict | None:
        """A place was just marked done. If it's the marker they were on (or a chain step), move on: the next
        queued stop, else the next chain step, becomes the target. Returns that stop (for the bridge to mark) or
        None."""
        t = self.target
        on_target = t is not None and (t.get("arrived") or (it is not None and t.get("item") is not None
                                                           and item_key(it) == item_key(t["item"])))
        chain_step = it is not None and it["c"] in ORDERED_CATS
        if not on_target and not chain_step:
            return None
        nxt = self.run.pop(0) if (on_target and self.run) else None
        if nxt is None and (chain_step or (t and t.get("item") is not None and t["item"]["c"] in ORDERED_CATS)):
            cat = it["c"] if chain_step else t["item"]["c"]
            c = self.chain_next(cat)
            if c is not None:
                nxt = {"label": c["n"], "x": c["x"], "y": c["y"], "z": c["z"]}
                self.run = []  # the chain decides the order from here
        if nxt is None:
            if on_target:
                self.target = None
            return None
        self.target = {"label": nxt["label"], "x": nxt["x"], "y": nxt["y"], "z": nxt["z"],
                       "item": self.item_at(nxt["label"], nxt["x"], nxt["y"]), "in_run": True, "set_at": time.time()}
        return nxt

    def busy_with(self, st: dict) -> str | None:
        """The task the player has already agreed to (Lucia's marker / run, or a destination they set on their own
        map), or None. While there is one, Lucia doesn't pitch new places or tasks on her own."""
        if self.target:
            return self.target["label"]
        if self.run:
            return self.run[0]["label"]
        ch = self.active_chain()
        if ch:
            return f"the {ch['cat']} run (next step: {ch['next']['n']})"
        if st.get("waypoint"):
            return "the destination they set on their map"
        return None

    def queue(self, label: str, x: float, y: float, z: float) -> None:
        stops = self.run + ([self.target] if self.target else [])
        if any(dist2((s["x"], s["y"]), (x, y)) < 30 for s in stops):
            return  # already on the run (she re-queued the rest of it)
        if len(self.run) < 8:
            self.run.append({"label": label or "next stop", "x": x, "y": y, "z": z})

    # ---- done marking by name (Lucia's mark_done / not_done actions)
    def mark_by_label(self, label: str, pos, done: bool = True) -> dict | None:
        it = None
        if self.target and self.target.get("item") and (not label or label.lower() in self.target["label"].lower()):
            it = self.target["item"]
        if it is None:
            it = self.atlas.nearest_named(label, pos) if label else None
        if it is None and pos is not None:  # "done" with no name: the nearest one-time place within 60 m
            near = [i for i in self.atlas.items if is_one_time(i["c"]) and dist2(pos, (i["x"], i["y"])) < 60]
            it = min(near, key=lambda i: dist2(pos, (i["x"], i["y"]))) if near else None
        if it is not None:
            self.store.mark(it, done)
        return it

    def vehicle_name(self, model_hex: str | None) -> str | None:
        try:
            v = int(model_hex or "0", 16)
        except ValueError:
            return None
        return self.vehicle_names.get(v) if v else None

    # ---- the watcher: returns [(priority, event text, extra)] for the bridge to voice
    def on_state(self, st: dict, on_mission: bool) -> list[tuple[str, str, dict]]:
        ev: list[tuple[str, str, dict]] = []
        pos = st.get("pos")
        if not pos or st.get("paused"):
            self.prev = st
            return ev
        now = time.time()
        in_car = bool(st.get("in_vehicle"))

        # arrival at Lucia's marker (and the next stop of a run)
        t = self.target
        radius = self.ARRIVE_CAR if in_car else self.ARRIVE_FOOT
        if t and not t.get("armed"):
            # arrival only counts once they've been away from it (a marker set right next to them isn't an arrival)
            # or after 25 s (they walked over to something close by)
            if dist2(pos, (t["x"], t["y"])) > radius + 15 or time.time() - t.get("set_at", 0) > 25:
                t["armed"] = True
        # the GPS route vanished while they're still far from it. The game also clears it on its own (dying, some
        # activities), so put it back once; if it goes again, they removed it themselves: drop the task.
        if t and not t.get("arrived"):
            if st.get("waypoint"):
                t["wp_seen"] = True
                t.pop("wp_gone", None)
            elif t.get("wp_seen") and dist2(pos, (t["x"], t["y"])) > 150:
                t.setdefault("wp_gone", now)
                if not t.get("rerouted") and now - t["wp_gone"] > 6:
                    t["rerouted"], t["wp_seen"] = True, False
                    t.pop("wp_gone", None)
                    ev.append(("reroute", f"route to {t['label']} vanished: putting it back",
                               {"x": t["x"], "y": t["y"], "z": t["z"], "label": t["label"]}))
                elif t.get("rerouted") and now - t["wp_gone"] > 15:
                    self.clear()
                    t = None
                    ev.append(("info", "task dropped: the player removed the route", {}))
        if t and t.get("armed") and not t.get("arrived") and dist2(pos, (t["x"], t["y"])) < radius:
            it = t.get("item")
            if it is not None and is_one_time(it["c"]):
                self.store.mark(it)
            desc = f" ({it['c']}; {it['d'][:500]})" if it is not None and it.get("d") else \
                (f" ({it['c']})" if it is not None else "")
            text = f"The player just ARRIVED at your marker: {t['label']}{desc}."
            chain = it is not None and it["c"] in ORDERED_CATS
            if self.run or t.get("in_run") or chain:
                # a run / chain step: the marker stays on this spot until they say they've done it (it used to jump
                # to the next stop on arrival, and they lost the spot they were still looking for)
                t["arrived"] = True
                if self.run:
                    after = f" the next queued stop ({self.run[0]['label']}) gets marked automatically"
                elif chain:
                    c = self.chain_after(it)
                    after = (f" the next step ({c['n']}) gets marked automatically" if c is not None
                             else " that's the end of the chain")
                else:
                    after = " that was the last stop of the run"
                text += (" Your marker stays right here until they tell you they've done it; then use mark_done and"
                         + after + ". Help them with this step now.")
            else:
                self.target = None
            ev.append(("high", text, {}))

        # wanted level / health
        w, pw = int(st.get("wanted") or 0), int(self.prev.get("wanted") or 0)
        if w > pw and w >= 1 and now - self.last_wanted_alert > 40:
            self.last_wanted_alert = now
            ev.append(("high", f"Their WANTED level just rose to {w} star{'s' if w > 1 else ''}"
                               f"{' (in a car)' if in_car else ' (on foot)'}. Quick tactical tip; if a Pay 'n' Spray "
                               "is listed nearby and they're in a car, mention it.", {}))
        elif pw >= 1 and w == 0 and now - self.last_wanted_alert > 20:
            self.last_wanted_alert = now
            ev.append(("low", "They just LOST the cops (wanted level back to 0).", {}))
        h, ph = int(st.get("health") or 0), int(self.prev.get("health") or 0)
        self.max_health = max(self.max_health, h)
        if self.max_health and ph > 0.45 * self.max_health >= h > 0:
            ev.append(("high", f"Their HEALTH just dropped low ({h} of {self.max_health}). Short warning / advice.", {}))

        # car awareness: got into a standout / one-off
        vm, pvm = st.get("vehicle_model"), self.prev.get("vehicle_model")
        if in_car and vm and vm != pvm and vm != "00000000":
            name = self.vehicle_name(vm)
            if name:
                cars = [i for i in self.atlas.items if i["c"] in ("rare car", "standout vehicle")
                        and dist2(pos, (i["x"], i["y"])) < 120
                        and (name.lower() in i["n"].lower() or i["n"].lower() in name.lower())]
                if cars:
                    car = min(cars, key=lambda i: dist2(pos, (i["x"], i["y"])))
                    self.store.mark(car)
                    ev.append(("high", f"They just got into a {name}: that's the {car['n']} "
                                       f"({car['c']}{'; ' + car['d'][:500] if car['d'] else ''}). React briefly.", {}))

        # heads-up: passing close to something worth grabbing (free roam only, not when heading somewhere already:
        # once they've agreed on a task she stays on it until it's done)
        if (self.store.d.get("alerts", True) and not on_mission and not self.busy_with(st) and now - self.last_scan > 3
                and now - self.last_alert > self.ALERT_GAP):
            self.last_scan = now
            r = self.ALERT_CAR if in_car else self.ALERT_FOOT
            near = [i for i in self.atlas.items if i["c"] in ALERT_CATS and dist2(pos, (i["x"], i["y"])) < r
                    and item_key(i) not in self.alerted and not self.store.is_done(i)
                    and not (self.target and dist2((i["x"], i["y"]), (self.target["x"], self.target["y"])) < 30)]
            if near:
                it = min(near, key=lambda i: dist2(pos, (i["x"], i["y"])))
                self.alerted.add(item_key(it))
                self.last_alert = now
                ev.append(("low", f"They're passing close to {it['n']} [{it['c']}] at ({it['x']:.0f},{it['y']:.0f},"
                                  f"{it['z']:.0f}), {dist2(pos, (it['x'], it['y'])):.0f} m away"
                                  f"{'; ' + it['d'][:500] if it['d'] else ''}. Point it out in one short line and offer "
                                  "to mark it (don't mark it unless they say yes).", {}))
        self.prev = st
        return ev

    # ---- context for Lucia
    def context_lines(self, describe) -> list[str]:
        lines = []
        if self.target:
            t = self.target
            if t.get("arrived"):
                lines.append(f"they're AT your marker: {t['label']} ({describe(t)}); it stays until they say it's done")
            else:
                lines.append(f"you're guiding them to: {t['label']} ({describe(t)})")
        if self.run:
            lines.append("rest of the run after that: " + "; ".join(s["label"] for s in self.run))
        if self.target or self.run:
            lines.append("CURRENT TASK: they've agreed to this. Until it's done, don't suggest other places, pickups, "
                         "jobs or tasks on your own; only if they ask (then answer, but don't change the marker "
                         "unless they want to).")
        rec = self.store.recent()
        n = len(self.store.d["done"])
        lines.append(f"done list: {n} places marked done; done places are left out of the nearby lists")
        rk = self.store.recent_keys(5)
        if rk:  # with coordinates (from the key), so "that safe we did earlier" can be marked again
            parts = []
            for k, v in rk:
                xy = k.split("|")[-2:]
                parts.append(f"{v['n']} [{v['c']}] ({xy[0]},{xy[1]},0)")
            lines.append("recently done, newest first (mark one again if they need to redo it): " + "; ".join(parts))
        lines.append(f"heads-up alerts: {'on' if self.store.d.get('alerts', True) else 'off'}")
        return lines
