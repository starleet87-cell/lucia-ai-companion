"""Where Lucia keeps things, and her settings.

Settings come from the `.env` file in the repo root (written by the setup wizard: `lucia setup`). Real environment
variables win over the file. Nothing here is ever printed: the file holds your API keys.
"""

from __future__ import annotations

import os
import re
from pathlib import Path

BRIDGE = Path(__file__).resolve().parent
ROOT = BRIDGE.parent
ENV_FILE = ROOT / ".env"


def load_env(path: Path = ENV_FILE) -> None:
    """KEY=VALUE lines into os.environ (existing environment variables are kept)."""
    try:
        text = path.read_text(encoding="utf-8")
    except OSError:
        return
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        v = re.sub(r"(^|\s+)#.*$", "", v).strip()  # inline comment
        if len(v) >= 2 and v[0] == v[-1] and v[0] in "\"'":
            v = v[1:-1]
        os.environ.setdefault(k.strip(), v)


load_env()

# your own data (chat memory, saved places, done list, logs): never committed, never uploaded
USER = Path(os.environ.get("LUCIA_HOME") or ROOT / "user")
USER.mkdir(parents=True, exist_ok=True)
# console-side binaries (downloaded by the installer from the GitHub release, or built from ps5/)
PS5_BIN = ROOT / "ps5" / "bin"
# community map data (downloaded by the installer from the original projects, see data/CREDITS.md)
MAP_DATA = BRIDGE / "data"
# hash -> name tables (vehicles, weapons, scripts) shipped with the PS5 engine
NAMES_DB = ROOT / "ps5" / "engine" / "data" / "names"

# the game build Lucia's console side was made for (its addresses are build-specific)
SUPPORTED_TITLE_IDS = [t.strip() for t in os.environ.get("LUCIA_TITLE_IDS", "PPSA38500").split(",") if t.strip()]


def env(name: str, default: str = "") -> str:
    return os.environ.get(name, default).strip()


def env_flag(name: str, default: bool = False) -> bool:
    v = os.environ.get(name)
    return default if v is None else v.strip().lower() in ("1", "true", "yes", "on")
