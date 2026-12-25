# How Lucia works

```
 PS5                                         your computer
 ┌──────────────────────────────┐            ┌──────────────────────────────────────────────────────┐
 │ GTA VI                        │            │ Lucia bridge (bridge/lucia_bridge.py)                │
 │  └ Lucia mod                  │  files     │  ├ backends.py   the AI (Claude / OpenAI / Gemini)    │
 │     /data/shvi/lucia/         │ <───────>  │  ├ atlas.py      ~20,000 places from map projects     │
 │       state.json  (mod → PC)  │ PS5Upload  │  ├ guide.py      arrivals, runs, chains, heads-ups    │
 │       in.txt      (PC → mod)  │  app       │  ├ life.py       memory, goals, story, fun facts      │
 │       ptt*.wav / voice*.pcm   │            │  ├ game_knowledge.py  journal, objectives, pause map  │
 │ loader payload (on demand)    │            │  └ web/index.html     the control page (:8787)         │
 └──────────────────────────────┘            └──────────────────────────────────────────────────────┘
```

## The pieces

- **The mod** (`ps5/mod/lucia_companion.cpp`) runs inside the game on its script tick. It draws her dialogue box,
  places markers, sets the GPS waypoint, plays her voice through the game's audio, records the controller mic and
  reports the game state.
- **The loader** (`shvi_memprobe.elf`) is a payload the bridge sends to the console's ELF loader (port 9021, via
  PS5Upload) for one job at a time, chosen by `/data/shvi/memprobe_cmd.txt`: `caveload` maps the mod into the
  running game through a code cave, `caverun` starts it, `objhook` hooks objective text, `micaddrs` finds the mic
  functions, `vosnap` saves a screen snapshot. It reports to `/data/shvi/memprobe.txt`.
- **The bridge** polls `state.json` about every 0.6 s, turns changes into events (arrived, wanted level, passing a
  safe...), asks the AI when there's something to say or the player asked something, and writes commands to
  `in.txt`.
- **PS5Upload** (desktop app + console helper payload) moves the files. Its local engine listens on
  `127.0.0.1:19113`.

## File protocol

`state.json` (mod → bridge, rewritten about once a second):

```json
{"boot": 12345, "out": [[17, "ASK where am I?"], [18, "EVT companion_spawned Lucia"]],
 "state": {"player": "Jason", "companion": "Lucia", "pos": [x, y, z], "fwd": [fx, fy], "speed": 0,
           "in_vehicle": false, "vehicle_model": "00000000", "health": 200, "wanted": 0, "clock": "20:30",
           "waypoint": [x, y, z] | null, "blip": [x, y, z] | null, "paused": false, "listening": false, ...}}
```

`boot` changes when the mod (re)starts; `out` carries numbered lines from the mod (`ASK`, `EVT`, `HELLO`).

`in.txt` (bridge → mod, rewritten every command and every 3 s as a heartbeat):

```
HB 42
1797115073118 SAY Lucia|Hey, I'm here.
1797115073160 NATIVE _0x43D5F41AED047FF0 f:-6922.0 f:38.0 f:0.0 i:0
```

Each command has a unique increasing number; the mod runs each number once. Commands: `SAY speaker|text`,
`THINK speaker`, `HIDE ms`, `VOICE slot` (play `voice<slot>.pcm`, 48 kHz s16 mono), `BLIP x y z` (don't use it, see
the safety rules), `CLEARBLIP`,
`NATIVE name args...` (a short whitelist, e.g. the GPS waypoint and `SET_WAYPOINT_OFF`), `MIC ON addrs` / `MIC OFF`,
`RADIO NEXT`, `LUCIA FOLLOW`, `STAY`, `DISMISS`.

## Safety rules (learned the hard way)

1. **No sockets inside the game process.** They froze the game. Files only.
2. **Load once per game session.** A second `caveload` into the same running game crashes it. The bridge records
   the game's process id in `user/injected.json` and refuses a second load.
3. **Only use the game's own waypoint.** Creating a separate marker icon (`BLIP`) crashed the game in 3 of 81 calls.
   `mark_and_route` clears the old waypoint, waits 2.5 s, then sets the new one, one at a time.
4. **Few screen captures.** A long burst of snapshots preceded a whole-console crash. The pause-map reader is capped
   and backs off when the screen doesn't change.
5. **The pause menu stops the game's frame counter.** The runtime also ticks on wall time so the mod keeps running
   while the map is open.
6. **Story mode, offline.** Keep the console off PSN; Lucia is only meant for single-player.

## The AI turn

Each turn the bridge builds `<game_state>` (position, waypoint, marker, nearby places with distance and direction,
the active task or chain, memory, the story so far) and sends it with Lucia's persona (`PERSONA` in
`lucia_bridge.py`) and the last few messages. The model answers with JSON: `{"say": "...", "actions": [...]}`.
Actions include `set_blip`, `queue_stop`, `mark_done`, `look` (take a screenshot and answer again with it),
`search_web` (answer again with web search on), `find_place` (answer again with the whole map's matches for a name), `remember`, `note`, `set_goal` and more (`ACTION_TYPES`).
