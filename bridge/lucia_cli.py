#!/usr/bin/env python3
"""The `lucia` command: install, set up, check and start the Lucia AI companion.

    lucia install   download the console files and the map data, then run setup (the installer runs this)
    lucia setup     the setup wizard: your PS5, the AI you want, the voice; writes .env
    lucia doctor    checks everything and says what's missing
    lucia start     starts Lucia (the bridge); open http://localhost:8787 and press "Load Lucia into the game"
    lucia update    get the newest Lucia release (code, console files, map data)

Works the same on macOS, Windows and Linux. Uses only the Python standard library until `start`.
"""

from __future__ import annotations

import getpass
import hashlib
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import urllib.error
import urllib.request
from pathlib import Path

BRIDGE = Path(__file__).resolve().parent
ROOT = BRIDGE.parent
ENV_FILE = ROOT / ".env"
PS5_BIN = ROOT / "ps5" / "bin"
MAP_DATA = BRIDGE / "data"
VERSION = (ROOT / "VERSION").read_text(encoding="utf-8").strip() if (ROOT / "VERSION").exists() else "dev"

# The GitHub repo releases come from (owner/name). Forks: set LUCIA_REPO in your environment.
REPO = os.environ.get("LUCIA_REPO") or "starleet87-cell/lucia-ai-companion"
PS5_FILES = ["lucia_companion.elf", "shvi_memprobe.elf"]

# Community map data, downloaded from the original projects (see bridge/data/CREDITS.md for licenses)
MAP_FILES = {
    "gtadb/landmarks_vi.json": "https://raw.githubusercontent.com/rolux/gtadb.org/HEAD/map/data/6/landmarks.json",
    "og6/locations.json": "https://raw.githubusercontent.com/fbritoferreira/gta6/HEAD/public/data/locations.json",
    "og6/categories.json": "https://raw.githubusercontent.com/fbritoferreira/gta6/HEAD/public/data/categories.json",
    "gtavimap/en.json": "https://jeanropke.github.io/GTAVIMap/locales/en.json",
    "gtavimap/native-vehicle-spawns.json": "https://jeanropke.github.io/GTAVIMap/data/gtavi/native-vehicle-spawns.json",
}

LLMS = {
    "claude-cli": ("Claude subscription (Pro/Max) via Claude Code", "recommended; tested"),
    "anthropic-api": ("Anthropic API key", "tested"),
    "openai-api": ("OpenAI API key", "experimental"),
    "codex-cli": ("ChatGPT subscription (Plus/Pro) via Codex CLI", "experimental"),
    "gemini-api": ("Google Gemini API key", "experimental"),
    "antigravity-cli": ("Google account / Google AI Pro or Ultra via Antigravity CLI", "experimental, no screen reading"),
}

UA = {"User-Agent": "lucia-ai-companion-installer"}


# ----------------------------------------------------------------------------- small helpers

def say(msg: str = "") -> None:
    print(msg, flush=True)


def ok(msg: str) -> None:
    say(f"  [ok]   {msg}")


def warn(msg: str) -> None:
    say(f"  [!!]   {msg}")


def ask(prompt: str, default: str = "") -> str:
    shown = f" [{default}]" if default else ""
    try:
        v = input(f"{prompt}{shown}: ").strip()
    except EOFError:
        v = ""
    return v or default


def ask_secret(prompt: str, have: bool) -> str:
    hint = " (press Enter to keep the one you saved)" if have else ""
    try:
        return getpass.getpass(f"{prompt}{hint}: ").strip()
    except EOFError:
        return ""


def yes(prompt: str, default: bool = True) -> bool:
    v = ask(f"{prompt} ({'Y/n' if default else 'y/N'})").lower()
    return default if not v else v.startswith("y")


def read_env() -> dict[str, str]:
    out: dict[str, str] = {}
    if ENV_FILE.exists():
        for line in ENV_FILE.read_text(encoding="utf-8").splitlines():
            if "=" in line and not line.lstrip().startswith("#"):
                k, v = line.split("=", 1)
                v = re.sub(r"(^|\s+)#.*$", "", v).strip()  # inline comment
                if len(v) >= 2 and v[0] == v[-1] and v[0] in "\"'":
                    v = v[1:-1]
                out[k.strip()] = v
    return out


def write_env(values: dict[str, str]) -> None:
    lines = ["# Lucia settings, written by `lucia setup`. Holds your keys: never share or commit this file.", ""]
    lines += [f"{k}={v}" for k, v in values.items() if v != ""]
    ENV_FILE.write_text("\n".join(lines) + "\n", encoding="utf-8")
    try:
        os.chmod(ENV_FILE, stat.S_IRUSR | stat.S_IWUSR)  # owner only (no effect on Windows)
    except OSError:
        pass


def fetch(url: str, timeout: int = 60) -> bytes:
    req = urllib.request.Request(url, headers=UA)
    with urllib.request.urlopen(req, timeout=timeout) as r:  # noqa: S310 - fixed https URLs
        return r.read()


def http_json(url: str, timeout: int = 8) -> dict:
    return json.loads(fetch(url, timeout).decode("utf-8"))


# ----------------------------------------------------------------------------- downloads

def fetch_ps5(force: bool = False) -> bool:
    """The two console files from the GitHub release that matches this version (checksums verified)."""
    PS5_BIN.mkdir(parents=True, exist_ok=True)
    if not force and all((PS5_BIN / f).exists() for f in PS5_FILES):
        ok("console files already here (ps5/bin)")
        return True
    if "__" in REPO:
        warn("this copy doesn't know its GitHub repo yet; build the console files yourself (ps5/README.md)")
        return False
    tag = f"v{VERSION}" if VERSION != "dev" else "latest"
    api = f"https://api.github.com/repos/{REPO}/releases/" + ("latest" if tag == "latest" else f"tags/{tag}")
    try:
        rel = http_json(api, timeout=20)
    except Exception as e:  # noqa: BLE001
        warn(f"couldn't read the release {tag} of {REPO}: {e}")
        return False
    assets = {a["name"]: a["browser_download_url"] for a in rel.get("assets", [])}
    if "SHA256SUMS" not in assets or not all(f in assets for f in PS5_FILES):
        warn(f"release {rel.get('tag_name')} doesn't have the console files")
        return False
    sums = {}
    for line in fetch(assets["SHA256SUMS"]).decode().splitlines():
        parts = line.split()
        if len(parts) == 2:
            sums[parts[1].lstrip("*")] = parts[0].lower()
    for f in PS5_FILES:
        data = fetch(assets[f], timeout=120)
        if hashlib.sha256(data).hexdigest() != sums.get(f):
            warn(f"{f}: checksum doesn't match the release's SHA256SUMS; not saved")
            return False
        (PS5_BIN / f).write_bytes(data)
    ok(f"console files from release {rel.get('tag_name')} (checksums verified)")
    return True


def fetch_data(force: bool = False) -> bool:
    good = True
    for rel, url in MAP_FILES.items():
        dest = MAP_DATA / rel
        if dest.exists() and not force:
            continue
        dest.parent.mkdir(parents=True, exist_ok=True)
        try:
            data = fetch(url, timeout=120)
            json.loads(data.decode("utf-8"))  # must be valid JSON
            dest.write_bytes(data)
        except Exception as e:  # noqa: BLE001
            warn(f"map data {rel}: {e}")
            good = False
    if good:
        ok("map data (GTA VI Landmarks Data, Open GTA 6 Map, GTAVIMap; see bridge/data/CREDITS.md)")
    return good


# ----------------------------------------------------------------------------- setup wizard

def llm_help(kind: str) -> None:
    say()
    if kind == "claude-cli":
        say("  Claude subscription: install Claude Code (https://claude.com/claude-code), then run `claude` once")
        say("  in a terminal and sign in with your Claude Pro/Max account. Lucia uses that sign-in; no key is stored.")
        say("  Check: `claude -p \"say hi\"` prints a reply.")
    elif kind == "anthropic-api":
        say("  Anthropic API: create a key at https://console.anthropic.com (Settings > API keys).")
        say("  It's billed per use. The key is saved only in .env on this computer.")
    elif kind == "openai-api":
        say("  OpenAI API: create a key at https://platform.openai.com/api-keys. Billed per use. Saved only in .env.")
    elif kind == "codex-cli":
        say("  ChatGPT subscription: install Node.js 18+, then `npm install -g @openai/codex`, then run")
        say("  `codex login` and choose \"Sign in with ChatGPT\". Lucia uses that sign-in; no key is stored.")
    elif kind == "gemini-api":
        say("  Gemini API: create a key at https://aistudio.google.com/apikey. Saved only in .env.")
    elif kind == "antigravity-cli":
        say("  Google account (free, or Google AI Pro/Ultra): install Google's Antigravity CLI")
        say("  (https://antigravity.google/docs/install), then run `agy login` once and continue with Google.")
        say("  Lucia uses that sign-in; no key is stored. (Google moved personal sign-in from Gemini CLI to")
        say("  Antigravity CLI in June 2026.) With this option Lucia can't look at your screen.")


def setup() -> int:
    env = read_env()
    say()
    say("Lucia setup. Press Enter to keep the value in [brackets]. Keys you type are hidden and saved only in")
    say(f"{ENV_FILE} on this computer.")

    say("\n1) Your PS5")
    say("   The console's IP address (PS5: Settings > Network > View Connection Status > IPv4 Address).")
    env["LUCIA_PS5"] = ask("   PS5 IP address", env.get("LUCIA_PS5", ""))
    say("   Lucia talks to the console through the PS5Upload app (https://github.com/phantomptr/ps5upload).")
    say("   Keep it open on this computer and connected to your PS5.")
    env["PS5UPLOAD_ENGINE"] = ask("   PS5Upload engine address", env.get("PS5UPLOAD_ENGINE", "http://127.0.0.1:19113"))

    say("\n2) The AI that runs Lucia")
    keys = list(LLMS)
    for i, k in enumerate(keys, 1):
        say(f"   {i}. {LLMS[k][0]}  ({LLMS[k][1]})")
    cur = env.get("LUCIA_LLM", "claude-cli")
    pick = ask("   Choose 1-6", str(keys.index(cur) + 1 if cur in keys else 1))
    try:
        kind = keys[int(pick) - 1]
    except (ValueError, IndexError):
        kind = cur if cur in keys else "claude-cli"
    env["LUCIA_LLM"] = kind
    llm_help(kind)
    key_name = {"anthropic-api": "ANTHROPIC_API_KEY", "openai-api": "OPENAI_API_KEY",
                "gemini-api": "GEMINI_API_KEY"}.get(kind)
    if key_name:
        v = ask_secret(f"   Paste your {key_name}", bool(env.get(key_name)))
        if v:
            env[key_name] = v
    model = ask("   Model id (Enter = Lucia's default for this AI)", env.get("LUCIA_MODEL", ""))
    env["LUCIA_MODEL"] = model

    say("\n3) Lucia's voice (ElevenLabs, recommended)")
    say("   Without it Lucia still talks in on-screen text. Get a key at https://elevenlabs.io (Profile > API keys);")
    say("   the key needs Text to Speech and Speech to Text (the controller mic) access.")
    v = ask_secret("   Paste your ELEVENLABS_API_KEY (Enter to skip)", bool(env.get("ELEVENLABS_API_KEY")))
    if v:
        env["ELEVENLABS_API_KEY"] = v
    if env.get("ELEVENLABS_API_KEY"):
        say("   The default voice is the stock library voice \"Lina\". Add it once in ElevenLabs: Voice Library,")
        say("   search \"Lina\", Add to my voices. Or paste the id of any voice you like.")
        env["ELEVENLABS_VOICE_ID"] = ask("   Voice id", env.get("ELEVENLABS_VOICE_ID", "oWjuL7HSoaEJRMDMP3HD"))
        env["ELEVENLABS_MODEL"] = ask("   Voice model", env.get("ELEVENLABS_MODEL", "eleven_flash_v2_5"))

    say("\n4) Talking from your phone (optional)")
    say("   The control page is for this computer only. With Tailscale (https://tailscale.com) on this computer and")
    say("   your phone, the page is also served on your private Tailscale address. Never open it to the internet.")
    on = yes("   Serve the page on Tailscale too?", env.get("LUCIA_PHONE_ACCESS", "") == "tailscale")
    env["LUCIA_PHONE_ACCESS"] = "tailscale" if on else ""

    write_env(env)
    say(f"\nSaved {ENV_FILE}.")
    say("Next: `lucia doctor` to check everything, then `lucia start`.")
    return 0


# ----------------------------------------------------------------------------- doctor

def doctor() -> int:
    env = {**read_env(), **{k: v for k, v in os.environ.items() if k.startswith(("LUCIA_", "PS5UPLOAD_"))}}
    bad = 0
    say(f"Lucia {VERSION} on {sys.platform}, Python {sys.version.split()[0]}")
    if sys.version_info < (3, 10):
        warn("Python 3.10 or newer is needed")
        bad += 1
    for mod in ("aiohttp", "PIL"):
        try:
            __import__(mod)
            ok(f"python package {mod}")
        except ImportError:
            warn(f"python package {mod} missing: run the installer again")
            bad += 1
    for f in PS5_FILES:
        if (PS5_BIN / f).exists():
            ok(f"console file ps5/bin/{f}")
        else:
            warn(f"console file ps5/bin/{f} missing: `lucia update`, or build it (ps5/README.md)")
            bad += 1
    if all((MAP_DATA / r).exists() for r in MAP_FILES):
        ok("map data")
    else:
        warn("map data missing: `lucia update`")
        bad += 1
    if not ENV_FILE.exists():
        warn("no settings yet: run `lucia setup`")
        return 1
    kind = env.get("LUCIA_LLM", "claude-cli")
    exe = {"claude-cli": "claude", "codex-cli": "codex", "antigravity-cli": "agy"}.get(kind)
    key = {"anthropic-api": "ANTHROPIC_API_KEY", "openai-api": "OPENAI_API_KEY", "gemini-api": "GEMINI_API_KEY"}.get(kind)
    if exe:
        found = shutil.which(exe) or (exe == "claude" and (Path.home() / ".local/bin/claude").exists())
        (ok if found else warn)(f"AI: {LLMS[kind][0]}: `{exe}` {'found' if found else 'not found (see lucia setup)'}")
        bad += 0 if found else 1
    elif key:
        (ok if env.get(key) else warn)(f"AI: {LLMS[kind][0]}: {key} {'set' if env.get(key) else 'missing'}")
        bad += 0 if env.get(key) else 1
    if env.get("ELEVENLABS_API_KEY"):
        ok("voice: ElevenLabs key set")
    else:
        say("  [--]   voice: no ElevenLabs key (text only; fine)")
    engine = env.get("PS5UPLOAD_ENGINE", "http://127.0.0.1:19113")
    ps5 = env.get("LUCIA_PS5", "")
    if not ps5:
        warn("no PS5 address: `lucia setup`")
        bad += 1
    try:
        st = http_json(f"{engine}/api/ps5/status?host={ps5}", timeout=10)
        ok(f"PS5Upload app reachable, console {ps5} answers" if not st.get("error") else f"PS5Upload: {st.get('error')}")
    except urllib.error.HTTPError as e:
        try:
            msg = json.loads(e.read().decode()).get("error", "")
        except Exception:  # noqa: BLE001
            msg = str(e)
        warn(f"PS5Upload app reachable, but the console: {msg[:160]}")
        bad += 1
    except Exception as e:  # noqa: BLE001
        warn(f"PS5Upload app not reachable at {engine} ({e}). Open the app and connect it to your PS5.")
        bad += 1
    say("\nAll good. `lucia start`" if not bad else f"\n{bad} thing(s) to fix above.")
    return 0 if not bad else 1


# ----------------------------------------------------------------------------- start / install / update

def start(extra: list[str]) -> int:
    return subprocess.call([sys.executable, str(BRIDGE / "lucia_bridge.py"), *extra])


def install(skip_setup: bool = False) -> int:
    say("Downloading what Lucia needs...")
    fetch_ps5()
    fetch_data()
    if not ENV_FILE.exists() and not skip_setup:
        setup()
    elif not skip_setup:
        say("Settings already there (.env). Change them any time with `lucia setup`.")
    say()
    return doctor()


def update() -> int:
    if (ROOT / ".git").exists() and shutil.which("git"):
        r = subprocess.call(["git", "-C", str(ROOT), "pull", "--ff-only"])
        if r != 0:
            warn("git pull failed (local changes?). Fix that, then run `lucia update` again.")
            return r
        pip = [sys.executable, "-m", "pip", "install", "-q", "-r", str(BRIDGE / "requirements.txt")]
        subprocess.call(pip)
    else:
        say("This copy isn't a git checkout: download the newest release and run its installer instead.")
    global VERSION
    VERSION = (ROOT / "VERSION").read_text(encoding="utf-8").strip() if (ROOT / "VERSION").exists() else "dev"
    fetch_ps5(force=True)
    fetch_data(force=True)
    return 0


def main(argv: list[str]) -> int:
    cmd = argv[0] if argv else "help"
    if cmd == "install":
        return install(skip_setup="--no-setup" in argv)
    if cmd == "setup":
        return setup()
    if cmd == "doctor":
        return doctor()
    if cmd == "start":
        return start(argv[1:])
    if cmd == "update":
        return update()
    say(__doc__)
    return 0 if cmd in ("help", "-h", "--help") else 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
