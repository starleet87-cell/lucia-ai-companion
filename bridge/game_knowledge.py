"""Lucia's game knowledge: live status from the mod + a journal built from the pause menu.

Live (every state update from the mod, ~1/s): pause state, story chapter (flow flags), running game scripts
(a mission runs as its own script; ambient free-roam scripts like `realestate` stop), weapon, weather, vehicle.

Journal (journal.json, survives restarts): facts read from the pause menu by vision while the game is paused
(current mission + chapter, objectives, money, missions/activities seen on the map or in menus, progress), and
mission names learned by pairing a mission's script hash with the name the pause menu shows.

Mission names can't be read from the game (release scripts carry only a hash), so they are LEARNED: the first
time a mission runs, Lucia learns its name from the pause menu (or the player) and recognises it from then on.
"""
from __future__ import annotations

import asyncio
import csv
import os
import json
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
from config import NAMES_DB as DB, USER

JOURNAL = USER / "journal.json"

# scripts that run as part of the story/world framework rather than a specific mission
FRAMEWORK = {"story000"}

EXTRACT_SCHEMA = {
    "type": "object",
    "properties": {
        "screen": {"type": "string", "enum": ["pause_main", "map", "brief", "progress", "character", "stats",
                                              "phone", "other_menu", "gameplay", "loading", "unknown"]},
        "chapter": {"type": ["integer", "null"]},
        "mission_name": {"type": ["string", "null"]},
        "objective": {"type": ["string", "null"]},
        "money": {"type": ["string", "null"]},
        "facts": {"type": "array", "items": {"type": "string"}},
        "map_points": {"type": "array", "items": {"type": "string"}},
    },
    "required": ["screen", "chapter", "mission_name", "objective", "money", "facts", "map_points"],
    "additionalProperties": False,
}

EXTRACT_SYSTEM = """You read screenshots of the player's GTA VI pause menu and pull out facts for their AI \
companion. Only report what is actually visible; never guess or use outside knowledge of the game.
- screen: which screen this is (pause_main = the menu with Map/Game/Store... and the current mission; map = the \
pause map; brief/progress/character/stats = those tabs; gameplay = not a menu).
- chapter / mission_name / objective: exactly as shown (null if not shown).
- money: as shown, e.g. "$17,522" (if two characters' money is shown, give both like "Jason $17,522, Lucia $19,999").
- facts: short, useful lines a companion needs: available missions or jobs and who gives them, side \
activities and their progress, recent messages, completion/progress numbers, unlocked things. Max 15, each \
under 120 characters. Copy names exactly.
- map_points: only on the map screen: notable icons and labels with their direction and rough distance from \
the player's marker (north is up), e.g. "yellow mission icon 'J' - north-east, close", "gun store icon - \
west, far". Max 12."""


OBJECTIVE_SCHEMA = {
    "type": "object",
    "properties": {
        "objective": {"type": ["string", "null"]},
        "subtitle": {"type": ["string", "null"]},
        "prompt": {"type": ["string", "null"]},
    },
    "required": ["objective", "subtitle", "prompt"],
    "additionalProperties": False,
}
OBJECTIVE_SYSTEM = """Read the on-screen game text in this GTA VI gameplay screenshot, exactly as written.
- objective: the mission instruction telling the player what to do (e.g. "Follow the animal tracks", "Go to the \
car"), usually a short line, often with a highlighted word. null if none is visible.
- subtitle: a line of spoken dialogue shown as a subtitle, if any (null if none).
- prompt: a button/help prompt like "Press L3 R3 to focus", if any (null if none).
Copy text exactly; never invent text that isn't visible."""


def joaat(s: str) -> int:
    h = 0
    for c in s.lower():
        h = (h + ord(c)) & 0xFFFFFFFF
        h = (h + (h << 10)) & 0xFFFFFFFF
        h ^= h >> 6
    h = (h + (h << 3)) & 0xFFFFFFFF
    h ^= h >> 11
    return (h + (h << 15)) & 0xFFFFFFFF


def _load_tables():
    names, weapons, vehicles = {}, {}, {}
    try:
        for r in csv.DictReader(open(DB / "script_hashes.tsv", encoding="utf-8"), delimiter="\t"):
            if r["kind"] == "i32":
                names.setdefault(int(r["value"], 16), r["name"])
        for r in csv.DictReader(open(DB / "weapons.tsv", encoding="utf-8"), delimiter="\t"):
            if r.get("joaat") and r.get("display"):
                weapons[int(r["joaat"], 16)] = r["display"]
        for r in csv.DictReader(open(DB / "vehicles.tsv", encoding="utf-8"), delimiter="\t"):
            disp = r.get("display") or r.get("model")
            vehicles[joaat(r["model"])] = disp
            if r.get("mm3_lo64"):
                vehicles[int(r["mm3_lo64"], 16) & 0xFFFFFFFF] = disp
    except OSError:
        pass
    return names, weapons, vehicles


def ago(ts: float) -> str:
    s = max(0, time.time() - ts)
    if s < 90:
        return "just now"
    if s < 3600:
        return f"{int(s // 60)} min ago"
    if s < 86400 * 2:
        return f"{int(s // 3600)} h ago"
    return f"{int(s // 86400)} days ago"


class GameKnowledge:
    def __init__(self, bridge):
        self.b = bridge
        self.names, self.weapons, self.vehicles = _load_tables()
        self.j = {"missions": {}, "ambient": [], "screens": {}, "money": None, "mission_now": None}
        try:
            self.j.update(json.loads(JOURNAL.read_text(encoding="utf-8")))
        except (OSError, json.JSONDecodeError):
            pass
        self.ambient = set(self.j.get("ambient") or [])
        self.status = {}
        self._reader = None
        self._last_sig = None
        self._obj_count = None     # last objective-hook count seen
        self._obj_task = None
        self._objhook_boot = None  # mod boot id the objective hook was armed for
        self._mic_boot = None  # mod boot id the controller mic was armed for
        self._boot_seen, self._boot_at = None, 0.0  # current mod boot id and when we first saw it
        self._ptt = None           # last controller-mic clip number seen
        self._ptt_task = None

    def save(self) -> None:
        self.j["ambient"] = sorted(self.ambient)
        JOURNAL.write_text(json.dumps(self.j, indent=1), encoding="utf-8")

    # ---- live status -------------------------------------------------------------------------------------
    def name_of(self, h: str) -> str | None:
        try:
            return self.names.get(int(h, 16))
        except ValueError:
            return None

    def on_state(self, st: dict) -> None:
        scripts = [s for s in st.get("scripts") or [] if s and s != "00000000"]
        named = {h: self.name_of(h) for h in scripts}
        freeroam = any(n == "realestate" for n in named.values())
        if freeroam:  # everything running in free roam is ambient, never a mission
            new = set(scripts) - self.ambient
            if new:
                self.ambient |= new
                self.save()
        candidates = [h for h in scripts if h not in self.ambient and named.get(h) not in FRAMEWORK
                      and not (named.get(h) or "").startswith("compound")]
        on_mission = not freeroam and bool(candidates)
        places = sorted({n for n in named.values() if n and n.startswith(("compound", "front"))})
        mission = None
        for h in candidates:
            if h in self.j["missions"]:
                mission = {"hash": h, **self.j["missions"][h]}
                break
        self.status = {"paused": bool(st.get("paused")), "chapter_done": st.get("chapter_done"),
                       "on_mission": on_mission, "candidates": candidates, "mission": mission, "places": places,
                       "weapon": st.get("weapon"), "weapon_class": st.get("weapon_class"),
                       "weather": st.get("weather"), "vehicle_model": st.get("vehicle_model")}
        if self.b.mod_boot != self._boot_seen:
            self._boot_seen, self._boot_at = self.b.mod_boot, time.time()
        # controller mic: (re)arm once per game load if the mod reports it off
        if (st.get("mic") == 0 and isinstance(oc0 := st.get("obj_count"), int) and oc0 >= 0
                and self._mic_boot != self.b.mod_boot and os.environ.get("ELEVENLABS_API_KEY")):
            self._mic_boot = self.b.mod_boot
            asyncio.create_task(self.arm_mic())
        if self.status["paused"] and (self._reader is None or self._reader.done()):
            self._reader = asyncio.create_task(self.read_pause_menu())
        # live objective: the hook counts each objective the game shows; on a new one, read it off the screen
        oc = st.get("obj_count")
        if isinstance(oc, int) and oc >= 0:
            if self._obj_count is not None and oc > self._obj_count and (self._obj_task is None or self._obj_task.done()):
                self._obj_task = asyncio.create_task(self.read_objective())
            self._obj_count = oc
        elif oc == -1 and self.b.mod_boot and self._objhook_boot != self.b.mod_boot:
            self._objhook_boot = self.b.mod_boot
            asyncio.create_task(self.arm_objective_hook())
        # controller mic: the mod saves a clip each time the player mutes again after talking
        pt = st.get("ptt")
        if isinstance(pt, int):
            if self._ptt is not None and pt > self._ptt and (self._ptt_task is None or self._ptt_task.done()):
                self._ptt_task = asyncio.create_task(self.b.controller_clip(pt))
            self._ptt = pt

    async def arm_objective_hook(self) -> None:
        """Install the objective hook for this game session (idempotent) and point the mod at its counter."""
        ok, msg = await self.b._cave_step("objhook", 20)
        addr = None
        for line in msg.splitlines():
            if "count_addr" in line:
                addr = line.split()[-1]
        if ok and addr:
            await self.b.send(f"OBJWATCH {addr}")
            self.b.log(f"objective hook armed ({addr})")
        else:
            self.b.log(f"objective hook not armed: {msg[-200:]}")
        if os.environ.get("ELEVENLABS_API_KEY"):  # controller mic needs speech-to-text
            self._mic_boot = self.b.mod_boot
            await self.arm_mic()

    async def arm_mic(self) -> None:
        ok, msg = await self.b._cave_step("micaddrs", 20)
        for line in msg.splitlines():
            if line.startswith("micaddrs: OK "):
                await self.b.send("MIC ON " + line[len("micaddrs: OK "):].strip())
                self.b.log("controller mic armed (mute button = talk)")
                return
        self.b.log(f"controller mic not armed: {msg[-160:]}")

    async def read_objective(self) -> None:
        """A new objective was just shown (it stays ~7 s): snapshot the screen and read it."""
        try:
            img = await self.b.snapshot_jpeg_b64()
            out = await self.b.backend.reply(OBJECTIVE_SYSTEM, [{"role": "user", "content": "Read the on-screen text."}],
                                             image_jpeg_b64=img, schema=OBJECTIVE_SCHEMA)
        except Exception as e:  # noqa: BLE001
            self.b.log(f"objective read failed: {e}")
            return
        now = time.time()
        if out.get("objective"):
            self.j["objective_now"] = {"text": out["objective"], "at": now,
                                       "mission": (self.status.get("mission") or {}).get("name")}
            hist = self.j.setdefault("objectives", [])
            is_new = not hist or hist[0]["text"] != out["objective"]
            hist.insert(0, {"text": out["objective"], "at": now})
            del hist[12:]
            if is_new and getattr(self.b, "life", None) is not None:
                asyncio.create_task(self.b.objective_tip(out["objective"]))
        if out.get("subtitle"):
            self.j["last_subtitle"] = {"text": out["subtitle"], "at": now}
        self.save()
        self.b.log(f"objective: {out.get('objective')!r} | subtitle: {out.get('subtitle')!r} | prompt: {out.get('prompt')!r}")

    # ---- pause-menu reader ---------------------------------------------------------------------------------
    async def read_pause_menu(self) -> None:
        """While the game stays paused, snapshot every few seconds, skip near-identical screens, extract facts."""
        await asyncio.sleep(1.5)  # let the menu settle
        reads = attempts = same = 0
        # stop when the game unpauses, the mod stops reporting (stale state: game closed or reloading), after
        # 8 reads / 14 attempts, or once the screen has stayed the same 3 times in a row. Every snapshot sends a
        # payload to the console; a whole-PS5 crash (2026-12-13 00:34) came right after a long run of snapshots
        # of an unchanged paused screen (one every ~8 s), so: few captures, backing off while nothing changes.
        while (self.status.get("paused") and reads < 8 and attempts < 14 and same < 3
               and time.time() - self.b.state_at < 120):
            attempts += 1
            try:
                img, sig = await self.b.snapshot_jpeg_b64(with_signature=True, background=True)
            except Exception as e:  # noqa: BLE001
                self.b.log(f"journal: snapshot failed: {e}")
                return
            if self._last_sig is not None and _sig_distance(sig, self._last_sig) < 6.0:
                same += 1
                await asyncio.sleep(5.0 * 2 ** same)  # 10 s, 20 s, then stop
                continue
            same = 0
            self._last_sig = sig
            reads += 1
            try:
                out = await self.b.backend.reply(EXTRACT_SYSTEM, [{"role": "user", "content":
                                                  "Extract the facts from this pause-menu screenshot."}],
                                                 image_jpeg_b64=img, schema=EXTRACT_SCHEMA)
            except Exception as e:  # noqa: BLE001
                self.b.log(f"journal: extract failed: {e}")
                return
            self.merge(out)
            await asyncio.sleep(4.0)

    def merge(self, out: dict) -> None:
        screen = out.get("screen") or "unknown"
        if screen in ("gameplay", "loading", "unknown"):
            return
        now = time.time()
        # accumulate across reads (browsing the map shows different areas/filters each time): newest first,
        # de-duplicated by text, each item with its own timestamp, at most 40 per screen
        old = self.j["screens"].get(screen) or {}

        def accumulate(key: str, new: list) -> list:
            items = [{"t": t, "at": now} for t in new if t]
            seen = {i["t"].lower() for i in items}
            for i in old.get(key) or []:
                i = i if isinstance(i, dict) else {"t": i, "at": old.get("at", now)}  # older journal format
                if i["t"].lower() not in seen:
                    items.append(i)
                    seen.add(i["t"].lower())
            return items[:40]

        entry = {"at": now, "facts": accumulate("facts", (out.get("facts") or [])[:15]),
                 "map_points": accumulate("map_points", (out.get("map_points") or [])[:12])}
        for k in ("chapter", "mission_name", "objective"):
            if out.get(k):
                entry[k] = out[k]
        self.j["screens"][screen] = entry
        if out.get("money"):
            self.j["money"] = {"text": out["money"], "at": now}
        if out.get("mission_name"):
            self.j["mission_now"] = {"name": out["mission_name"], "chapter": out.get("chapter"), "at": now,
                                     "objective": out.get("objective")}
            # learn: pair the mission name with the mission script(s) running now. Not right after a game load
            # (free-roam scripts start before `realestate` does, so they look like a mission), and not when
            # many scripts are candidates at once (the pause menu also names the NEXT story mission in free roam).
            cands = self.status.get("candidates") or []
            if time.time() - self._boot_at < 180 or len(cands) > 2:
                cands = []
            for h in cands:
                old = self.j["missions"].get(h, {}).get("name")
                if old != out["mission_name"]:
                    self.j["missions"][h] = {"name": out["mission_name"], "chapter": out.get("chapter"), "learned": now}
                    self.b.log(f"journal: learned mission script {h} = {out['mission_name']!r}")
        self.save()
        self.b.log(f"journal: read {screen}: {out.get('mission_name') or ''} {out.get('money') or ''} "
                   f"+{len(out.get('facts') or [])} facts, +{len(out.get('map_points') or [])} map points "
                   f"(now {len(entry['facts'])}/{len(entry['map_points'])})")

    # ---- context for Lucia ---------------------------------------------------------------------------------
    def context_lines(self) -> list[str]:
        s, j, lines = self.status, self.j, []
        if not s:
            return lines
        cd = s.get("chapter_done")
        if isinstance(cd, int):
            lines.append(f"story: chapter {cd} complete, so they're in chapter {cd + 1}" if cd else "story: chapter 1")
        if s.get("on_mission"):
            m = s.get("mission")
            if m:
                lines.append(f"ON A MISSION: {m['name']!r}" + (f" (chapter {m['chapter']})" if m.get("chapter") else ""))
            else:
                lines.append("ON A MISSION (not recognised yet: if they open the pause menu you'll learn its name)")
        else:
            lines.append("not on a mission (free roam)")
        if s.get("places"):
            lines.append("nearby scripted locations: " + ", ".join(s["places"]))
        try:
            w = int(s.get("weapon") or "0", 16)
        except ValueError:
            w = 0
        if w:
            cls = {1: "melee", 2: "pistol", 3: "gun"}.get(s.get("weapon_class"), "")
            lines.append(f"weapon in hand: {self.weapons.get(w) or 'unknown'}" + (f" ({cls})" if cls else ""))
        try:
            v = int(s.get("vehicle_model") or "0", 16)
        except ValueError:
            v = 0
        if v:
            lines.append(f"vehicle: {self.vehicles.get(v) or 'unknown model'}")
        if s.get("paused"):
            lines.append("game is paused (they're in a menu)")
        on = j.get("objective_now")
        if on:
            lines.append(f"CURRENT OBJECTIVE (shown on screen {ago(on['at'])}): {on['text']}")
            prev = [o["text"] for o in (j.get("objectives") or [])[1:4]]
            if prev:
                lines.append("earlier objectives: " + " <- ".join(prev))
        ls = j.get("last_subtitle")
        if ls and time.time() - ls["at"] < 600:
            lines.append(f"last subtitle seen ({ago(ls['at'])}): {ls['text']}")
        if j.get("money"):
            lines.append(f"money (from the pause menu, {ago(j['money']['at'])}): {j['money']['text']}")
        mn = j.get("mission_now")
        if mn:
            lines.append(f"last mission seen in the pause menu ({ago(mn['at'])}): {mn['name']!r}"
                         + (f", chapter {mn['chapter']}" if mn.get("chapter") else "")
                         + (f", objective: {mn['objective']}" if mn.get("objective") else ""))
        def txt(i):
            return (i["t"], ago(i["at"])) if isinstance(i, dict) else (i, "")
        for name, e in sorted(j.get("screens", {}).items(), key=lambda kv: -kv[1]["at"]):
            if e.get("facts") or e.get("map_points"):
                lines.append(f"journal - {name} screen (last read {ago(e['at'])}):")
                for f in e.get("facts", []):
                    t, a = txt(f)
                    lines.append(f"  - {t}" + (f"  [{a}]" if a else ""))
                for p in e.get("map_points", []):
                    t, a = txt(p)
                    lines.append(f"  - map: {t}" + (f"  [{a}]" if a else ""))
        known = [f"{v['name']}" for v in j.get("missions", {}).values()]
        if known:
            lines.append("missions you've recognised before: " + ", ".join(dict.fromkeys(known)))
        if not j.get("screens"):
            lines.append("journal: empty (you haven't seen their pause menu yet)")
        return lines


def _sig_distance(a: bytes, b: bytes) -> float:
    if not a or not b or len(a) != len(b):
        return 999.0
    return sum(abs(x - y) for x, y in zip(a, b)) / len(a)
