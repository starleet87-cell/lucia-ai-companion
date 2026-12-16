# Lucia's console side (GPL-3.0-or-later)

Everything in this folder is licensed under the GNU General Public License v3.0 or later ([LICENSE](LICENSE)).

| Path | What |
|---|---|
| `mod/lucia_companion.cpp` | the in-game mod: dialogue box, markers, GPS, voice playback, controller mic, game state |
| `engine/` | the PS5 engine the mod and the loader are built on (see [engine/README.md](engine/README.md)) |
| `build.sh` | builds `bin/lucia_companion.elf` and `bin/shvi_memprobe.elf` |
| `bin/` | the built console files (downloaded by the installer from the GitHub release; not in git) |

## Supported game

GTA VI for PS5, title **PPSA38500**, game version **01.002.001**. The loader and the mod use addresses from this
build. Supporting another version means finding those addresses again (see `engine/platforms/ps5/runtime/
game_profile.h` and the `objhook` / `micaddrs` commands in `engine/platforms/ps5/payload/main.c`).

## Building

You only need this to change the console side; the installer downloads release builds.

Needs the ps5-payload-dev SDK (https://github.com/ps5-payload-dev/sdk) with LLVM/clang 15 or newer, CMake 3.20+
and make (macOS or Linux).

```bash
PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk ./ps5/build.sh
```

The bridge uses the files in `ps5/bin/`, so after a build, `lucia start` and **Load Lucia** upload your new mod to
the console automatically (it compares checksums).

## Testing console changes

- Test in story mode, offline, on a save you've backed up.
- Load once per game session; restart the game between loads.
- Say in your pull request which firmware and game version you tested on and what you checked.
