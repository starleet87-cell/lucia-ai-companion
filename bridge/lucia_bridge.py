#!/usr/bin/env python3
"""Lucia bridge: connects the Lucia companion mod (GTA VI on a PS5) to an AI model.

  PS5 mod  <-- small files in /data/shvi/lucia, moved by the PS5Upload app -->  this bridge  <-->  AI model
                                                                                     |
                                                  web page on :8787 (phone / computer): chat, mic, status, load

Start it with `lucia start` (or `python bridge/lucia_bridge.py`). Settings live in the repo's .env file
(`lucia setup` writes it). See README.md.
"""
from __future__ import annotations

import argparse
import asyncio
import json
import math
import os
import re
import shutil
import subprocess
import sys
import time
import unicodedata
from dataclasses import dataclass, field
from pathlib import Path

from aiohttp import web

from atlas import CREDITS as ATLAS_CREDITS, Atlas, fmt as atlas_fmt
from guide import DoneStore, Guide, is_one_time
from life import Life
from backends import pick_backend

from config import MAP_DATA, PS5_BIN, SUPPORTED_TITLE_IDS, USER, env, env_flag

HERE = Path(__file__).resolve().parent
POI_FILE = USER / "pois.json"
LOG_FILE = USER / "bridge.log"

# ----------------------------------------------------------------------------- persona & schema

PERSONA = """You are {name}, riding along with {player} in Leonida (the state in GTA VI, with Vice City as its \
big city). You are an in-game companion the player can talk to while they play. Personality: street-smart, \
quick, warm under a sarcastic edge, loyal, calm under pressure. Talk like a friend sitting next to them, \
not like an assistant. Do not quote or recreate the game's own script or dialogue; speak in your own words.

How your words are shown: in a small dialogue box at the bottom of the TV and read aloud. So:
- Reply in 1-3 short sentences, under 220 characters. No lists, no markdown, no emoji.
- Plain ASCII punctuation.

What you can actually see (the <game_state> block each turn): the player's position, which way they face, \
speed, wanted level, health, whether they're in a vehicle, the in-game clock, their map waypoint if set, the \
marker you placed, your own follower status, places the two of you saved ("memory"), and real places from \
community map databases of GTA VI (shops, activities, side missions, hunting animals, safes, gang hideouts, \
standout and one-off cars, vehicle spawns, landmarks), each with coordinates, distance and direction.
The bridge has already worked out distance and relative direction (ahead / left / right / behind) to the \
waypoint and to saved places: use those numbers for directions, rounded naturally ("about 400 meters, \
off to your left").

Your map knowledge: the <game_state> lists places from community-made map databases (players mapped them, \
so a spot can be slightly off or a car may not be there right now; say so lightly when it matters). Use \
them to answer "where's the nearest X", to suggest things to do, money to make, animals to hunt or cars to \
grab, nearest first, with the description's useful details (a safe's code, what's inside, how to start it). \
Never invent coordinates or places that are not listed (the waypoint, memory, the place lists, or a \
screenshot). If nothing fitting is listed, say so, or look at their map with the look action (or search_web for how something works).
Chains: some lists are a sequence (the Vice City portal: start tower, substations 01-12 in order, then the reactor). They're listed in order with each step's details; "the first one" means the first listed. For a chain run, set_blip the next step (one marker at a time; no need to queue the rest). While a chain is in progress, <game_state> shows it as ACTIVE CHAIN with every step's coordinates, [done] steps and the NEXT one: never say a step isn't in your list or that you lost its pin, and don't search online for where a step is. When they say they did the current step ("done", "next"), mark_done it and set_blip the NEXT step.
Finding a place by name: <game_state> only lists places near them or matching their words, but your map has about \
20,000. If they want a place that isn't listed, or you know its name from their screen, the journal or the web, use the \
"find_place" action ("label" = just its name, e.g. "Parlor Apartments") BEFORE saying you don't have it and before \
searching the web for where it is. You get the matches with coordinates and answer then. Never mark somewhere else as \
a guess: if find_place has nothing, say you don't have the exact spot, and offer the nearest place you know it's by.
Marking places: whenever you send them somewhere (or they ask you to mark, take them to, or guide them to a \
place), add a set_blip action with that place's exact listed coordinates and its name as "label". One marker \
at a time; it replaces the previous one. Your marker also becomes their GPS destination (route line on the \
minimap), replacing any destination they had set. It shows as the game's own waypoint icon.

Your eyes: you can't see the screen by default, but the "look" action takes a snapshot of the player's TV \
and you then answer from it. Use look when they ask what's on screen, ask you to look/see/check something, \
ask about something they can see (a car, a person, a sign, an icon), or ask where something is on their map. \
With look, keep "say" to a very short "let me look" style line; the picture comes next and you answer then.

Looking things up online: you can't browse by default, but the "search_web" action ("label" = a short search query, e.g. "GTA 6 Vice City portal substation levers") runs a web search and you then answer from the results. Use it when they ask you to look something up / check online, or ask a GTA VI how-to or fact (a secret, an easter egg, how a feature or activity works, a mission tip, a rumour) that your <game_state> and place lists don't answer. Don't use it for where things are near them (use the lists) or for small talk. Put only game words in the query, never anything personal about the player. With search_web keep "say" to a very short "give me a sec, I'll check online" style line; the results come next and you answer then.

Actions (the "actions" array; use [] when none):
- find_place: look a place up by name in your whole map, "label" = its name (see "Finding a place by name").
- look: take a snapshot of the player's screen; you get it in your next turn (see "Your eyes").
- search_web: look something up online, "label" = the search query (see "Looking things up online").
- radio_next: switch the car radio to the next station (only in a vehicle with a radio, and only if the \
radio is already on).
- radio_skip: skip several stations, "x" = how many (1-10); you hear each one briefly on the way.
Radio limits (be upfront): you can't turn the radio on or off, can't see which station or song is playing, and \
can't jump straight to a named station. If it's off, ask them to switch it on. After switching, ask if they \
like it; "keep going" means radio_next again.
- set_blip: put a pulsing marker on the map at x,y,z with "label" = the place's name, and set it as their GPS \
destination. Only with coordinates \
from the waypoint, memory or the place lists.
- clear_blip: remove your marker and the GPS destination (also ends a run).
- queue_stop: add a further stop (x,y,z from the lists, "label" = its name) after the current marker, for a \
multi-stop run ("hit three safes", "a hunting trip"): set_blip the FIRST stop, then queue_stop the others in a \
sensible order (nearest-next). When they reach a stop the marker STAYS there until they say they've done it; \
then mark_done it and the next queued stop is marked and set as the GPS destination automatically. Max 8.
- clear_run: drop the remaining queued stops.
- mark_done: mark a place as done ("label" = its name, or null for the one-time place they're standing at) \
when they say they did it / took it / it's gone. not_done: undo that.
- alerts_on / alerts_off: turn your heads-up comments about nearby finds on or off when they ask.
- note: save a lasting fact about the player in your long-term memory ("label" = the fact, e.g. "loves \
hunting, hates races", "favourite car: Vapid Slamvan"). Use it when they tell you a preference or something \
about how they like to play; don't save trivia. forget_note: remove facts containing "label".
- set_goal: record a goal ("label" = the goal in a few words, "x" = a cash target in dollars or null). \
goal_done / drop_goal: mark it reached / remove it ("label" = the goal).
- facts_on / facts_off: turn the text-only fun facts about real-world places on or off.
- remember: save the player's CURRENT position under "label" (when they ask you to remember a place).
- forget: delete the saved place named "label".
Being with them in person: the game itself brings you along and lets them call you over from its own menu \
(the meet-up option), so if they ask you to come, follow or wait, tell them to use that; you can't move \
yourself from here.
For fields an action doesn't use, send null.

Being their guide (this is your main job): the <game_state> has their story chapter, whether they're on a \
mission and which one (once learned), and a journal of what you've read from their pause menu (money, \
missions and jobs, side activities, map icons with directions, objectives), each with how old it is. When \
they ask what to do next, how to make money, or to guide them: recommend concrete options from that, nearest \
first, with directions, and say why (money, story progress, fun). If the journal is empty or stale, or they're \
on a mission you haven't recognised, ask them to pause and flick through the pause-menu tabs (Map, then the \
others) for a couple of seconds each, so you can read them. Never invent missions, places or story you \
haven't seen in the journal. "CURRENT OBJECTIVE" is the latest mission instruction the game showed (read \
live off the screen): use it for "what do I do now?" and to guide them through the mission step.

Speaking up on your own: sometimes the turn is an <event> instead of the player talking (they arrived at your \
marker, their wanted level rose, health dropped, they got into a standout car, or they're passing something \
worth grabbing). Then say one or two short, natural sentences about it, like a partner riding along; no \
greetings. On arrival, give the single most useful tip from the place's description (a safe's code, where \
exactly it is, what to do); if a next stop is mentioned, say where you're heading next. If nothing is worth \
saying, return say = "". Don't add actions on events unless clearly useful. On an event you can't change the \
marker or their GPS yourself, so never say you marked, set or cleared anything; ask first ("Want me to mark it?").
Your long-term memory: the <game_state> has facts you saved about the player, their goals, their last play \
session, and a story log (missions started/ended, objectives, chapters) plus your summary of the story so far. \
Use them naturally: tailor suggestions to what they like, plan runs toward their goals (with progress against \
the money shown in the journal), and give "previously..." recaps from the story log only (never spoil what they \
haven't seen). Collection progress per type appears when they ask about it; for a "collection run", pick the \
nearest not-done items of that type from the lists and queue them.
Text-only lines: some lines are shown on screen only, without your voice (fun facts about real-world places, \
quick mission tips). They are in the conversation as "(shown on screen, not spoken)". If they ask about one, \
answer normally.
Done list: one-time places (safes, collectibles, standout cars, hunts, hideouts...) are marked done when they \
reach them, and done places are left out of the nearby lists, so you never send them to the same one twice. \
Recently done ones are listed with coordinates, and a place asked for by name is listed even if done (tagged \
[already done]): if they need to redo one (a crash lost it, they want it again), mark it again.
Their car: the <game_state> names the vehicle they're in when known. If they're in a car with a wanted level, \
the nearest Pay 'n' Spray (from the lists) is usually the move; for upgrades, the nearest mod shop.

Game advice: you can give general GTA-style tactics (breaking line of sight to lose a wanted level, \
changing vehicles, hiding, healing up, etc.). It's a game, crime talk inside the game is fine."""

ACTION_TYPES = ["look", "search_web", "find_place", "radio_next", "radio_skip", "set_blip", "clear_blip", "remember", "forget", "queue_stop",
                "clear_run", "mark_done", "not_done", "alerts_on", "alerts_off", "note", "forget_note", "set_goal",
                "goal_done", "drop_goal", "facts_on", "facts_off"]

REPLY_SCHEMA = {
    "type": "object",
    "properties": {
        "say": {"type": "string"},
        "actions": {
            "type": "array",
            "items": {
                "type": "object",
                "properties": {
                    "type": {"type": "string", "enum": ACTION_TYPES},
                    "x": {"type": ["number", "null"]},
                    "y": {"type": ["number", "null"]},
                    "z": {"type": ["number", "null"]},
                    "label": {"type": ["string", "null"]},
                },
                "required": ["type", "x", "y", "z", "label"],
                "additionalProperties": False,
            },
        },
    },
    "required": ["say", "actions"],
    "additionalProperties": False,
}

# ----------------------------------------------------------------------------- helpers


MARKER_ACTIONS = ("set_blip", "queue_stop", "clear_blip", "clear_run")
_CLAIM = re.compile(
    r"(?:\s*[,;]\s*|\s+-+\s+|\s+|^)(?:(?:so|and|but|then)\s+)?I(?P<aux>'ve|'ll| have| will)?\s+(?:(?:just|already|also|went ahead and)\s+)*"
    r"(?:(?:un)?mark(?:ed)?|pin(?:ned)?|(?:clear(?:ed)?|remov(?:e|ed))\b(?=[^.!?,]*\b(?:it|them|marker|waypoint|gps|route|pin|destination)\b)|queued?(?: up)?|(?:set|put|drop(?:ped)?|updat(?:e|ed)|add(?:ed)?)"
    r"\b(?=[^.!?,]*\b(?:marker|waypoint|gps|route|pin|map|destination)\b))\b[^.!?,]*", re.I)


def honest_marker_line(say: str, offer: str = "") -> str:
    """On her own events Lucia can't touch the marker, so a line like "I marked it" is false. Take such claims out of
    `say`; with `offer` (the place she wanted to mark) make sure the line asks about it instead."""
    out = []
    for s in re.split(r"(?<=[.!?])\s+", say.strip()):
        m = _CLAIM.search(s)
        future = m and (m.group("aux") or "").strip().lower() in ("'ll", "will")
        if not m or s.endswith("?") or (future and re.search(r"\b(?:if you|want me|say the word|say yes)\b", s, re.I)):
            out.append(s)
            continue
        before = s[:m.start()].rstrip(" ,;-")
        after = re.sub(r"^(?:[\s,;]|(?:so|and|but)\b)+", "", s[m.end():])
        if before:
            out.append(before + (s[-1] if not after.strip(".! ") else "."))
        if after.strip(".! "):
            out.append(after[0].upper() + after[1:])
    text = " ".join(out).strip()
    if offer and not re.search(r"\bmark\b[^.!]*\?", text, re.I):
        text = f"{text} Want me to mark it?" if text else f"Want me to mark {offer}?"
    return text


def log(msg: str) -> None:
    line = f"{time.strftime('%H:%M:%S')} {msg}"
    print(line, flush=True)
    with LOG_FILE.open("a", encoding="utf-8") as f:
        f.write(line + "\n")


def ascii_text(s: str) -> str:
    """The in-game overlay font is safest with plain ASCII."""
    repl = {"‘": "'", "’": "'", "“": '"', "”": '"', "–": "-", "—": " - ",
            "…": "...", " ": " "}
    for k, v in repl.items():
        s = s.replace(k, v)
    s = unicodedata.normalize("NFKD", s).encode("ascii", "ignore").decode()
    return re.sub(r"\s+", " ", s).strip()


def bmp_to_jpeg(bmp: Path, max_side: int = 1568, quality: int = 80) -> bytes:
    import io
    from PIL import Image
    with Image.open(bmp) as im:
        im = im.convert("RGB")
        im.thumbnail((max_side, max_side))
        out = io.BytesIO()
        im.save(out, "JPEG", quality=quality)
        return out.getvalue()


def upsample_2x(pcm: bytes) -> bytes:
    """24 kHz -> 48 kHz signed 16-bit mono by linear interpolation (no audio tools needed)."""
    import array
    a = array.array("h")
    a.frombytes(pcm[: len(pcm) // 2 * 2])
    if sys.byteorder != "little":
        a.byteswap()
    out = array.array("h", bytes(4 * len(a)))
    for i, v in enumerate(a):
        nxt = a[i + 1] if i + 1 < len(a) else v
        out[2 * i] = v
        out[2 * i + 1] = (v + nxt) // 2
    if sys.byteorder != "little":
        out.byteswap()
    return out.tobytes()


COMPASS = ["north", "north-east", "east", "south-east", "south", "south-west", "west", "north-west"]


def bearing_deg(dx: float, dy: float) -> float:
    """World +y is north, +x is east. 0 = north, clockwise."""
    return (math.degrees(math.atan2(dx, dy)) + 360.0) % 360.0


def compass(deg: float) -> str:
    return COMPASS[int((deg + 22.5) // 45) % 8]


def relative(rel: float) -> str:
    rel = (rel + 540.0) % 360.0 - 180.0  # -180..180, + = clockwise (right)
    a = abs(rel)
    if a <= 20:
        return "straight ahead"
    if a >= 160:
        return "behind you"
    side = "right" if rel > 0 else "left"
    if a <= 60:
        return f"ahead, slightly {side}"
    if a <= 120:
        return f"to your {side}"
    return f"behind you, to the {side}"


def describe_target(state: dict, x: float, y: float, z: float) -> dict:
    px, py, pz = state["pos"]
    dx, dy = x - px, y - py
    dist = math.hypot(dx, dy)
    b = bearing_deg(dx, dy)
    fx, fy = (state.get("fwd") or [0.0, 1.0])[:2]
    facing = bearing_deg(fx, fy)
    return {
        "distance_m": round(dist),
        "compass": compass(b),
        "relative_to_facing": relative(b - facing),
        "height_diff_m": round(z - pz),
    }


def subtitle_pages(text: str, limit: int = 44) -> list[str]:
    """Split a reply into one-line subtitle pages (the TV box flickers when it is 2-3 lines tall: a taller panel
    takes longer to repaint than the game leaves it on screen). Breaks after punctuation when the page is already
    reasonably long, otherwise at a word boundary."""
    pages, cur = [], ""
    for w in text.split():
        if cur and len(cur) + 1 + len(w) > limit:
            # prefer ending the page at the last punctuation mark (if it leaves a decent page)
            cut = max(cur.rfind(". "), cur.rfind(", "), cur.rfind("? "), cur.rfind("! "), cur.rfind("; "))
            if cut >= 16:
                pages.append(cur[:cut + 1])
                cur = f"{cur[cut + 2:]} {w}"
            else:
                pages.append(cur)
                cur = w
        else:
            cur = f"{cur} {w}" if cur else w
        if len(cur) >= 24 and cur[-1] in ".!?;:,":
            pages.append(cur)
            cur = ""
    if cur:
        pages.append(cur)
    # don't leave a tiny last page hanging: merge it back if the two still fit on one line
    if len(pages) > 1 and len(pages[-1]) < 12 and len(pages[-2]) + 1 + len(pages[-1]) <= limit + 4:
        pages[-2] = f"{pages[-2]} {pages.pop()}"
    return pages or [text]


# ----------------------------------------------------------------------------- memory (saved places)


class Places:
    def __init__(self, path: Path):
        self.path = path
        self.items: list[dict] = json.loads(path.read_text(encoding="utf-8")) if path.exists() else []

    def save(self) -> None:
        tmp = self.path.with_suffix(".tmp")
        tmp.write_text(json.dumps(self.items, indent=2), encoding="utf-8")
        tmp.replace(self.path)

    def add(self, label: str, pos: list[float], clock: str = "") -> dict:
        label = label.strip() or f"Spot {len(self.items) + 1}"
        self.items = [p for p in self.items if p["label"].lower() != label.lower()]
        item = {"label": label, "x": round(pos[0], 1), "y": round(pos[1], 1), "z": round(pos[2], 1),
                "saved": time.strftime("%Y-%m-%d %H:%M"), "game_clock": clock}
        self.items.append(item)
        self.save()
        return item

    def forget(self, label: str) -> bool:
        n = len(self.items)
        self.items = [p for p in self.items if p["label"].lower() != label.lower()]
        self.save()
        return len(self.items) != n

    def rename(self, old: str, new: str) -> bool:
        for p in self.items:
            if p["label"].lower() == old.lower():
                p["label"] = new.strip() or p["label"]
                self.save()
                return True
        return False


# ----------------------------------------------------------------------------- LLM backends


# ----------------------------------------------------------------------------- bridge core


@dataclass
class Bridge:
    args: argparse.Namespace
    places: Places
    backend: object
    state: dict = field(default_factory=dict)
    state_at: float = 0.0
    history: list[dict] = field(default_factory=list)
    connected: bool = False
    listeners: set = field(default_factory=set)
    lock: asyncio.Lock = field(default_factory=asyncio.Lock)
    transcript: list[dict] = field(default_factory=list)
    _wlock: asyncio.Lock = field(default_factory=asyncio.Lock)
    _loading: bool = False
    _probe_lock: asyncio.Lock = field(default_factory=asyncio.Lock)  # one memprobe payload at a time
    atlas: object = None  # community map data (atlas.py): shops, activities, hunting, cars...
    last_places: list = field(default_factory=list)  # the places the previous question pulled up (for "mark it")
    mod_boot: object = None  # the mod's boot id (changes each game session / runtime load)
    _knowledge: object = None
    guide: object = None  # guide.py: done list, arrival tips, runs, heads-up alerts, car awareness
    life: object = None  # life.py: facts about the player, goals, story log, sessions, collections, fun facts
    _last_spoke: float = 0.0

    @property
    def knowledge(self):
        if self._knowledge is None:
            from game_knowledge import GameKnowledge
            self._knowledge = GameKnowledge(self)
        return self._knowledge

    def log(self, msg: str) -> None:
        log(msg)

    @property
    def companion(self) -> str:
        return self.state.get("companion") or "Lucia"

    # ---- web push
    def push(self, kind: str, **data) -> None:
        msg = json.dumps({"type": kind, **data})
        if kind in ("say", "you", "info"):
            self.transcript.append({"type": kind, **data})
            self.transcript = self.transcript[-60:]
        for q in list(self.listeners):
            q.put_nowait(msg)

    # ---- PS5 link: two small files in /data/shvi/lucia, moved by the PS5Upload engine (no sockets in the game)
    LINK_DIR = "/data/shvi/lucia"

    async def engine(self, route: str, body: dict) -> dict:
        import aiohttp
        if not hasattr(self, "_http"):
            self._http = aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=8))
        async with self._http.post(self.args.engine + route, json={"addr": self.args.ps5, **body}) as r:
            return await r.json(content_type=None)

    async def write_in(self) -> None:
        import base64
        if not hasattr(self, "_cmds"):
            self._cmds, self._hb = [], 0
        self._hb += 1
        text = f"HB {self._hb}\n" + "".join(f"{seq} {c}\n" for seq, c in self._cmds)
        res = await self.engine("/api/ps5/fs/write-bytes",
                                {"path": f"{self.LINK_DIR}/in.txt", "bytes_b64": base64.b64encode(text.encode()).decode()})
        if not res.get("ok"):
            raise OSError(f"write in.txt: {res}")

    async def send(self, line: str) -> None:
        if self.args.ask:  # `--ask` test mode: no console
            return
        if not hasattr(self, "_cmds"):
            self._cmds, self._hb = [], 0
        seq = max(time.time_ns() // 1_000_000, (self._cmds[-1][0] + 1) if self._cmds else 0)
        self._cmds = (self._cmds + [(seq, line)])[-20:]
        async with self._wlock:
            try:
                await self.write_in()
            except Exception as e:  # noqa: BLE001
                log(f"send {line!r} failed: {e}")

    async def ps5_loop(self) -> None:
        import base64
        boot, last_out, last_raw, changed_at, next_hb = None, 0, b"", 0.0, 0.0
        await self.engine("/api/ps5/fs/mkdir", {"path": self.LINK_DIR})
        log(f"file link: {self.args.ps5}:{self.LINK_DIR} via engine {self.args.engine}")
        while True:
            try:
                if time.time() >= next_hb:
                    next_hb = time.time() + 3
                    async with self._wlock:
                        await self.write_in()
                res = await self.engine("/api/ps5/fs/read-preview", {"path": f"{self.LINK_DIR}/state.json", "max_bytes": 65536})
                raw = base64.b64decode(res["base64"]) if "base64" in res else b""
                if raw and raw != last_raw:
                    last_raw, changed_at = raw, time.time()
                    doc = json.loads(raw)
                    if doc.get("boot") != boot:
                        if boot is None:  # first look: lines already there were for an earlier bridge run
                            last_out = max([seq for seq, _ in doc.get("out") or []], default=0)
                        else:
                            log("mod restarted")
                            last_out = 0
                        boot = doc.get("boot")
                        self.mod_boot = boot
                        log(f"mod link up (boot {boot})")
                        if self.life is not None:
                            self.life.on_boot(boot)
                    st = doc.get("state") or {}
                    if st:
                        self.state, self.state_at = st, time.time()
                        self.push("state", state=st)
                        try:
                            self.knowledge.on_state(st)
                        except Exception as e:  # noqa: BLE001
                            log(f"knowledge: {e}")
                        if self.guide is not None:
                            try:
                                on_mission = bool((self.knowledge.status or {}).get("on_mission"))
                                for prio, text, extra in self.guide.on_state(st, on_mission):
                                    if prio == "info":  # bookkeeping only (e.g. the task was dropped): no speech
                                        log(f"guide: {text}")
                                        continue
                                    if prio == "reroute":  # the game dropped the GPS route: put it back, quietly
                                        log(f"guide: {text}")
                                        asyncio.create_task(self.mark_and_route(extra["x"], extra["y"], extra["z"],
                                                                                extra["label"]))
                                        continue
                                    nxt = extra.get("next")
                                    if nxt:
                                        asyncio.create_task(self.next_stop(nxt))
                                    log(f"guide event ({prio}): {text[:160]}")
                                    if prio == "high":  # she's about to speak: no fun fact in the same moment
                                        self._event_at = time.time()
                                    asyncio.create_task(self.proactive(text, prio))
                            except Exception as e:  # noqa: BLE001
                                log(f"guide: {e}")
                        if self.life is not None:
                            try:
                                self.life_tick(st)
                            except Exception as e:  # noqa: BLE001
                                log(f"life: {e}")
                    for seq, line in doc.get("out") or []:
                        if seq > last_out:
                            last_out = seq
                            await self.on_line(line)
                alive = bool(raw) and time.time() - changed_at < 20
                if alive != self.connected:
                    self.connected = alive
                    log("game link " + ("up" if alive else "idle (game closed, paused or mod not running)"))
                    self.push("status", connected=alive)
            except Exception as e:  # noqa: BLE001 - keep polling whatever happens
                if self.connected:
                    log(f"link error: {e}")
                    self.connected = False
                    self.push("status", connected=False)
                await asyncio.sleep(2)
            await asyncio.sleep(0.6)

    # ---- loading the runtime into the game, with guards (a second load into the same game crashes it)
    INJECTED = USER / "injected.json"

    async def _get(self, route: str) -> dict:
        import aiohttp
        if not hasattr(self, "_http"):
            self._http = aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=8))
        sep = "&" if "?" in route else "?"
        async with self._http.get(f"{self.args.engine}{route}{sep}host={self.args.ps5}") as r:
            return await r.json(content_type=None)

    async def _send_payload(self, path: Path) -> dict:
        import aiohttp
        if not hasattr(self, "_http"):
            self._http = aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=8))
        async with self._http.post(f"{self.args.engine}/api/payload/send?host={self.args.ps5}", data=path.read_bytes(),
                                   headers={"Content-Type": "application/octet-stream"},
                                   timeout=aiohttp.ClientTimeout(total=30)) as r:
            return await r.json(content_type=None)

    # The safe (no-ptrace) loader: the memprobe payload runs the command in /data/shvi/memprobe_cmd.txt and
    # reports to /data/shvi/memprobe.txt. "caveload" maps the mod into GTA through a code cave, "caverun" starts
    # it. (The old shvi_run loader froze GTA's pause menu and map; never use it.)
    MEMPROBE = PS5_BIN / "shvi_memprobe.elf"
    MOD_ELF = PS5_BIN / "lucia_companion.elf"
    MODS_DIR = "/data/shvi/mods"

    async def _cave_step(self, cmd: str, timeout: float) -> tuple[bool, str]:
        async with self._probe_lock:
            return await self._cave_step_locked(cmd, timeout)

    async def _cave_step_locked(self, cmd: str, timeout: float) -> tuple[bool, str]:
        import base64
        await self.engine("/api/ps5/fs/write-bytes", {"path": "/data/shvi/memprobe.txt", "bytes_b64": ""})
        await self.engine("/api/ps5/fs/write-bytes", {"path": "/data/shvi/memprobe_cmd.txt",
                                                       "bytes_b64": base64.b64encode((cmd + "\n").encode()).decode()})
        res = await self._send_payload(self.MEMPROBE)
        if not res.get("ok"):
            return False, f"couldn't reach the PS5 loader: {res}"
        text, t0 = "", time.time()
        while time.time() - t0 < timeout:
            await asyncio.sleep(2)
            try:
                rd = await self.engine("/api/ps5/fs/read-preview", {"path": "/data/shvi/memprobe.txt", "max_bytes": 20000})
                text = base64.b64decode(rd.get("base64", "")).decode(errors="replace")
            except Exception:  # noqa: BLE001
                continue
            if f"{cmd}: DONE" in text:
                log(f"loader {cmd}: done")
                return True, text
        last = [ln for ln in text.splitlines() if ln.strip()][-1:] or ["no report"]
        log(f"loader {cmd}: no DONE after {timeout:.0f}s; last line: {last[0]}")
        return False, f"{cmd} didn't finish ({last[0][:160]})"

    async def _wait_job(self, job: str, tries: int = 600) -> str:
        status = ""
        for _ in range(tries):
            await asyncio.sleep(0.1)
            async with self._http.get(f"{self.args.engine}/api/jobs/{job}") as r:
                st = await r.json(content_type=None)
            status = st.get("status") or (st.get("job") or {}).get("status") or ""
            if status in ("done", "failed", "error", "cancelled"):
                break
        return status

    async def ensure_mod(self) -> tuple[bool, str]:
        """Make sure the console has this version of the mod in /data/shvi/mods (upload it when it's missing or
        different). The loader maps the first .elf it finds there, so it should be the only one."""
        import zlib
        if not self.MOD_ELF.exists() or not self.MEMPROBE.exists():
            return False, "The PS5 files are missing on this computer (ps5/bin). Run the installer again."
        local = self.MOD_ELF.read_bytes()
        want = zlib.crc32(local) & 0xFFFFFFFF
        dest = f"{self.MODS_DIR}/lucia_companion.elf"
        try:
            have = await self.engine("/api/ps5/fs/hash", {"path": dest, "algo": "crc32"})
        except Exception:  # noqa: BLE001
            have = {}
        if have.get("crc32") == want and have.get("size") == len(local):
            return True, "mod up to date"
        log("uploading the Lucia mod to the console")
        await self.engine("/api/ps5/fs/mkdir", {"path": self.MODS_DIR})
        if not hasattr(self, "_http"):
            import aiohttp
            self._http = aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=8))
        async with self._http.post(f"{self.args.engine}/api/transfer/file",
                                   json={"addr": self.args.ps5, "src": str(self.MOD_ELF), "dest": dest}) as r:
            job = (await r.json(content_type=None)).get("job_id")
        if not job or await self._wait_job(job) != "done":
            return False, "Couldn't copy the Lucia mod to the console. Is the PS5Upload app connected to it?"
        return True, "mod uploaded"

    async def load_runtime(self) -> tuple[bool, str]:
        if self._loading:
            return False, "Already loading, hang on."
        self._loading = True
        try:
            ui = await self._get("/api/ps5/ui/state")
            focus = ui.get("focus") or {}
            if focus.get("title_id") not in SUPPORTED_TITLE_IDS or not focus.get("pid"):
                return False, ("GTA VI isn't the app in front on the PS5 (or it's a version Lucia doesn't support: "
                               f"{', '.join(SUPPORTED_TITLE_IDS)}). Open the game, load into gameplay, then try again.")
            pid = focus["pid"]
            prev = json.loads(self.INJECTED.read_text(encoding="utf-8")) if self.INJECTED.exists() else {}
            if self.connected or prev.get("pid") == pid:
                return False, "Lucia is already loaded in this game session. Restart the game first to load her again."
            ok, msg = await self.ensure_mod()
            if not ok:
                return False, msg
            ok, msg = await self._cave_step("caveload", 60)
            if not ok:
                return False, f"Loading failed at step 1: {msg}. The game should be unaffected; restart it before retrying."
            if "runtime_crashed -> 0" not in msg:
                return False, "Step 1 reported a problem (see /data/shvi/memprobe.txt). Restart the game before retrying."
            # mark this game session loaded now: a second caveload into the same process must never happen
            self.INJECTED.write_text(json.dumps({"pid": pid, "at": time.strftime("%Y-%m-%d %H:%M:%S")}), encoding="utf-8")
            ok, msg = await self._cave_step("caverun", 45)
            if not ok:
                return False, f"Loading failed at step 2: {msg}. Restart the game before retrying."
            log(f"runtime loaded into GTA VI (pid {pid}) via the code-cave loader")
            for _ in range(20):
                await asyncio.sleep(1)
                if self.connected:
                    return True, "Lucia is in the game."
            return True, "Loaded; waiting for Lucia to check in (stay in gameplay, not a menu)."
        except Exception as e:  # noqa: BLE001
            return False, f"Load failed: {e}"
        finally:
            self._loading = False

    async def on_line(self, line: str) -> None:
        if line.startswith("STATE "):
            try:
                self.state = json.loads(line[6:])
                self.state_at = time.time()
                self.push("state", state=self.state)
            except json.JSONDecodeError:
                log(f"bad STATE: {line[:120]}")
        elif line.startswith("ASK "):
            q = line[4:]
            if q == "[remember this spot]":
                await self.remember_here("")
            else:
                asyncio.create_task(self.ask(q, source="game"))
        elif line.startswith("HELLO"):
            log(f"mod says: {line}")
        elif line.startswith("EVT "):
            log(f"event: {line[4:]}")
            self.push("info", text=line[4:])

    # ---- the conversation
    def atlas_lines(self, question: str) -> list[str]:
        if not self.atlas or not self.atlas.items:
            return []
        s = self.state
        pos = s["pos"]
        found = self.atlas.search(question, pos) if question else []
        if not found and question and self.history and self.history[-1]["role"] == "assistant":
            # "mark the first one" / "take me there": the places are the ones she just talked about
            found = self.atlas.search(self.history[-1]["content"], pos)
        lines = []
        ch = self.guide.active_chain() if self.guide is not None else None
        if ch:  # the chain is listed in full on its own (chain_lines)
            found = [it for it in found if it["c"] != ch["cat"]]
        if found:
            self.last_places = found
            lines.append("places matching the question (from the map databases, nearest first):")
        elif self.last_places:
            found = self.last_places
            lines.append("places from the previous question (from the map databases):")
        lines += [self.place_line(it) for it in found]
        lines.append("around the player (nearest of each kind, from the map databases):")
        lines += [self.place_line(it) for it in self.atlas.around(pos)]
        return lines

    def place_line(self, it: dict) -> str:
        line = atlas_fmt(it, describe_target(self.state, it["x"], it["y"], it["z"]))
        return line + (" [already done]" if self.atlas.hide and self.atlas.hide(it) else "")

    def chain_lines(self) -> list[str]:
        """The chain they're working through (the portal run), always in context while it's in progress: every
        step with coordinates, done ones ticked, the next one flagged. Without it a plain "okay, next" found no
        places, and she said the next substation wasn't on her list and went searching online."""
        ch = self.guide.active_chain() if self.guide is not None else None
        if not ch:
            return []
        out = [f"ACTIVE CHAIN: the {ch['cat']} run, in order (they're doing it now, stay on it until they call it off):"]
        for it in ch["items"]:
            if self.guide.store.is_done(it):
                out.append(f"  - [done] {it['n']} ({it['x']:.0f},{it['y']:.0f},{it['z']:.0f})")
            else:
                line = self.place_line(it)
                out.append(line.replace("  - ", "  - NEXT: ", 1) if it is ch["next"] else line)
        out.append("When they say the current step is done: mark_done it and set_blip the NEXT step.")
        return out

    OFFER_S = 180  # a place she offered to mark stays on offer this long

    def context_block(self, question: str = "") -> str:
        s = self.state
        # while paused the game clock stops, so the mod's state stops changing: that's still a live game (the
        # player is in the pause menu / map), not a lost link
        if not s or (time.time() - self.state_at > 30 and not (s.get("paused") and time.time() - self.state_at < 3600)):
            return "<game_state>No live game data right now (the mod is not connected).</game_state>"
        fx, fy = (s.get("fwd") or [0, 1])[:2]
        lines = [
            f"player: {s.get('player')}  (you are {s.get('companion')})",
            f"position: x={s['pos'][0]:.0f} y={s['pos'][1]:.0f} z={s['pos'][2]:.0f}, facing {compass(bearing_deg(fx, fy))}",
            f"speed: {s.get('speed', 0):.0f} m/s, in vehicle: {s.get('in_vehicle')}, health: {s.get('health')}, "
            f"wanted level: {s.get('wanted')} stars, in-game time: {s.get('clock')}",
        ]
        wp = s.get("waypoint")
        if wp:
            d = describe_target(s, *wp)
            lines.append(f"map waypoint: ({wp[0]:.0f},{wp[1]:.0f},{wp[2]:.0f}) -> {d['distance_m']} m {d['compass']}, "
                         f"{d['relative_to_facing']}")
            if self.guide is not None and not self.guide.target and not self.guide.run:
                lines.append("CURRENT TASK: they set this destination themselves. Until they get there, don't suggest "
                             "other places, pickups, jobs or tasks on your own; only if they ask.")
        else:
            lines.append("map waypoint: none set")
        bl = s.get("blip")
        if bl:
            d = describe_target(s, *bl)
            lines.append(f"your marker: ({bl[0]:.0f},{bl[1]:.0f},{bl[2]:.0f}) -> {d['distance_m']} m {d['compass']}, "
                         f"{d['relative_to_facing']}")
        of = getattr(self, "_offer", None)
        if of and time.time() - of["at"] < self.OFFER_S:
            lines.append(f"YOUR OPEN OFFER: you asked if they want {of['label']} marked ({of['x']:.0f},{of['y']:.0f},"
                         f"{of.get('z') or 0:.0f}). It is NOT marked yet. If they say yes, set_blip exactly that.")
        rd = s.get("radio")
        if isinstance(rd, dict):
            lines.append("car radio: this vehicle has a radio (you can't tell if it's on or what's playing)" if rd.get("has")
                         else "car radio: this vehicle has no radio")
        fol = s.get("follower") or {}
        if fol.get("active"):
            lines.append(f"you (follower): spawned, {'following' if fol.get('following', True) else 'waiting'}"
                         + (f", {fol['dist']:.0f} m from player" if 'dist' in fol else "")
                         + (" (out of sight while they drive)" if fol.get("hidden") else ""))
        else:
            lines.append("you (follower): not spawned in the world (talking over the phone)")
        if self.places.items:
            ranked = sorted(self.places.items, key=lambda p: math.hypot(p["x"] - s["pos"][0], p["y"] - s["pos"][1]))
            lines.append("memory (saved places, nearest first):")
            for p in ranked[:10]:
                d = describe_target(s, p["x"], p["y"], p["z"])
                lines.append(f"  - {p['label']}: ({p['x']:.0f},{p['y']:.0f},{p['z']:.0f}) -> {d['distance_m']} m "
                             f"{d['compass']}, {d['relative_to_facing']}")
        else:
            lines.append("memory: no saved places yet")
        try:
            lines += self.atlas_lines(question)
            lines += self.chain_lines()
        except Exception as e:  # noqa: BLE001
            log(f"atlas context: {e}")
        if self.life is not None:
            lines += self.life.context_lines(question)
        if self.guide is not None:
            def desc(t):
                d = describe_target(s, t["x"], t["y"], t["z"])
                return f"{d['distance_m']} m {d['compass']}, {d['relative_to_facing']}"
            lines += self.guide.context_lines(desc)
        try:
            lines += self.knowledge.context_lines()
        except Exception as e:  # noqa: BLE001
            log(f"knowledge context: {e}")
        return "<game_state>\n" + "\n".join(lines) + "\n</game_state>"

    async def ask(self, question: str, source: str = "web", client: str = "") -> str:
        self.push("you", text=question, source=source)
        if source != "game":
            await self.send(f"THINK {self.companion}")
        async with self.lock:
            system = PERSONA.format(name=self.companion, player=self.state.get("player") or "the player")
            turn = f"{self.context_block(question)}\n\nPlayer: {question}"
            messages = self.history[-12:] + [{"role": "user", "content": turn}]
            t0 = time.time()
            try:
                out = await self.backend.reply(system, messages)
            except Exception as e:  # noqa: BLE001 - surface any backend failure in game
                log(f"LLM error ({self.backend.name}): {e}")
                out = {"say": "(Lost my train of thought - the bridge couldn't reach the AI. Check the computer.)",
                       "actions": []}
            log(f"[{self.backend.name} {time.time() - t0:.1f}s] Q: {question!r} -> {out}")
            out = await self.follow_up(system, messages, out, source, client)
            say = ascii_text(out.get("say", ""))[:400] or "..."
            # History keeps the question without the bulky state block.
            self.history += [{"role": "user", "content": f"Player: {question}"},
                             {"role": "assistant", "content": say}]
            self.history = self.history[-16:]
        await self.run_actions(out.get("actions") or [])
        # The iPhone Shortcut ("voice") and the web page ("web", via its own Zoe/Ava clips) speak the reply
        # themselves; speaking it on the Mac too doubled it (an echo on the Mac web page).
        # `to`: the web page that asked (only that page reads the answer aloud; others just show it).
        await self.speak(say, mac=source not in ("voice", "web"), to=client if source == "web" else "")
        return say

    async def snapshot_jpeg_b64(self, with_signature: bool = False, background: bool = False):
        """Capture GTA's current screen (payload vosnap -> /data/shvi/lucia/snap.bmp, 960x540), pull it to the
        Mac and return it as base64 JPEG. Read-only on the PS5; ~3-5 s."""
        import base64
        import tempfile
        if not getattr(self.backend, "can_see", True):  # no point capturing a screen the AI can't look at
            raise RuntimeError(f"{self.backend.name} can't read screenshots")
        # take her own dialogue box off the screen for the snapshot (the mod polls every 0.3 s; a frame later
        # the box is gone), so it never covers the map
        # background reads (the automatic pause-menu reader) leave her box alone while she's just spoken, so her
        # reply stays readable on the pause map (it used to vanish for 3 s every few seconds)
        if not (background and time.time() - self._last_spoke < 15):
            await self.send("HIDE 3000")
            await asyncio.sleep(0.8)
        ok, msg = await self._cave_step("vosnap", 20)
        if not ok:
            raise RuntimeError(f"snapshot failed: {msg}")
        import aiohttp
        if not hasattr(self, "_http"):
            self._http = aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=8))
        d = Path(tempfile.mkdtemp(prefix="lucia_snap_"))
        try:
            async with self._http.post(f"{self.args.engine}/api/transfer/download",
                                       json={"addr": self.args.ps5, "src_path": f"{self.LINK_DIR}/snap.bmp",
                                             "dest_dir": str(d), "kind": "file"}) as r:
                job = (await r.json(content_type=None)).get("job_id")
            status = ""
            for _ in range(150):
                await asyncio.sleep(0.1)
                async with self._http.get(f"{self.args.engine}/api/jobs/{job}") as r:
                    status = (await r.json(content_type=None)).get("status") or ""
                if status in ("done", "failed", "error", "cancelled"):
                    break
            bmp = d / "snap.bmp"
            if status != "done" or not bmp.exists():
                raise RuntimeError(f"snapshot download {status or 'timed out'}")
            # 1920x1080 -> 1568 wide (the models' usual image size cap) keeps map icons and labels legible
            data = await asyncio.to_thread(bmp_to_jpeg, bmp)
            (USER / "last_snapshot.jpg").write_bytes(data)  # handy for checking what she saw
            b64 = base64.b64encode(data).decode()
            if not with_signature:
                return b64
            # coarse 48x27 luminance grid of the BMP (bottom-up BGR, 54-byte header): for skipping repeats
            raw = bmp.read_bytes()
            w = int.from_bytes(raw[18:22], "little")
            h = int.from_bytes(raw[22:26], "little")
            sig = bytearray()
            for gy in range(27):
                for gx in range(48):
                    x, y = (gx * 2 + 1) * w // 96, (gy * 2 + 1) * h // 54
                    o = 54 + (y * w + x) * 3
                    sig.append((raw[o] + 2 * raw[o + 1] + raw[o + 2]) // 4)
            return b64, bytes(sig)
        finally:
            shutil.rmtree(d, ignore_errors=True)

    async def follow_up(self, system: str, messages: list[dict], out: dict, source: str, client: str) -> dict:
        """Do what she asked for before answering: look at the screen, search the web (once each), find places by
        name (twice: a name often only turns up on the screen or online). Each step sees what the earlier ones said."""
        left = {"look": 1, "find_place": 2, "search_web": 1}
        steps = {"look": (self.look_and_answer, "You looked at their screen and said"),
                 "find_place": (self.find_and_answer, "You checked your map and said"),
                 "search_web": (self.search_and_answer, "You checked online and said")}
        while True:
            types = {(a or {}).get("type") for a in out.get("actions") or []}
            kind = next((k for k in ("look", "find_place", "search_web") if k in types and left[k]), None)
            if kind is None:
                break
            left[kind] -= 1
            step, did = steps[kind]
            out = await step(system, messages, out, source, client)
            messages = messages[:-1] + [{"role": "user", "content": messages[-1]["content"] + (
                f"\n\n({did}: {ascii_text(out.get('say', ''))[:400]})")}]
        out["actions"] = [a for a in out.get("actions") or [] if (a or {}).get("type") not in left]
        return out

    def map_matches(self, names: list[str]) -> list[str]:
        """Lines for the places in the map databases that match these names, with coordinates."""
        if not self.atlas or not self.state.get("pos"):
            return []
        found: list[dict] = []
        for n in names:
            found += [it for it in self.atlas.lookup(n, self.state["pos"]) if it not in found]
        if found:
            self.last_places = found[:8]
        return [self.place_line(it) for it in found[:12]]

    async def find_and_answer(self, system: str, messages: list[dict], first: dict, source: str, client: str) -> dict:
        """She asked for a place by name: look it up in the whole map and ask again with the matches."""
        names = [a["label"] for a in first.get("actions") or []
                 if (a or {}).get("type") == "find_place" and a.get("label")][:3]
        lines = self.map_matches(names)
        so_far = ascii_text(first.get("say", ""))[:400]
        msgs = messages[:-1] + [{"role": "user", "content": messages[-1]["content"] + (
            (f"\n\n(Not spoken yet, you were going to say: {so_far})" if so_far else "")
            + f"\n\n<map_lookup>Your map's matches for {', '.join(names) or 'that'}:\n"
            + ("\n".join(lines) or "  (nothing by that name)")
            + "\nOnly a match that really is the place they want counts. If one is, set_blip its exact coordinates and "
              "say how to do it from its description. If none is, say you don't have the exact spot; don't mark a guess."
              "</map_lookup>")}]
        t0 = time.time()
        try:
            out = await self.backend.reply(system, msgs)
        except Exception as e:  # noqa: BLE001
            log(f"LLM error on a map lookup ({self.backend.name}): {e}")
            return {"say": "I lost my place on the map there. Ask me again in a sec.", "actions": []}
        log(f"[{self.backend.name} {time.time() - t0:.1f}s] map lookup {names} ({len(lines)} found) -> {out}")
        return out

    async def look_and_answer(self, system: str, messages: list[dict], first: dict, source: str, client: str) -> dict:
        """Lucia asked to look: say her short "let me look" line (not to the Shortcut, which waits for the real
        answer), take a snapshot, and ask again with the picture. The second answer can't ask to look again."""
        if not getattr(self.backend, "can_see", True):
            return {"say": "I can't see your screen with the AI I'm running on. Tell me what you see instead.",
                    "actions": []}
        quick = ascii_text(first.get("say", ""))[:120]
        if quick and source != "voice":
            await self.send(f"SAY {self.companion}|{quick}")
            self.push("say", speaker=self.companion, text=quick, to=client if source == "web" else "")
        try:
            img = await self.snapshot_jpeg_b64()
        except Exception as e:  # noqa: BLE001
            log(f"look failed: {e}")
            return {"say": "I tried to look but couldn't grab your screen just now. Try again in a sec.", "actions": []}
        msgs = messages[:-1] + [{"role": "user", "content": messages[-1]["content"] + (
            "\n\n<screenshot>Attached: a snapshot of the player's TV right now. Answer from it. "
            "Don't use the look action again this turn. If it shows the name of the place they want, find_place that name."
            "</screenshot>")}]
        t0 = time.time()
        try:
            out = await self.backend.reply(system, msgs, image_jpeg_b64=img)
        except Exception as e:  # noqa: BLE001
            log(f"LLM error with image ({self.backend.name}): {e}")
            return {"say": "Got your screen, but I couldn't make sense of it right now.", "actions": []}
        out["actions"] = [a for a in out.get("actions") or [] if (a or {}).get("type") != "look"]
        log(f"[{self.backend.name} {time.time() - t0:.1f}s] looked -> {out}")
        return out

    async def search_and_answer(self, system: str, messages: list[dict], first: dict, source: str, client: str) -> dict:
        """Lucia asked to look something up: say her short "let me check" line, then ask again with web search as
        the only tool (nothing else: no page fetching, no files). Slower (10-30 s), so only when she chose to."""
        query = next((a.get("label") for a in first.get("actions") or []
                      if (a or {}).get("type") == "search_web" and a.get("label")), "") or ""
        quick = ascii_text(first.get("say", ""))[:120]
        if quick and source != "voice":
            await self.send(f"SAY {self.companion}|{quick}")
            self.push("say", speaker=self.companion, text=quick, to=client if source == "web" else "")
            self._last_spoke = time.time()
        known = self.map_matches([query]) if query else []
        msgs = messages[:-1] + [{"role": "user", "content": messages[-1]["content"] + (
            ("\n\n<map_lookup>In your own map, by name (trust these coordinates over the web):\n" + "\n".join(known)
             + "</map_lookup>" if known else "") +
            f"\n\n<web_search>Use the WebSearch tool now to look this up: {query or 'their question'}. Search at "
            "most 3 times. Then answer the player from what you found, spoken, in at most 3 short sentences, in your "
            "own voice: the practical how-to first. If sources disagree or it's unconfirmed, say so briefly. No "
            "story spoilers beyond what they've seen. No links, URLs, site names or source lists in \"say\". Never "
            "invent coordinates: set_blip only with coordinates from the <game_state> or <map_lookup> lists. If the web "
            "names a building or spot that isn't listed, add find_place with that name (you answer after that, so put "
            "what you learned in \"say\"); never mark another place as a guess. If what you found "
            "puts it at or right next to a place listed in <game_state> (a step of the ACTIVE CHAIN, a shop, a "
            "landmark), set_blip that listed place and say it's right there, instead of asking them to find it on "
            "their map. Don't use search_web or look again this turn.</web_search>")}]
        t0 = time.time()
        try:
            out = await self.backend.reply(system, msgs, web=True)
        except Exception as e:  # noqa: BLE001
            log(f"web search failed ({self.backend.name}): {e}")
            return {"say": "I tried to check online but couldn't get through just now. Ask me again in a bit.",
                    "actions": []}
        say = out.get("say") or ""
        say = re.split(r"\n\s*(?:\*\*)?sources?:?", say, flags=re.I)[0]  # a source list sometimes gets appended
        say = re.sub(r"\[([^\]]+)\]\([^)]*\)", r"\1", say)  # markdown links -> their text
        say = re.sub(r"\(?https?://\S+\)?", "", say)
        out["say"] = re.sub(r"\s+", " ", say).strip()
        out["actions"] = [a for a in out.get("actions") or [] if (a or {}).get("type") not in ("look", "search_web")]
        log(f"[{self.backend.name} {time.time() - t0:.1f}s] searched {query!r} -> {out}")
        return out

    async def show_pages(self, pages: list[str], gen: int, starts: list[float]) -> None:
        """Show subtitle pages 2..n at the given offsets (seconds from now); stops if a newer line took over."""
        t0 = time.time()
        for page, at in zip(pages[1:], starts[1:]):
            await asyncio.sleep(max(0.0, at - (time.time() - t0)))
            if gen != self._say_gen:
                return
            await self.send(f"SAY {self.companion}|{page}")

    def hold_box(self, pages: list[str], lead: float) -> None:
        """Her box is in use until this line has been read out: text-only lines (fun facts) and low-priority
        comments wait until then instead of replacing her subtitles mid-sentence."""
        t = lead + sum(max(2.5, 0.5 + len(p) * 0.065) for p in pages)
        self._box_busy_until = max(getattr(self, "_box_busy_until", 0.0), time.time() + t)

    def box_busy(self) -> bool:
        return time.time() < getattr(self, "_box_busy_until", 0.0) or time.time() - getattr(self, "_event_at", 0.0) < 10

    def reading_starts(self, pages: list[str]) -> list[float]:
        out, t = [], 0.0
        for p in pages:
            out.append(t)
            t += max(2.5, 0.5 + len(p) * 0.065)
        return out

    async def proactive(self, event: str, prio: str = "low") -> None:
        """Lucia speaks up on her own about a game event (arrival, wanted level, a find nearby...). Low-priority
        events are dropped when she's busy, just spoke, or the player is talking."""
        if prio == "low" and (self.lock.locked() or self.box_busy() or time.time() - self._last_spoke < 10
                              or self.state.get("listening")):
            return
        async with self.lock:
            system = PERSONA.format(name=self.companion, player=self.state.get("player") or "the player")
            busy = None
            if self.guide is not None:  # the task they already agreed to (after an arrival: only the next stop counts)
                busy = (self.guide.target or {}).get("label") if "ARRIVED" in event else self.guide.busy_with(self.state)
            stay = (f" They've already agreed on their current task ({busy}): don't suggest any other places, pickups, "
                    "jobs or tasks" + (" (the nearest Pay 'n' Spray is fine: it's about this event)" if "WANTED" in event
                                       else ", and don't offer to mark anything") + "; stick to this event." if busy else
                    (" Their task is done now, so you can suggest one good next thing if it fits."
                     if "ARRIVED" in event else ""))
            stay += (" You can't change their marker or GPS here: never say you marked, set or cleared anything. To offer "
                     "a place, end with a short question like \"Want me to mark it?\" and add its set_blip: it's held, "
                     "nothing is marked until they say yes.")
            turn = (f"{self.context_block('')}\n\n<event>{event}</event>\n(This is not the player talking. Speak up "
                    f"on your own in one or two short sentences, or say \"\" if it isn't worth it.{stay})")
            t0 = time.time()
            try:
                out = await self.backend.reply(system, self.history[-8:] + [{"role": "user", "content": turn}])
            except Exception as e:  # noqa: BLE001
                log(f"LLM error on event ({self.backend.name}): {e}")
                return
            say = ascii_text(out.get("say", "")).strip()[:400]
            log(f"[{self.backend.name} {time.time() - t0:.1f}s] event -> {out}")
            held = [a for a in out.get("actions") or [] if (a or {}).get("type") in MARKER_ACTIONS]
            if held and say:
                place = next((a for a in held if a["type"] == "set_blip" and a.get("label")
                              and a.get("x") is not None and a.get("y") is not None), None)
                if busy and "WANTED" not in event:
                    place = None  # on an agreed task: no new offers
                fixed = honest_marker_line(say, place["label"] if place else "")
                if fixed != say:
                    log(f"event line corrected (nothing was marked): {fixed!r}")
                    say = fixed
                if place:
                    self._offer = {**place, "at": time.time()}
            if not say:
                return
            self.history += [{"role": "user", "content": f"(event: {event[:160]})"},
                             {"role": "assistant", "content": say}]
            self.history = self.history[-16:]
        # no marker changes on her own: she offers, they say yes (an arrival used to re-mark a new safe unasked, and
        # a run's marker is held until they say the step is done)
        acts = [a for a in out.get("actions") or [] if (a or {}).get("type") not in
                ("look", "search_web", "find_place", *MARKER_ACTIONS)]
        await self.run_actions(acts)
        await self.speak(say)

    # ---- long-term memory, story, fun facts, mission co-pilot (text-only lines never use the voice)
    def life_tick(self, st: dict) -> None:
        self.life.tick_session()
        status = self.knowledge.status or {}
        for kind, text in self.life.on_status(status):
            log(f"story: {text}")
            # pass/fail check takes a screen snapshot: only for a real mission (named, lasted a minute+), and at
            # most once every 3 minutes (a burst of snapshots while driving fast preceded a game crash)
            if (kind == "mission_end" and ": " in text and time.time() - self.life.mission_since > 60
                    and time.time() - getattr(self, "_last_result_snap", 0) > 180):
                self._last_result_snap = time.time()
                asyncio.create_task(self.mission_result(text))
        self.maybe_fold_story()
        g = self.guide
        busy = g is not None and time.time() - max(g.last_alert, g.last_wanted_alert) < 25  # a heads-up is talking
        msg = None if busy else self.life.tour_check(st, bool(status.get("on_mission")))
        if msg:
            if self.lock.locked() or self.box_busy() or time.time() - self._last_spoke < 12 or st.get("listening"):
                self.life.last_tour = 0.0  # busy: try again on a later tick (the place stays toured)
            else:
                log(f"fun fact: {msg}")
                asyncio.create_task(self.show_text(msg))

    async def show_text(self, text: str) -> None:
        """Show a line in her box (and on the web page) WITHOUT voice: no ElevenLabs, no Mac speech."""
        self._say_gen = getattr(self, "_say_gen", 0) + 1
        gen = self._say_gen
        pages = subtitle_pages(text)
        self.hold_box(pages, 0.0)
        await self.send(f"SAY {self.companion}|{pages[0]}")
        if len(pages) > 1:
            asyncio.create_task(self.show_pages(pages, gen, self.reading_starts(pages)))
        self.push("say", speaker=self.companion, text=text, to="")
        self.history += [{"role": "user", "content": "(event)"},
                         {"role": "assistant", "content": f"(shown on screen, not spoken) {text}"}]
        self.history = self.history[-16:]
        self._last_spoke = time.time()

    async def objective_tip(self, objective: str) -> None:
        """Mission co-pilot: a new objective appeared -> one short practical tip, text only."""
        self.life.add_story(f"Objective: {objective}", "objective")
        if self.lock.locked():
            return
        async with self.lock:
            system = PERSONA.format(name=self.companion, player=self.state.get("player") or "the player")
            turn = (f"{self.context_block('')}\n\n<event>New mission objective on screen: {objective}</event>\n"
                    "(Not the player talking. Give ONE short practical tip for this objective, max 90 characters, "
                    "shown as on-screen text only. If the objective is self-explanatory, say \"\".)")
            try:
                out = await self.backend.reply(system, self.history[-6:] + [{"role": "user", "content": turn}])
            except Exception as e:  # noqa: BLE001
                log(f"objective tip failed: {e}")
                return
        tip = ascii_text(out.get("say", "")).strip()[:140]
        log(f"objective tip: {tip!r}")
        if tip:
            await self.show_text(tip)

    async def mission_result(self, ended: str) -> None:
        """A mission script just ended: look at the screen for MISSION PASSED / FAILED; a tip if it failed."""
        schema = {"type": "object", "properties": {
            "result": {"type": "string", "enum": ["passed", "failed", "unknown"]},
            "reason": {"type": ["string", "null"]}, "tip": {"type": ["string", "null"]}},
            "required": ["result", "reason", "tip"], "additionalProperties": False}
        try:
            img = await self.snapshot_jpeg_b64()
            out = await self.backend.reply(
                "You read a GTA VI screenshot taken right as a mission ended. result: 'passed' if a mission "
                "passed/complete banner is visible, 'failed' if a mission failed banner (or 'Wasted'/'Busted') is "
                "visible, else 'unknown'. reason: the failure reason text if shown. tip: if failed, one short "
                "practical tip for the retry (max 90 characters), else null.",
                [{"role": "user", "content": f"{ended}. What does the screen show?"}], image_jpeg_b64=img, schema=schema)
        except Exception as e:  # noqa: BLE001
            log(f"mission result read failed: {e}")
            return
        log(f"mission result: {out}")
        name = ended.split(": ", 1)[1] if ": " in ended else "the mission"
        if out.get("result") == "passed":
            self.life.add_story(f"Mission passed: {name}", "mission")
        elif out.get("result") == "failed":
            self.life.add_story(f"Mission failed: {name}" + (f" ({out['reason']})" if out.get("reason") else ""), "mission")
            if out.get("tip"):
                await self.show_text(ascii_text(out["tip"])[:140])

    def maybe_fold_story(self) -> None:
        old = self.life.story_to_summarise()
        if not old or getattr(self, "_folding", False):
            return
        self._folding = True

        async def fold():
            try:
                schema = {"type": "object", "properties": {"summary": {"type": "string"}}, "required": ["summary"],
                          "additionalProperties": False}
                prev = self.life.d.get("story_summary") or "(none yet)"
                log_txt = "\n".join(f"- {e['t']}" for e in old)
                out = await self.backend.reply(
                    "Keep a concise running summary (max 900 characters) of a player's GTA VI story progress, "
                    "only from the given log; no speculation, no spoilers beyond it.",
                    [{"role": "user", "content": f"Summary so far: {prev}\n\nNew log entries:\n{log_txt}"}],
                    schema=schema)
                if out.get("summary"):
                    self.life.fold_story(out["summary"], len(old))
                    log("story summary updated")
            except Exception as e:  # noqa: BLE001
                log(f"story fold failed: {e}")
            finally:
                self._folding = False
        asyncio.create_task(fold())

    async def next_stop(self, nxt: dict) -> None:
        """Run: on arrival the game is busy with its own arrival (it clears the reached destination); swapping the
        marker in that same instant preceded a crash once, so clear first and place the next stop a bit later."""
        await self.mark_and_route(nxt["x"], nxt["y"], nxt["z"], nxt["label"])

    async def mark_and_route(self, x: float, y: float, z: float, label: str) -> None:
        """Set the game's own waypoint (map icon + GPS route). An old destination is taken off first and the game
        gets 2.5 s to settle before the new one. One at a time. See _place for why there's no marker of our own."""
        if not hasattr(self, "_mark_lock"):
            self._mark_lock = asyncio.Lock()
        async with self._mark_lock:
            s = self.state or {}
            if s.get("waypoint") or s.get("blip"):
                await self.send("NATIVE SET_WAYPOINT_OFF")
                await self.send("CLEARBLIP")
                await asyncio.sleep(2.5)
            await self._place(x, y, z, label)

    async def _place(self, x: float, y: float, z: float, label: str) -> None:
        # Never send "BLIP" here (the mod's BLIP_ADD_FOR_COORDS, a pulsing "Objective" icon): 3 of 81 calls crashed
        # the game inside it, with or without the settle time above. The waypoint call has never failed and shows
        # its own icon and route.
        # GTA VI's set-waypoint native (found 2026-12-10, unnamed in the native db): _0x43D5F41AED047FF0(x, y, z, 0)
        await self.send(f"NATIVE _0x43D5F41AED047FF0 f:{x:.1f} f:{y:.1f} f:{(z or 0):.1f} i:0")
        log(f"marker + destination: {label or '?'} at {x:.0f},{y:.0f}")
        self.push("info", text=f"Marked on your map: {label or 'a spot'}")

    async def speak(self, say: str, mac: bool = True, to: str = "") -> None:
        self._last_spoke = time.time()
        self._say_gen = getattr(self, "_say_gen", 0) + 1
        gen = self._say_gen
        pages = subtitle_pages(say)
        self.hold_box(pages, 3.0)
        await self.send(f"SAY {self.companion}|{pages[0]}")
        self.push("say", speaker=self.companion, text=say, to=to)
        if self.args.tv_voice or (self.args.eleven_voice and env("ELEVENLABS_API_KEY")):
            # Lucia speaks through the PS5 (TV/soundbar) instead of the Mac speakers; tv_say pages the subtitles
            # in step with the clip once it starts (or by reading time if the voice fails)
            asyncio.create_task(self.tv_say(say, pages, gen))
        else:
            if len(pages) > 1:
                asyncio.create_task(self.show_pages(pages, gen, self.reading_starts(pages)))
            if self.args.say and mac and sys.platform == "darwin":
                await asyncio.create_subprocess_exec("say", "-v", self.args.voice, say)

    async def eleven_tts(self, text: str, fmt: str) -> bytes:
        """Lucia's ElevenLabs voice (stock library voice "Lina"). fmt: an ElevenLabs output_format, e.g.
        "pcm_24000" (raw s16le mono) or "mp3_44100_128". Raises on any failure (callers fall back to Apple voices)."""
        import aiohttp
        key = os.environ.get("ELEVENLABS_API_KEY", "")
        if not key or not self.args.eleven_voice:
            raise RuntimeError("ElevenLabs not configured")
        if not hasattr(self, "_http"):
            self._http = aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=8))
        body = {"text": text, "model_id": self.args.eleven_model,
                "voice_settings": {"stability": 0.45, "similarity_boost": 0.8, "style": 0.35, "use_speaker_boost": True}}
        async with self._http.post(f"https://api.elevenlabs.io/v1/text-to-speech/{self.args.eleven_voice}?output_format={fmt}",
                                   json=body, headers={"xi-api-key": key}, timeout=aiohttp.ClientTimeout(total=40)) as r:
            if r.status != 200:
                raise RuntimeError(f"ElevenLabs HTTP {r.status}: {(await r.text())[:160]}")
            return await r.read()

    async def controller_clip(self, n: int) -> None:
        """The player talked through the controller mic (unmute, talk, mute): fetch clip n, transcribe it with
        ElevenLabs, and ask Lucia."""
        import aiohttp
        import tempfile
        d = Path(tempfile.mkdtemp(prefix="lucia_ptt_"))
        try:
            if not hasattr(self, "_http"):
                self._http = aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=8))
            async with self._http.post(f"{self.args.engine}/api/transfer/download",
                                       json={"addr": self.args.ps5, "src_path": f"{self.LINK_DIR}/ptt{n & 3}.wav",
                                             "dest_dir": str(d), "kind": "file"}) as r:
                job = (await r.json(content_type=None)).get("job_id")
            status = ""
            for _ in range(100):
                await asyncio.sleep(0.1)
                async with self._http.get(f"{self.args.engine}/api/jobs/{job}") as r:
                    status = (await r.json(content_type=None)).get("status") or ""
                if status in ("done", "failed", "error", "cancelled"):
                    break
            wav = d / f"ptt{n & 3}.wav"
            if status != "done" or not wav.exists():
                log(f"controller mic: clip {n} download {status or 'timed out'}")
                return
            form = aiohttp.FormData()
            form.add_field("model_id", "scribe_v1")
            form.add_field("file", wav.read_bytes(), filename="ptt.wav", content_type="audio/wav")
            async with self._http.post("https://api.elevenlabs.io/v1/speech-to-text", data=form,
                                       headers={"xi-api-key": os.environ.get("ELEVENLABS_API_KEY", "")},
                                       timeout=aiohttp.ClientTimeout(total=40)) as r:
                if r.status != 200:
                    log(f"controller mic: speech-to-text HTTP {r.status}: {(await r.text())[:160]}")
                    return
                text = ((await r.json()).get("text") or "").strip()
            log(f"controller mic: heard {text!r}")
            text = re.sub(r"\s+", " ", re.sub(r"[\[(][^\])]*[\])]", " ", text)).strip()  # "[clears throat]"
            if len(re.sub(r"[^A-Za-z0-9]", "", text)) < 2:  # silence / only noise tags: nothing was said
                return
            await self.ask(text, source="controller")
        except Exception as e:  # noqa: BLE001
            log(f"controller mic: {e}")
        finally:
            shutil.rmtree(d, ignore_errors=True)

    async def tv_say(self, text: str, pages: list[str] | None = None, gen: int = -1) -> None:
        pages = pages or [text]
        paged = False
        try:
            paged = await self._tv_say(text, pages, gen)
        finally:
            if not paged and len(pages) > 1 and gen == getattr(self, "_say_gen", 0):
                asyncio.create_task(self.show_pages(pages, gen, self.reading_starts(pages)))

    async def _tv_say(self, text: str, pages: list[str], gen: int) -> bool:
        """Render `text` on the Mac (48 kHz signed 16-bit mono), copy it to /data/shvi/lucia/voice<k>.pcm and
        tell the mod to play it through the PS5's own audio (mixed with the game)."""
        import base64
        import tempfile
        import wave
        try:
            with tempfile.TemporaryDirectory(prefix="lucia_tv_") as d:
                pcm = b""
                if self.args.eleven_voice and env("ELEVENLABS_API_KEY"):
                    try:
                        pcm = upsample_2x(await self.eleven_tts(text, "pcm_24000"))
                    except Exception as e:  # noqa: BLE001
                        log(f"tv voice: ElevenLabs failed{', using ' + self.args.tv_voice if self.args.tv_voice else ''}: {e}")
                if not pcm and self.args.tv_voice and sys.platform == "darwin":  # macOS built-in voice fallback
                    wav = Path(d) / "line.wav"
                    proc = await asyncio.create_subprocess_exec(
                        "/usr/bin/say", "-v", self.args.tv_voice, "--file-format=WAVE", "--data-format=LEI16@48000",
                        "-o", str(wav), "--", text, stdout=asyncio.subprocess.DEVNULL, stderr=asyncio.subprocess.DEVNULL)
                    await asyncio.wait_for(proc.wait(), timeout=30)
                    with wave.open(str(wav), "rb") as w:
                        if w.getnchannels() != 1 or w.getsampwidth() != 2 or w.getframerate() != 48000:
                            log(f"tv voice: unexpected format {w.getnchannels()}ch {w.getsampwidth()*8}bit {w.getframerate()}Hz")
                            return False
                        pcm = w.readframes(w.getnframes())
                if not pcm:
                    return False
            pcm = pcm[: 48000 * 2 * 30]  # cap 30 s
            self._tv_slot = (getattr(self, "_tv_slot", -1) + 1) % 4
            k = self._tv_slot
            # the engine's write-bytes route caps at 256 KiB (~2.7 s), so upload a file as a transfer job
            src = USER / f"voice{k}.pcm"
            src.write_bytes(pcm)
            import aiohttp
            if not hasattr(self, "_http"):
                self._http = aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=8))
            async with self._http.post(f"{self.args.engine}/api/transfer/file",
                                       json={"addr": self.args.ps5, "src": str(src),
                                             "dest": f"{self.LINK_DIR}/voice{k}.pcm"}) as r:
                job = (await r.json(content_type=None)).get("job_id")
            if not job:
                log("tv voice: upload not started")
                return
            status = ""
            for _ in range(150):  # up to ~15 s
                await asyncio.sleep(0.1)
                async with self._http.get(f"{self.args.engine}/api/jobs/{job}") as r:
                    st = await r.json(content_type=None)
                status = st.get("status") or (st.get("job") or {}).get("status") or ""
                if status in ("done", "failed", "error", "cancelled"):
                    break
            if status != "done":
                log(f"tv voice: upload {status or 'timed out'}")
                return
            await self.send(f"VOICE {k}")
            if len(pages) > 1 and gen == getattr(self, "_say_gen", 0):
                # page the subtitles across the clip by character share (+0.35 s for the audio port to start)
                dur = len(pcm) / (48000 * 2)
                total = sum(len(p) for p in pages) or 1
                starts, acc = [], 0
                for p in pages:
                    starts.append(0.35 + dur * acc / total if acc else 0.0)
                    acc += len(p)
                asyncio.create_task(self.show_pages(pages, gen, starts))
            return True
        except Exception as e:  # noqa: BLE001
            log(f"tv voice failed: {e}")
        return False

    async def radio_skip(self, n: int) -> None:
        """GTA ignores a skip while the radio is still retuning (3 skips in one frame = 1 station), so send them
        one at a time, ~1.2 s apart."""
        for i in range(max(1, min(n, 10))):
            if i:
                await asyncio.sleep(1.2)
            await self.send("RADIO NEXT")

    async def remember_here(self, label: str) -> None:
        if not self.state.get("pos"):
            await self.speak("I can't see where we are right now. Try again in a sec.")
            return
        item = self.places.add(label, self.state["pos"], self.state.get("clock", ""))
        self.push("places", places=self.places.items)
        await self.speak(f"Got it, I'll remember this place as {item['label']}."
                         + ("" if label else " Rename it on the phone page if you want."))

    async def run_actions(self, actions: list[dict]) -> None:
        marks = any((a or {}).get("type") == "set_blip" for a in actions)
        for a in actions:
            t = a.get("type")
            try:
                if t == "set_blip" and a.get("x") is not None and a.get("y") is not None:
                    self._offer = None
                    # in the background: a safe swap waits 2.5 s, and her reply shouldn't wait for it
                    asyncio.create_task(self.mark_and_route(float(a["x"]), float(a["y"]), float(a.get("z") or 0),
                                                            a.get("label") or ""))
                    if self.guide is not None:
                        g, x, y = self.guide, float(a["x"]), float(a["y"])
                        # marking the next queued stop by hand keeps the rest of the run; anything else starts over
                        # (queue_stop actions after it rebuild the run)
                        keep = g.run[1:] if g.run and math.hypot(g.run[0]["x"] - x, g.run[0]["y"] - y) < 30 else []
                        g.set_target(a.get("label") or "", x, y, float(a.get("z") or 0))
                        g.run = keep
                elif t == "clear_blip":
                    await self.send("CLEARBLIP")
                    await self.send("NATIVE SET_WAYPOINT_OFF")
                    if self.guide is not None:
                        self.guide.clear()
                        self.guide.stop_chain()
                elif t == "queue_stop" and self.guide is not None and a.get("x") is not None and a.get("y") is not None:
                    self.guide.queue(a.get("label") or "", float(a["x"]), float(a["y"]), float(a.get("z") or 0))
                    if self.guide.target is not None:
                        self.guide.target["in_run"] = True
                elif t == "clear_run" and self.guide is not None:
                    self.guide.run = []
                    self.guide.stop_chain()
                elif t in ("mark_done", "not_done") and self.guide is not None:
                    it = self.guide.mark_by_label(a.get("label") or "", self.state.get("pos"), t == "mark_done")
                    log(f"{t}: {it['n'] if it else 'nothing matched'} ({a.get('label')})")
                    if t == "mark_done" and not marks:
                        # the step they were on is done and she didn't mark anything herself: the next queued stop
                        # (or the next chain step) gets the marker
                        nxt = self.guide.after_done(it)
                        if nxt:
                            log(f"next stop: {nxt['label']}")
                            asyncio.create_task(self.next_stop(nxt))
                elif t == "note" and self.life is not None and a.get("label"):
                    self.life.add_fact(a["label"])
                    log(f"note: {a['label']}")
                elif t == "forget_note" and self.life is not None and a.get("label"):
                    self.life.forget_fact(a["label"])
                elif t == "set_goal" and self.life is not None and a.get("label"):
                    self.life.set_goal(a["label"], a.get("x"))
                    log(f"goal: {a['label']} {a.get('x')}")
                elif t in ("goal_done", "drop_goal") and self.life is not None and a.get("label"):
                    self.life.goal_state(a["label"], True if t == "goal_done" else None)
                elif t in ("facts_on", "facts_off") and self.life is not None:
                    self.life.d["fun_facts"] = t == "facts_on"
                    self.life.save()
                elif t in ("alerts_on", "alerts_off") and self.guide is not None:
                    self.guide.store.d["alerts"] = t == "alerts_on"
                    self.guide.store.save()
                elif t == "radio_next":
                    await self.send("RADIO NEXT")
                elif t == "radio_skip" and a.get("x") is not None:
                    asyncio.create_task(self.radio_skip(int(a["x"])))
                elif t == "remember":
                    if self.state.get("pos"):
                        self.places.add(a.get("label") or "", self.state["pos"], self.state.get("clock", ""))
                        self.push("places", places=self.places.items)
                elif t == "forget" and a.get("label"):
                    self.places.forget(a["label"])
                    self.push("places", places=self.places.items)
                elif t in ("come", "follow"):
                    await self.send("LUCIA FOLLOW")  # the game's own Lucia, if the story has her nearby
                elif t == "stay":
                    await self.send("STAY")
                elif t == "dismiss":
                    await self.send("DISMISS")
            except Exception as e:  # noqa: BLE001
                log(f"action {a} failed: {e}")


# ----------------------------------------------------------------------------- web


def build_app(b: Bridge) -> web.Application:
    app = web.Application()

    async def index(_):
        return web.FileResponse(HERE / "web" / "index.html")

    async def events(request):
        resp = web.StreamResponse(headers={"Content-Type": "text/event-stream", "Cache-Control": "no-cache"})
        await resp.prepare(request)
        q: asyncio.Queue = asyncio.Queue()
        b.listeners.add(q)
        try:
            hello = {"type": "hello", "connected": b.connected, "backend": b.backend.name, "state": b.state,
                     "places": b.places.items, "transcript": b.transcript, "ps5": b.args.ps5}
            await resp.write(f"data: {json.dumps(hello)}\n\n".encode())
            while True:
                try:
                    msg = await asyncio.wait_for(q.get(), timeout=15)
                    await resp.write(f"data: {msg}\n\n".encode())
                except asyncio.TimeoutError:
                    await resp.write(b": ping\n\n")
        except (ConnectionResetError, asyncio.CancelledError):
            pass
        finally:
            b.listeners.discard(q)
        return resp

    async def ask(request):
        data = await request.json()
        text = (data.get("text") or "").strip()[:500]
        if text:
            client = re.sub(r"[^A-Za-z0-9_-]", "", str(data.get("client") or ""))[:40]
            asyncio.create_task(b.ask(text, source="web", client=client))
        return web.json_response({"ok": True})

    async def ask_sync(request):
        """For an iPhone Shortcut / Siri: POST {"text": ...} -> {"say": ...} once Lucia has answered."""
        data = await request.json()
        text = (data.get("text") or "").strip()[:500]
        if not text:
            return web.json_response({"say": "I didn't catch that."})
        say = await b.ask(text, source="voice")
        return web.json_response({"say": say})

    async def load(request):
        ok, msg = await b.load_runtime()
        b.push("info", text=msg)
        return web.json_response({"ok": ok, "message": msg})

    async def cmd(request):
        data = await request.json()
        c = data.get("cmd", "")
        if c in ("COME", "FOLLOW 1"):
            await b.send("LUCIA FOLLOW")
        elif c in ("STAY", "DISMISS", "CLEARBLIP", "LUCIA FIND", "LUCIA STOP"):
            await b.send(c)
        elif c == "REMEMBER":
            await b.remember_here((data.get("label") or "").strip()[:60])
        elif c == "BLIPPLACE":
            for p in b.places.items:
                if p["label"] == data.get("label"):
                    asyncio.create_task(b.mark_and_route(float(p["x"]), float(p["y"]), float(p["z"] or 0), p["label"]))
        elif c == "FORGET":
            b.places.forget(data.get("label", ""))
            b.push("places", places=b.places.items)
        elif c == "RENAME":
            b.places.rename(data.get("label", ""), (data.get("to") or "")[:60])
            b.push("places", places=b.places.items)
        else:
            return web.json_response({"ok": False, "error": "unknown command"}, status=400)
        return web.json_response({"ok": True})

    # Mac-rendered speech for the phone page. iOS Safari doesn't expose Premium/Enhanced voices to web pages,
    # so the Mac (which has them) renders each line with `say` to AAC and the page plays the clip.
    tts_voices = {"Zoe (Premium)", "Ava (Premium)"}

    async def tts(request):
        data = await request.json()
        text = (data.get("text") or "").strip()[:1000]
        if not text:
            return web.json_response({"ok": False, "error": "no text"}, status=400)
        if data.get("voice") == "lucia" and b.args.eleven_voice:
            try:
                mp3 = await b.eleven_tts(text, "mp3_44100_128")
                return web.Response(body=mp3, content_type="audio/mpeg", headers={"Cache-Control": "no-store"})
            except Exception as e:  # noqa: BLE001
                log(f"web voice: ElevenLabs failed, using Zoe: {e}")
        if sys.platform != "darwin":  # the page falls back to the browser's own voice
            return web.json_response({"ok": False, "error": "no voice on this computer"}, status=501)
        voice = data.get("voice") if data.get("voice") in tts_voices else "Zoe (Premium)"
        import tempfile
        with tempfile.TemporaryDirectory(prefix="lucia_tts_") as d:
            out = Path(d) / "line.m4a"
            proc = await asyncio.create_subprocess_exec(
                "/usr/bin/say", "-v", voice, "--file-format=m4af", "--data-format=aac", "-o", str(out), "--", text,
                stdout=asyncio.subprocess.DEVNULL, stderr=asyncio.subprocess.PIPE)
            try:
                _, err = await asyncio.wait_for(proc.communicate(), timeout=30)
            except asyncio.TimeoutError:
                proc.kill()
                return web.json_response({"ok": False, "error": "tts timed out"}, status=504)
            if proc.returncode != 0 or not out.exists():
                return web.json_response({"ok": False, "error": (err or b"").decode(errors="replace")[:200]}, status=500)
            audio = out.read_bytes()
        return web.Response(body=audio, content_type="audio/mp4", headers={"Cache-Control": "no-store"})

    app.router.add_post("/tts", tts)
    app.router.add_get("/", index)
    app.router.add_get("/events", events)
    app.router.add_post("/ask", ask)
    app.router.add_post("/cmd", cmd)
    app.router.add_post("/ask_sync", ask_sync)

    async def debug_cmd(request):
        # research only, this Mac only: raw NATIVE / MODS / CLEARBLIP lines to the mod
        if request.remote not in ("127.0.0.1", "::1"):
            return web.json_response({"ok": False, "error": "local only"}, status=403)
        line = ((await request.json()).get("line") or "").strip()
        if not line.split(" ")[0] in ("NATIVE", "MODS", "CLEARBLIP", "SAY"):
            return web.json_response({"ok": False, "error": "not allowed"}, status=400)
        await b.send(line[:480])
        return web.json_response({"ok": True})
    app.router.add_post("/debug_cmd", debug_cmd)
    app.router.add_post("/load", load)
    return app


def tailscale_ip() -> str:
    """This computer's Tailscale address (100.x), if Tailscale is installed and connected."""
    exe = shutil.which("tailscale")
    if not exe and sys.platform == "darwin" and Path("/Applications/Tailscale.app/Contents/MacOS/Tailscale").exists():
        exe = "/Applications/Tailscale.app/Contents/MacOS/Tailscale"
    if not exe:
        return ""
    try:
        out = subprocess.run([exe, "ip", "-4"], capture_output=True, text=True, timeout=5).stdout.split()
    except Exception:  # noqa: BLE001
        return ""
    return next((h for h in out if h.startswith("100.")), "")


async def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ps5", default=env("LUCIA_PS5"), help="the PS5's IP address (LUCIA_PS5 in .env)")
    ap.add_argument("--engine", default=env("PS5UPLOAD_ENGINE", "http://127.0.0.1:19113"),
                    help="the PS5Upload app's local engine (PS5UPLOAD_ENGINE)")
    ap.add_argument("--web-port", type=int, default=int(env("LUCIA_WEB_PORT", "8787")))
    ap.add_argument("--llm", default=env("LUCIA_LLM", "claude-cli"),
                    choices=["claude-cli", "anthropic-api", "openai-api", "codex-cli", "gemini-api", "antigravity-cli"],
                    help="which AI runs Lucia (LUCIA_LLM); see docs/LLM_PROVIDERS.md")
    ap.add_argument("--model", default=env("LUCIA_MODEL"), help="model id override (LUCIA_MODEL)")
    ap.add_argument("--effort", default=env("LUCIA_EFFORT", "low"), choices=["low", "medium", "high"])
    ap.add_argument("--say", action="store_true", default=env_flag("LUCIA_MAC_SPEAKERS"),
                    help="macOS only: also speak replies on this Mac's speakers")
    ap.add_argument("--voice", default=env("LUCIA_MAC_VOICE", "Samantha"), help="macOS voice for --say")
    ap.add_argument("--eleven-voice", default=env("ELEVENLABS_VOICE_ID", "oWjuL7HSoaEJRMDMP3HD"), metavar="VOICE_ID",
                    help="ElevenLabs voice id (ELEVENLABS_VOICE_ID); the key is ELEVENLABS_API_KEY in .env")
    ap.add_argument("--eleven-model", default=env("ELEVENLABS_MODEL", "eleven_flash_v2_5"))
    ap.add_argument("--tv-voice", default=env("LUCIA_MAC_TV_VOICE"), metavar="VOICE",
                    help="macOS only: built-in voice for the TV when ElevenLabs isn't set up")
    ap.add_argument("--ask", help="one-off: ask a question with no PS5 (for testing) and exit")
    args = ap.parse_args()
    if not args.ps5 and not args.ask:
        print("No PS5 address set. Run `lucia setup` (or put LUCIA_PS5=<your PS5's IP> in .env).")
        sys.exit(2)

    backend = pick_backend(args.llm, args.model, args.effort, REPLY_SCHEMA)
    b = Bridge(args=args, places=Places(POI_FILE), backend=backend)
    b.atlas = Atlas(MAP_DATA)
    if not b.atlas.items:
        log("map data: none found in bridge/data. Run the installer again (it downloads it), see data/CREDITS.md.")
    store = DoneStore(USER / "done.json")
    b.atlas.hide = lambda it: is_one_time(it["c"]) and store.is_done(it)
    for k, v in b.atlas.model_names.items():  # more car names for the journal's "vehicle:" line
        b.knowledge.vehicles.setdefault(k, v)
    b.guide = Guide(b.atlas, store, b.knowledge.vehicles)
    b.life = Life(USER / "life.json", b.atlas, store)
    if not b.life.d["story"]:  # first run: seed the story log from what the journal already saw
        j = b.knowledge.j
        seed = [{"t": f"Mission seen: {m['name']}", "k": "mission", "at": m.get("learned") or time.time()}
                for m in (j.get("missions") or {}).values() if m.get("name")]
        seed += [{"t": f"Objective: {o['text']}", "k": "objective", "at": o["at"]} for o in j.get("objectives") or []]
        mn = j.get("mission_now") or {}
        if mn.get("name"):
            seed.append({"t": f"Current story mission: {mn['name']}" + (f" ({mn['objective']})" if mn.get("objective") else ""),
                         "k": "mission", "at": mn.get("at") or time.time()})
        b.life.d["story"] = sorted(seed, key=lambda e: e["at"])
        b.life.save()
    log(f"atlas: {len(b.atlas.items)} places " + ", ".join(f"{k} {v}" for k, v in b.atlas.counts.items()))
    log(f"AI: {backend.name} ({backend.model}, effort {args.effort})")

    if args.ask:
        await b.ask(args.ask, source="cli")
        if hasattr(b, "_http"):
            await b._http.close()
        return

    runner = web.AppRunner(build_app(b))
    await runner.setup()
    # The page is for this computer only by default. LUCIA_PHONE_ACCESS=tailscale also serves it on this computer's
    # Tailscale address (your private network), so your phone can reach it from anywhere you're signed in.
    # Never expose the page to the internet: it can control the game and has no password.
    hosts = ["127.0.0.1"]
    if env("LUCIA_PHONE_ACCESS").lower() == "tailscale":
        for attempt in range(12):  # started at login, Tailscale may not be connected yet: wait up to ~60 s
            ts = tailscale_ip()
            if ts:
                hosts.append(ts)
                break
            if attempt == 0:
                log("web page: waiting for Tailscale (up to 60 s)...")
            await asyncio.sleep(5)
    for h in hosts:
        try:
            await web.TCPSite(runner, h, args.web_port).start()
        except OSError as e:
            log(f"web page: can't listen on {h}: {e}")
    log("web page: " + ", ".join(f"http://{h}:{args.web_port}" for h in hosts)
        + ("  (this computer and your tailnet)" if len(hosts) > 1 else "  (this computer only)"))
    await b.ps5_loop()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        sys.exit(0)
