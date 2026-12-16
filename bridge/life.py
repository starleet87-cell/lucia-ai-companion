"""Lucia's long-term memory: what she knows about the player, their goals, the story so far, play sessions,
collection progress and tour-guide fun facts. Persisted in bridge/life.json.
"""

from __future__ import annotations

import json
import math
import re
import time
from pathlib import Path

from guide import is_one_time


def _now() -> float:
    return time.time()


def _day(ts: float) -> str:
    return time.strftime("%a %d %b %H:%M", time.localtime(ts))


def rw_short(rw: str) -> str:
    """'The Ritz-Carlton Bal Harbour, 10295 Collins Ave, Bal Harbour, FL 33154, USA' -> 'The Ritz-Carlton Bal
    Harbour (Bal Harbour, FL)'"""
    parts = [p.strip() for p in rw.split(",") if p.strip()]
    if not parts:
        return rw
    name = parts[0]
    st = next((i for i, p in enumerate(parts) if re.match(r"^[A-Z]{2}( \d{5})?$", p)), None)
    if st is not None and st >= 1:
        city = parts[st - 1]
        return f"{name} ({city}, {parts[st][:2]})" if city != name else f"{name} ({parts[st][:2]})"
    return name


class Life:
    TOUR_FOOT, TOUR_CAR = 45.0, 80.0
    TOUR_GAP = 900.0  # one fun fact per 15 minutes at most (user's choice)
    MISSION_SETTLE = 15.0  # on/off-mission must hold this long before it counts (script lists flicker while driving)

    def __init__(self, path: Path, atlas, done_store):
        self.path, self.atlas, self.done = path, atlas, done_store
        try:
            self.d = json.loads(path.read_text(encoding="utf-8"))
        except Exception:  # noqa: BLE001
            self.d = {}
        for k, v in (("facts", []), ("goals", []), ("story", []), ("story_summary", ""), ("toured", []),
                     ("sessions", []), ("fun_facts", True)):
            self.d.setdefault(k, v)
        self._toured = set(self.d["toured"])
        self.last_tour = 0.0
        self.last_tour_scan = 0.0
        self.session_boot = None
        self.prev_status: dict = {}
        self._pending: tuple | None = None  # (on_mission value, first seen) while a change settles
        self.mission_since = 0.0
        self._saved_at = 0.0

    def save(self) -> None:
        self.d["toured"] = sorted(self._toured)
        tmp = self.path.with_suffix(".tmp")
        tmp.write_text(json.dumps(self.d, indent=1), encoding="utf-8")
        tmp.replace(self.path)
        self._saved_at = _now()

    # ---- 3: what she knows about the player
    def add_fact(self, text: str) -> None:
        text = (text or "").strip()[:160]
        if not text or any(f["t"].lower() == text.lower() for f in self.d["facts"]):
            return
        self.d["facts"].insert(0, {"t": text, "at": _now()})
        del self.d["facts"][30:]
        self.save()

    def forget_fact(self, text: str) -> bool:
        t = (text or "").lower().strip()
        before = len(self.d["facts"])
        self.d["facts"] = [f for f in self.d["facts"] if t not in f["t"].lower()]
        if len(self.d["facts"]) != before:
            self.save()
            return True
        return False

    # ---- sessions (one per game load)
    def on_boot(self, boot) -> None:
        if boot is None or boot == self.session_boot:
            return
        self.session_boot = boot
        s = self.d["sessions"]
        if not s or _now() - s[-1]["end"] > 20 * 60:  # a reload within 20 min continues the same session
            s.append({"start": _now(), "end": _now()})
            del s[:-30]
        self.save()

    def tick_session(self) -> None:
        if self.d["sessions"]:
            self.d["sessions"][-1]["end"] = _now()
            if _now() - self._saved_at > 60:
                self.save()

    def last_session_lines(self) -> list[str]:
        s = self.d["sessions"]
        if len(s) < 2:
            return []
        prev = s[-2]
        done = [v["n"] for v in self.done.d["done"].values() if prev["start"] - 60 <= v["at"] <= prev["end"] + 60]
        story = [e["t"] for e in self.d["story"] if prev["start"] - 60 <= e["at"] <= prev["end"] + 60]
        mins = max(1, round((prev["end"] - prev["start"]) / 60))
        out = [f"last play session: {_day(prev['start'])}, about {mins} min"]
        if done:
            out.append("  done then: " + ", ".join(done[:10]) + (f" (+{len(done) - 10} more)" if len(done) > 10 else ""))
        if story:
            out.append("  story then: " + "; ".join(story[-5:]))
        return out

    # ---- 4: goals
    def set_goal(self, text: str, amount) -> None:
        text = (text or "").strip()[:120]
        if not text:
            return
        try:
            amt = int(float(amount)) if amount is not None else None
        except (TypeError, ValueError):
            amt = None
        self.d["goals"] = [g for g in self.d["goals"] if g["text"].lower() != text.lower()]
        self.d["goals"].insert(0, {"text": text, "amount": amt, "at": _now(), "done": None})
        del self.d["goals"][12:]
        self.save()

    def goal_state(self, text: str, done: bool | None) -> bool:
        t = (text or "").lower().strip()
        for g in self.d["goals"]:
            if t and (t in g["text"].lower() or g["text"].lower() in t):
                if done is None:
                    self.d["goals"].remove(g)
                else:
                    g["done"] = _now() if done else None
                self.save()
                return True
        return False

    # ---- 7: story memory
    def add_story(self, text: str, kind: str = "event") -> None:
        text = (text or "").strip()[:220]
        if not text:
            return
        st = self.d["story"]
        if st and st[-1]["t"] == text:
            return
        st.append({"t": text, "k": kind, "at": _now()})
        self.save()

    def story_to_summarise(self) -> list[dict]:
        """When the log grows past 60 entries, the oldest 40 are folded into the running summary."""
        return self.d["story"][:40] if len(self.d["story"]) > 60 else []

    def fold_story(self, summary: str, n: int) -> None:
        self.d["story_summary"] = summary.strip()[:1500]
        del self.d["story"][:n]
        self.save()

    def on_status(self, status: dict) -> list[tuple[str, str]]:
        """Mission / chapter transitions -> story entries. Returns [(kind, text)] for the bridge to act on."""
        ev = []
        p = self.prev_status
        # debounce: a change in on_mission only counts once it has held for MISSION_SETTLE seconds
        if p and bool(status.get("on_mission")) != bool(p.get("on_mission")):
            v = bool(status.get("on_mission"))
            if self._pending is None or self._pending[0] != v:
                self._pending = (v, _now())
                return ev
            if _now() - self._pending[1] < self.MISSION_SETTLE:
                return ev
        self._pending = None
        if p:
            name = lambda s: ((s.get("mission") or {}).get("name"))  # noqa: E731
            if status.get("on_mission") and not p.get("on_mission"):
                self.mission_since = _now()
                ev.append(("mission_start", f"Started a mission{': ' + name(status) if name(status) else ''}"))
            elif p.get("on_mission") and not status.get("on_mission"):
                ev.append(("mission_end", f"Mission ended{': ' + name(p) if name(p) else ''}"))
            elif status.get("on_mission") and name(status) and name(status) != name(p):
                ev.append(("mission_named", f"The mission is {name(status)}"))
            cd, pcd = status.get("chapter_done"), p.get("chapter_done")
            if isinstance(cd, int) and isinstance(pcd, int) and cd > pcd:
                ev.append(("chapter", f"Chapter {cd} complete"))
        self.prev_status = dict(status)
        for kind, text in ev:
            self.add_story(text, kind)
        return ev

    # ---- 1: collection progress
    def collection_lines(self) -> list[str]:
        total: dict[str, int] = {}
        for it in self.atlas.items:
            if is_one_time(it["c"]) and it["s"] == "og6":
                total[it["c"]] = total.get(it["c"], 0) + 1
        done: dict[str, int] = {}
        for v in self.done.d["done"].values():
            done[v["c"]] = done.get(v["c"], 0) + 1
        cats = sorted(total, key=lambda c: (-done.get(c, 0), -total[c]))
        rows = [f"{c} {done.get(c, 0)}/{total[c]}" for c in cats[:24]]
        return ["collection progress (done/total from the map databases): " + ", ".join(rows)]

    # ---- 2: tour-guide fun facts (text only)
    def tour_check(self, st: dict, on_mission: bool) -> str | None:
        if not self.d.get("fun_facts", True) or on_mission or st.get("paused"):
            return None
        now = _now()
        if now - self.last_tour < self.TOUR_GAP or now - self.last_tour_scan < 3:
            return None
        self.last_tour_scan = now
        pos = st.get("pos")
        if not pos:
            return None
        r = self.TOUR_CAR if st.get("in_vehicle") else self.TOUR_FOOT
        best, bd = None, r
        for it in self.atlas.items:
            if it.get("rw") and it["n"] not in self._toured:
                d = math.hypot(it["x"] - pos[0], it["y"] - pos[1])
                if d < bd:
                    best, bd = it, d
        if not best:
            return None
        self._toured.add(best["n"])
        self.last_tour = now
        self.save()
        place = best["n"].split(",")[0]
        real = rw_short(best["rw"])
        if real[:1].isdigit():  # only a street address: no business name to compare with
            return f"Fun fact: {place} is modelled on a real spot at {real.replace(' (', ', ').rstrip(')')}."
        return f"Fun fact: {place} is based on the real {real}."

    # ---- context
    def context_lines(self, question: str = "") -> list[str]:
        lines = []
        if self.d["facts"]:
            lines.append("what you know about the player (your long-term memory): "
                         + "; ".join(f["t"] for f in self.d["facts"][:20]))
        lines += self.last_session_lines()
        goals = [g for g in self.d["goals"] if not g.get("done")]
        if goals:
            lines.append("their goals: " + "; ".join(
                g["text"] + (f" (target ${g['amount']:,})" if g.get("amount") else "") + f", set {_day(g['at'])}"
                for g in goals[:6]))
        if self.d["story_summary"]:
            lines.append(f"story so far (your summary): {self.d['story_summary']}")
        if self.d["story"]:
            lines.append("story log (latest last): " + "; ".join(f"{e['t']} ({_day(e['at'])})" for e in self.d["story"][-14:]))
        if re.search(r"collect|progress|how many|complet|percent|%|tracker|left to find", question.lower()):
            lines += self.collection_lines()
        lines.append(f"fun facts (text-only tour guide): {'on' if self.d.get('fun_facts', True) else 'off'}")
        return lines
