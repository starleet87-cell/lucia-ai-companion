# PS5 engine

The runtime, mod SDK and loader payload Lucia's console side is built on. Derived from ScriptHook VI (GPL-3.0-or-
later) and modified for Lucia AI Companion in 2026; see [THIRD_PARTY_NOTICES.md](../../THIRD_PARTY_NOTICES.md) for
what changed. License: [../LICENSE](../LICENSE).

| Path | What |
|---|---|
| `sdk/` | mod SDK headers and the CMake build (`ShviMod.cmake`, PS5 toolchain file) |
| `src/engine/` | the portable engine (host, scheduler, drawing) |
| `platforms/ps5/runtime/` | the PS5 runtime linked into the mod (native calls, script hook, overlay, pad, flip) |
| `platforms/ps5/payload/` | the loader payload; Lucia uses `shvi_memprobe.elf` (`make build/shvi_memprobe.elf`) |
| `data/names/` | hash-to-name tables (vehicles, weapons, scripts) the bridge uses for readable names |
