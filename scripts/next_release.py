#!/usr/bin/env python3
"""Release notes for the weekly release (used by the GitHub workflows).

    next_release.py              bump VERSION (minor), add this week's changes to CHANGELOG.md, print the notes
    next_release.py --notes-only print the CHANGELOG.md section of the current VERSION

The changes are the first-parent commits on develop that aren't on main yet: with squash merging, one line per
merged pull request ("Title (#12)").
"""

from __future__ import annotations

import re
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VERSION, CHANGELOG = ROOT / "VERSION", ROOT / "CHANGELOG.md"


def section(version: str) -> str:
    text = CHANGELOG.read_text(encoding="utf-8")
    m = re.search(rf"^## {re.escape(version)}\b.*?$(.*?)(?=^## |\Z)", text, re.M | re.S)
    return m.group(1).strip() if m else ""


def main(argv: list[str]) -> int:
    cur = VERSION.read_text(encoding="utf-8").strip()
    if "--notes-only" in argv:
        body = section(cur) or "See CHANGELOG.md."
        print(f"{body}\n\nInstall or update: see the README. Console files are checked against SHA256SUMS.")
        return 0
    subjects = subprocess.run(["git", "log", "--first-parent", "--pretty=%s", "origin/main..HEAD"], cwd=ROOT,
                              capture_output=True, text=True, check=True).stdout.splitlines()
    changes = [s for s in subjects if s and not re.match(r"(Release v|Sync main|Merge branch 'main')", s)]
    major, minor, _ = (int(x) for x in cur.split("."))
    new = f"{major}.{minor + 1}.0"
    entry = f"## {new} ({time.strftime('%Y-%m-%d')})\n\n" + "\n".join(f"- {c}" for c in changes or ["Maintenance."]) + "\n"
    text = CHANGELOG.read_text(encoding="utf-8")
    head, sep, rest = text.partition("\n## ")
    CHANGELOG.write_text(f"{head.rstrip()}\n\n{entry}\n{sep.strip()} {rest}" if sep else f"{text.rstrip()}\n\n{entry}",
                         encoding="utf-8")
    VERSION.write_text(new + "\n", encoding="utf-8")
    print(f"Weekly release **v{new}**.\n\n" + "\n".join(f"- {c}" for c in changes or ["Maintenance."])
          + "\n\nMerging this publishes the release (release.yml builds the console files and tags it). "
          "Before merging: check that every included pull request was reviewed and test the console side if it changed.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
