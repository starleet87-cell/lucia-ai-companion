#!/usr/bin/env python3
"""Release notes for the weekly release (used by the GitHub workflows).

    next_release.py              bump VERSION (minor), add this week's changes to CHANGELOG.md, print the notes
    next_release.py --notes-only print the CHANGELOG.md section of the current VERSION

The changes are develop's first-parent commits since the content main has: with squash merging, one line per merged
pull request ("Title (#12)"). Prints nothing if there are none.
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


def git(*args: str) -> str:
    return subprocess.run(["git", *args], cwd=ROOT, capture_output=True, text=True, check=True).stdout


def released_commit() -> str:
    """The newest develop commit whose content is what main has (VERSION and CHANGELOG.md aside). Release pull
    requests are squash-merged, so main never contains develop's commits and "main..develop" would list released
    changes again."""
    for c in git("rev-list", "--first-parent", "HEAD").split():
        same = subprocess.run(["git", "diff", "--quiet", c, "origin/main", "--", ".", ":(exclude)VERSION",
                               ":(exclude)CHANGELOG.md"], cwd=ROOT)
        if same.returncode == 0:
            return c
    if subprocess.run(["git", "merge-base", "--is-ancestor", "origin/main", "HEAD"], cwd=ROOT).returncode == 0:
        return "origin/main"  # a fix made on main and merged back into develop
    sys.exit("main has changes that develop doesn't: bring them into develop first (see docs/MAINTAINERS.md)")


def main(argv: list[str]) -> int:
    if "--notes-only" in argv:
        cur = VERSION.read_text(encoding="utf-8").strip()
        body = section(cur) or "See CHANGELOG.md."
        print(f"{body}\n\nInstall or update: see the README. Console files are checked against SHA256SUMS.")
        return 0
    subjects = git("log", "--first-parent", "--pretty=%s", f"{released_commit()}..HEAD").splitlines()
    changes = [s for s in subjects if s and not re.match(r"(Release v|Sync main|Merge branch 'main')", s)]
    if not changes:
        return 0  # nothing new: no output, no files touched
    cur = git("show", "origin/main:VERSION").strip()  # develop's copies can be a release behind
    CHANGELOG.write_text(git("show", "origin/main:CHANGELOG.md"), encoding="utf-8")
    major, minor, _ = (int(x) for x in cur.split("."))
    new = f"{major}.{minor + 1}.0"
    entry = f"## {new} ({time.strftime('%Y-%m-%d')})\n\n" + "\n".join(f"- {c}" for c in changes) + "\n"
    text = CHANGELOG.read_text(encoding="utf-8")
    head, sep, rest = text.partition("\n## ")
    CHANGELOG.write_text(f"{head.rstrip()}\n\n{entry}\n{sep.strip()} {rest}" if sep else f"{text.rstrip()}\n\n{entry}",
                         encoding="utf-8")
    VERSION.write_text(new + "\n", encoding="utf-8")
    print(f"Weekly release **v{new}**.\n\n" + "\n".join(f"- {c}" for c in changes)
          + "\n\nMerging this publishes the release (release.yml builds the console files and tags it). "
          "Before merging: check that every included pull request was reviewed and test the console side if it changed.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
