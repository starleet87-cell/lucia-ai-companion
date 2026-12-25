# Changelog

All notable changes, newest first. Releases are weekly (see CONTRIBUTING.md).

## 0.3.0 (2026-12-25)

- Lucia finds places by name in her whole map

## 0.2.0 (2026-12-21)

- Lucia asks before marking a place on her own events

## 0.1.1 (2026-12-19)

- Fixed a game crash that could happen when Lucia marked a place on the map. She now sets only the game's own
  waypoint, with its GPS route, instead of also drawing a second marker.
- Added a demo video and slides to the README.

## 0.1.0 (first public release)

- Lucia talks, listens through the controller mic, sees the screen, knows about 20,000 places, sets GPS
  destinations, runs multi-stop runs and ordered chains (Vice City portal), stays on an agreed task, tracks done
  places, remembers you across sessions, gives mission and wanted-level tips, searches the web and mentions
  real-world landmarks.
- One-command installers for macOS, Linux and Windows, with a setup wizard and `lucia doctor`.
- AI options: Claude subscription (Claude Code), Anthropic API (tested); OpenAI API, ChatGPT subscription (Codex
  CLI), Gemini API, Google account (Antigravity CLI) (experimental).
- The bridge uploads the mod to the console automatically and refuses unsupported game versions.
