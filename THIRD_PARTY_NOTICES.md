# Third-party notices

## Code included in this repository

### `ps5/engine/` (GPL-3.0-or-later)

The PS5 engine Lucia's console side is built on is derived from **ScriptHook VI** (a script hook and native SDK
for GTA VI story mode), copyright its authors, licensed under the GNU General Public License v3.0 or later. The
full license text is in [ps5/LICENSE](ps5/LICENSE).

Only the parts Lucia needs are included: the mod SDK (`sdk/`), the portable engine (`src/engine/`), the PS5 runtime
(`platforms/ps5/runtime/`), the PS5 loader payload (`platforms/ps5/payload/`) and three name tables
(`data/names/`).

**Modified for Lucia AI Companion (2026):** a code-cave loader that maps the mod into the running game without
ptrace, a resume-safe runtime tick (the mod keeps running while the pause menu and map are open), the objective-text
hook, controller-microphone capture, playback through the game's own audio output, a video-out screen snapshot, GPU
overlay memory limits and diagnostics. The changes are in the files listed above and are distributed under the same
license.

### Build toolchain (not included)

The console files are built with the **ps5-payload-dev SDK** (https://github.com/ps5-payload-dev/sdk), GPL-3.0.

## Tools Lucia works with (not included)

- **PS5Upload** by PhantomPtr (https://github.com/phantomptr/ps5upload), GPL-3.0: moves Lucia's files between the
  computer and the console.
- Python packages installed by the installer: **aiohttp** (Apache-2.0), **Pillow** (MIT-CMU / HPND),
  **anthropic** (MIT).

## Data downloaded at install (not included)

See [bridge/data/CREDITS.md](bridge/data/CREDITS.md).
