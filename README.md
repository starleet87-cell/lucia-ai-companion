<h1 align="center">Lucia AI Companion</h1>

<p align="center">
  <b>An AI companion that rides along with you in GTA VI on PS5.</b><br>
  She talks with you, sees your screen, knows the map, sets your GPS and remembers how you play.
</p>

<p align="center">
  <img alt="license" src="https://img.shields.io/badge/license-Apache--2.0%20%2B%20GPL--3.0%20(ps5%2F)-blue">
  <img alt="platform" src="https://img.shields.io/badge/runs%20on-macOS%20%7C%20Windows%20%7C%20Linux-lightgrey">
  <img alt="game" src="https://img.shields.io/badge/GTA%20VI-PS5%20PPSA38500%20v01.002.001-orange">
  <img alt="status" src="https://img.shields.io/badge/status-community%20project-green">
</p>

https://github.com/user-attachments/assets/73c84edf-3659-48e8-af6f-8942ab99879d

<p align="center">
  <a href="docs/demo/README.md"><img alt="She actually talks back" src="docs/demo/slides/02.jpg" width="260"></a>
  <a href="docs/demo/README.md"><img alt="She knows the whole map" src="docs/demo/slides/04.jpg" width="260"></a>
  <a href="docs/demo/README.md"><img alt="Take me there. Done." src="docs/demo/slides/05.jpg" width="260"></a>
  <br>
  <a href="docs/demo/README.md">See all 10 demo slides</a>
</p>

> [!CAUTION]
> **Use at your own risk.** This is an unofficial fan project, not affiliated with or endorsed by Rockstar Games,
> Take-Two Interactive or Sony Interactive Entertainment. It needs a jailbroken PS5 and changes a running game.
> That can break the game's or console's terms of service, get your account banned, corrupt saves or crash
> the game or the console. **The authors and contributors accept no responsibility or liability for how you use
> this software or for anything that happens because you used it.** It is provided "as is", without warranty of
> any kind. Read [DISCLAIMER.md](DISCLAIMER.md) before installing.

> [!IMPORTANT]
> **We don't provide any guidance on jailbreaking a PS5, and we don't provide or help obtain game files.** You need
> your own legally purchased copy of GTA VI and a console you've already set up yourself. There are plenty of
> public guides on jailbreaking; do your own research before you install Lucia. Issues asking how to jailbreak, or
> where to get the game, will be closed.

---

## What Lucia does

- **Talks with you, out loud.** Her lines appear in a dialogue box on the TV and play through the PS5 audio in a
  natural voice (ElevenLabs). Hold a conversation by pressing the controller's **mute button** to talk, from the
  web page on your phone, or from the in-game menu (**L1+R3**).
- **Sees your screen.** Ask "what's this car?" or "where's that on my map?" and she takes a look.
- **Knows Leonida.** About 20,000 places from community map projects: shops, safes with their codes, hunting
  spots, gang hideouts, rare cars, collectibles, the Vice City portal steps and more, with distance and direction
  from where you're standing.
- **Sets your GPS.** "Take me to the nearest ATM" puts a marker on the map and sets it as your GPS destination.
  Multi-stop runs ("hit three safes") and ordered chains (the portal substations) advance as you finish each step.
- **Stays on task.** Once you've agreed on where to go, she won't pitch other things until it's done. When you're
  free-roaming, she points out good finds as you pass them.
- **Keeps track.** Places you've done, places you asked her to remember, your goals ("get to $1M"), what you like,
  the story so far. She picks up where you left off next session.
- **Mission co-pilot.** Reads new objectives and gives a short practical tip; tactical advice when your wanted
  level rises.
- **Looks things up.** "Check online how the portal works": she searches the web and answers in a few sentences.
- **Fun facts.** Passing a landmark modelled on a real place? She mentions it as a text-only line.

Lucia runs on your computer (the "bridge") and on the console (a small mod). The bridge does the thinking with the
AI you choose. The two talk through small files that the PS5Upload app moves over your home network.

```
 PS5: GTA VI + Lucia mod  <--- files over your network (PS5Upload app) --->  your computer: Lucia bridge
                                                                                 |        |        |
                                                                              your AI  ElevenLabs  web page
                                                                                       (voice)   (phone/PC)
```

---

## Prerequisites

You need **all** of these before installing. We don't support or distribute the console-side tools; install and
update them yourself.

### The console
- **A jailbroken PS5.** Tested on firmware **13.60**. Other firmwares are untested. We don't explain
  how to jailbreak; research it yourself.
- **These payloads running on the console**, installed and started with your payload manager of choice. We only
  name them; how you install them is up to you:
  1. **An ELF loader** listening on port **9021** (comes with most jailbreak setups).
  2. **Kstuff** (Kstuff Lite) for your firmware. Tested with *Kstuff Lite 1.15-dr-test3-stable* on 13.60.
  3. **The PS5Upload helper payload**, which the PS5Upload desktop app uses to reach the console.
- **GTA VI for PS5, title PPSA38500, game version 01.002.001.** Lucia's console side uses addresses specific to this
  build; other versions or regions won't load (the bridge refuses them). Your own legally purchased copy.
- **Story mode, offline.** Keep the console off PSN while using Lucia. Never use it online.

### Your computer (macOS, Windows or Linux, on the same network as the PS5)
- **Python 3.10 or newer** ([python.org](https://www.python.org/downloads/)).
- **The PS5Upload desktop app** ([github.com/phantomptr/ps5upload](https://github.com/phantomptr/ps5upload)),
  open and connected to your PS5 while you play.
- **An AI for Lucia's brain**, one of:

  | Option | What you need | Where you sign in | Status |
  |---|---|---|---|
  | `claude-cli` | Claude Pro or Max subscription | install [Claude Code](https://claude.com/claude-code), run `claude` once, sign in | **recommended, tested** |
  | `anthropic-api` | Anthropic API key (pay per use) | [console.anthropic.com](https://console.anthropic.com) > API keys; paste it into the setup wizard | tested |
  | `openai-api` | OpenAI API key (pay per use) | [platform.openai.com/api-keys](https://platform.openai.com/api-keys); paste it into the setup wizard | experimental |
  | `codex-cli` | ChatGPT Plus or Pro subscription | `npm install -g @openai/codex`, then `codex login` > Sign in with ChatGPT | experimental |
  | `gemini-api` | Gemini API key | [aistudio.google.com/apikey](https://aistudio.google.com/apikey); paste it into the setup wizard | experimental |
  | `antigravity-cli` | Google account (free, or Google AI Pro/Ultra) | install [Antigravity CLI](https://antigravity.google/docs/install), run `agy login` | experimental, can't see the screen |

  Details, costs and model choices: [docs/LLM_PROVIDERS.md](docs/LLM_PROVIDERS.md). *Experimental* means the code
  follows the provider's official docs but hasn't been confirmed in-game yet; reports welcome.
- **An ElevenLabs account** for her voice and for the controller mic (recommended, not required)
  ([elevenlabs.io](https://elevenlabs.io)). Create an API key with Text to Speech and Speech to Text access. The
  default voice is the stock library voice **"Lina"**: in ElevenLabs open the Voice Library, search "Lina" and add
  it to your voices (or pick any voice you like). The Starter plan is enough for regular play. Without ElevenLabs,
  Lucia still works with on-screen text and you talk to her from the web page.
- **Optional: [Tailscale](https://tailscale.com)** on the computer and your phone, to use the web page from your
  phone anywhere on your private network.

---

## Install (one command)

**macOS / Linux**, in Terminal:

```bash
curl -fsSL https://raw.githubusercontent.com/starleet87-cell/lucia-ai-companion/main/install.sh | bash
```

**Windows**, in PowerShell:

```powershell
irm https://raw.githubusercontent.com/starleet87-cell/lucia-ai-companion/main/install.ps1 | iex
```

(Or download the release zip and double-click `install.cmd` on Windows, or run `./install.sh` on macOS/Linux.)

The installer puts Lucia in `~/lucia-ai-companion` (Windows: `%USERPROFILE%\lucia-ai-companion`). It:

1. makes a private Python environment there and installs Lucia's Python packages into it (no admin rights);
2. downloads the two console files from this repo's GitHub release (checksums verified) and the community map data
   from the original projects;
3. runs the **setup wizard**, which asks for your PS5's IP address, which AI to use (and its key, if it uses one)
   and your ElevenLabs key. Keys are typed hidden and saved **only** in the `.env` file in Lucia's folder on your
   computer. Nothing is sent anywhere except to the service the key belongs to.

Change settings any time with `lucia setup`. Check everything with `lucia doctor`.

---

## Play

1. Console: payloads running (see above). Start GTA VI and load into **story mode** gameplay.
2. Computer: open the PS5Upload app and connect it to your PS5.
3. Start Lucia:
   - macOS / Linux: `~/lucia-ai-companion/lucia start`
   - Windows: `%USERPROFILE%\lucia-ai-companion\lucia.cmd start`
4. Open **http://localhost:8787** and press **Load Lucia into the game**. The first time, the bridge copies the mod
   to the console (`/data/shvi/mods/`). Loading takes about 30 seconds; she says hi when she's in.
   **Load her once per game session.** A second load into the same running game crashes it; the bridge refuses
   to do that, but if you restart the bridge mid-session, don't press Load again until you've restarted the game.
5. Talk: press the controller's **mute button**, speak, press it again. Or type/talk on the web page. In game,
   **L1+R3** opens Lucia's menu (preset questions, companion commands, remember this spot, clear marker).

Things to try: *"Where's the nearest ATM?"* · *"Any safes around here?"* · *"Look at my map, where's the
marker?"* · *"Let's do the Vice City portal, mark the first step"* · *"Remember this spot as home"* ·
*"My goal is a million dollars"* · *"Check online how hunting works"*.

---

## Privacy

- **Your AI provider** receives what Lucia needs to answer: your question, the live game state (position, wanted
  level, nearby places...), the recent conversation and, when she looks, a screenshot of the game.
- **ElevenLabs** receives her lines to turn into speech, and your controller-mic recordings to turn into text.
- **Web searches** contain only game words, never anything about you.
- **Everything else stays on your computer** in Lucia's `user/` folder: saved places, the done list, her memory of
  you, logs. Delete that folder to reset her.
- The web page listens only on this computer (and your Tailscale address if you turn that on). It has no password:
  **never expose port 8787 to the internet.**

---

## Settings (`.env`)

`lucia setup` writes these; you can also edit `.env` by hand ([.env.example](.env.example) lists them all).

| Setting | What it does |
|---|---|
| `LUCIA_PS5` | your PS5's IP address |
| `PS5UPLOAD_ENGINE` | the PS5Upload app's local engine (default `http://127.0.0.1:19113`) |
| `LUCIA_LLM` | which AI: `claude-cli`, `anthropic-api`, `openai-api`, `codex-cli`, `gemini-api`, `antigravity-cli` |
| `LUCIA_MODEL` | override the model (blank = Lucia's default for that AI) |
| `ANTHROPIC_API_KEY` / `OPENAI_API_KEY` / `GEMINI_API_KEY` | the key for the API options |
| `ELEVENLABS_API_KEY`, `ELEVENLABS_VOICE_ID`, `ELEVENLABS_MODEL` | her voice (and the controller mic) |
| `LUCIA_PHONE_ACCESS` | `tailscale` to also serve the page on your Tailscale address |

---

## Help

- `lucia doctor` checks the setup and says what's missing.
- [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md): the common problems (she won't load, no voice, the game
  froze, the console can't be reached).
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): how the pieces fit, the file protocol, safety rules learned the
  hard way.
- Bugs and ideas: [GitHub Issues](../../issues). Please include `lucia doctor` output and `user/bridge.log`
  (remove anything personal first). Never post your `.env`.

---

## Contributing

Pull requests are welcome: new features, other languages, other AI providers, fixes. Read
[CONTRIBUTING.md](CONTRIBUTING.md) first.

Every pull request runs automated checks (tests and a secret scan) and gets an AI-assisted safety and code review
by a maintainer before it's merged. Approved changes are
merged into the `develop` branch and **released weekly** to `main` with release notes. Security issues: see
[SECURITY.md](SECURITY.md), not public issues.

---

## License

- Everything outside `ps5/` (the bridge, the AI agent, the web page, the installers, the docs) is licensed under
  the **Apache License 2.0** ([LICENSE](LICENSE)).
- `ps5/` (the console mod, the loader and the PS5 engine they're built on) is licensed under the **GNU General
  Public License v3.0 or later** ([ps5/LICENSE](ps5/LICENSE)), because it builds on GPL-3.0 code.
- The map data is downloaded from its original projects and stays under their licenses; see
  [bridge/data/CREDITS.md](bridge/data/CREDITS.md). Third-party code is listed in
  [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

**Map data credits:** GTA VI Landmarks Data (CC BY 4.0) — https://map.gtadb.org · Map data from Open GTA 6 Map
(fbritoferreira), CC BY 4.0 · GTAVIMap by jeanropke.

*Grand Theft Auto, GTA VI, Lucia, Leonida and Vice City are trademarks of Take-Two Interactive Software, Inc. This
project uses those names only to say which game it works with. Lucia here is an AI character inspired by the
game's setting; she doesn't use the game's dialogue or the voice actor's voice.*
