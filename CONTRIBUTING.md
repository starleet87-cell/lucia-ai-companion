# Contributing to Lucia

Thanks for helping. Lucia is a community project: new features, fixes, translations, other AI providers and better
docs are all welcome.

## Ground rules

- **No jailbreak, exploit or game-file content.** Don't add code, links or instructions for jailbreaking a
  console, decrypting or obtaining games, or bypassing protections. Pull requests that do will be closed.
- **Offline story mode only.** Nothing that works online, touches other players, or helps cheat in multiplayer.
- **No secrets.** Never commit API keys, tokens, `.env` files, logs or anything personal (IP addresses, names,
  account ids). The CI scans every pull request and fails on secrets.
- **Respect the voices and the writing.** Lucia speaks in her own words. Don't add the game's script or dialogue,
  and don't clone a real person's voice; use stock voices.
- **Keep the console safe.** The game is fragile. Don't add sockets inside the game process, don't load anything
  twice into one game session, and keep screen captures rare (see docs/ARCHITECTURE.md, "Safety rules").
- **Credit data and code.** New data sources need a license that allows reuse, and an entry in
  `bridge/data/CREDITS.md`.

## How to contribute

1. Open an issue first for anything bigger than a small fix, so we can agree on the approach.
2. Fork the repo and branch from **`develop`** (not `main`).
3. Make the change. Keep it focused: one feature or fix per pull request.
4. Test it:
   - `python -m unittest discover -s tests` (runs without a PS5)
   - for console-side changes, say in the pull request what you tested in-game, on which firmware and game version
5. Open the pull request **against `develop`** and fill in the template.

## What happens next

1. **Automated checks** run: tests, a secret scan and an AI code review that looks for security problems (keys,
   network exposure, unsafe commands, anything that could hurt a console or a user's computer) and bugs. Its
   comments are advice; a maintainer makes the decision.
2. **A maintainer reviews** the change. Console-side (`ps5/`) changes need an in-game test before they're merged.
3. Approved pull requests are **merged into `develop`**.
4. **Every week** `develop` is released to `main` as a new version with release notes. If nothing changed that
   week, there's no release.

## Code layout

| Path | What | License |
|---|---|---|
| `bridge/` | the computer side: the AI agent, game logic, web page, installer CLI | Apache-2.0 |
| `ps5/mod/` | the in-game mod | GPL-3.0-or-later |
| `ps5/engine/` | the PS5 engine the mod and loader are built on | GPL-3.0-or-later |
| `docs/` | documentation | Apache-2.0 |
| `tests/` | tests that run without a console | Apache-2.0 |

By contributing you agree that your contribution is licensed under the license of the files you change
(Apache-2.0 outside `ps5/`, GPL-3.0-or-later inside it).

## Style

- Python 3.10+, standard library first. New dependencies need a good reason.
- Comments explain *why*, not *what*.
- Lucia's replies are short and spoken: keep prompts in that spirit.
- Be kind in reviews and issues (see [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md)).
