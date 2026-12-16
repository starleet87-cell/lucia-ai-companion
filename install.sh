#!/usr/bin/env bash
# Lucia AI companion installer for macOS and Linux.
#
#   curl -fsSL https://raw.githubusercontent.com/starleet87-cell/lucia-ai-companion/main/install.sh | bash
#
# or, from a downloaded copy:  ./install.sh
#
# What it does (nothing else, nothing as admin/root):
#   1. gets the newest Lucia release into ~/lucia-ai-companion (or uses the copy you run it from)
#   2. makes a private Python environment there (.venv) and installs Lucia's Python packages into it
#   3. downloads the console files from the GitHub release (checksums verified) and the community map data
#   4. runs the setup wizard (your PS5's address, which AI, the voice). Keys stay in .env on this computer.
set -euo pipefail

REPO="${LUCIA_REPO:-starleet87-cell/lucia-ai-companion}"
DIR="${LUCIA_DIR:-$HOME/lucia-ai-companion}"

say() { printf '%s\n' "$*"; }
die() { printf '\nERROR: %s\n' "$*" >&2; exit 1; }

say "Lucia AI companion installer"
say ""

# --- Python 3.10+
PY=""
for c in python3.13 python3.12 python3.11 python3.10 python3; do
  if command -v "$c" >/dev/null 2>&1 && "$c" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 10) else 1)' 2>/dev/null; then
    PY="$(command -v "$c")"; break
  fi
done
if [ -z "$PY" ]; then
  if [ "$(uname)" = "Darwin" ]; then
    die "Python 3.10 or newer is needed. Install it from https://www.python.org/downloads/ (or: brew install python), then run this again."
  else
    die "Python 3.10 or newer is needed. Install it with your package manager (for example: sudo apt install python3 python3-venv), then run this again."
  fi
fi
say "Python: $("$PY" --version)"

# --- the code: use this copy if the installer runs from one, else fetch the newest release
SELF_DIR=""
if [ -n "${BASH_SOURCE[0]:-}" ] && [ -f "$(dirname "${BASH_SOURCE[0]}")/bridge/lucia_cli.py" ]; then
  SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
fi
if [ -n "$SELF_DIR" ]; then
  DIR="$SELF_DIR"
  say "Using this copy: $DIR"
elif [ -f "$DIR/bridge/lucia_cli.py" ]; then
  say "Lucia is already in $DIR (to update it later: $DIR/lucia update)"
else
  case "$REPO" in *__*) die "This installer doesn't know its GitHub repo. Set LUCIA_REPO=owner/name and run it again.";; esac
  TAG="$("$PY" - "$REPO" <<'PY'
import json, sys, urllib.request
req = urllib.request.Request(f"https://api.github.com/repos/{sys.argv[1]}/releases/latest",
                             headers={"User-Agent": "lucia-ai-companion-installer"})
print(json.load(urllib.request.urlopen(req, timeout=20))["tag_name"])
PY
)" || die "Couldn't find the newest release of $REPO (no internet, or no release yet)."
  say "Downloading Lucia $TAG into $DIR"
  if command -v git >/dev/null 2>&1; then
    git clone --quiet --depth 1 --branch "$TAG" "https://github.com/$REPO.git" "$DIR"
  else
    mkdir -p "$DIR"
    curl -fsSL "https://github.com/$REPO/archive/refs/tags/$TAG.tar.gz" | tar -xz -C "$DIR" --strip-components 1
  fi
fi
cd "$DIR"

# --- private Python environment
if [ ! -x .venv/bin/python ]; then
  say "Making the Python environment (.venv)"
  "$PY" -m venv .venv || die "Couldn't make a Python environment. On Debian/Ubuntu: sudo apt install python3-venv"
fi
say "Installing Python packages (aiohttp, Pillow, anthropic)"
.venv/bin/python -m pip install --quiet --upgrade pip
.venv/bin/python -m pip install --quiet -r bridge/requirements.txt
chmod +x lucia

# --- downloads + setup wizard (reads your answers from the terminal, also when this script came through a pipe)
if [ -t 0 ]; then
  ./lucia install
elif { : < /dev/tty; } 2>/dev/null; then
  ./lucia install < /dev/tty
else
  ./lucia install --no-setup
  say "No terminal to ask questions in: run '$DIR/lucia setup' yourself."
fi

say ""
say "Done. To start Lucia:   $DIR/lucia start"
say "Then open http://localhost:8787 and press \"Load Lucia into the game\" once you're in gameplay."
