#!/usr/bin/env python3
"""Fail if the repository (or a pull request's changed files) contains secrets or files that must never be
committed. Run by CI on every push and pull request; run it yourself before committing:

    python scripts/scan_secrets.py            # every tracked file
    python scripts/scan_secrets.py FILE...    # just these files
"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

PATTERNS = [
    ("Anthropic API key", r"sk-ant-[A-Za-z0-9_-]{20,}"),
    ("OpenAI API key", r"sk-(?:proj-|svcacct-)?[A-Za-z0-9_-]{32,}"),
    ("Google API key", r"AIza[0-9A-Za-z_-]{35}"),
    ("GitHub token", r"\b(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{36,}\b|github_pat_[A-Za-z0-9_]{40,}"),
    ("Slack token", r"xox[abprs]-[A-Za-z0-9-]{10,}"),
    ("AWS key", r"\bAKIA[0-9A-Z]{16}\b"),
    ("private key", r"-----BEGIN (?:RSA |EC |OPENSSH |DSA |PGP )?PRIVATE KEY-----"),
    ("ElevenLabs key", r"\bsk_[a-f0-9]{48}\b"),
    ("key assignment", r"(?i)\b(?:ELEVENLABS|ANTHROPIC|OPENAI|GEMINI|GOOGLE)_API_KEY[ \t]*=[ \t]*['\"]?[A-Za-z0-9_\-]{16,}"),
]
FORBIDDEN_NAMES = [r"(^|/)\.env$", r"(^|/)[^/]*\.env$", r"(^|/)user/", r"\.log$", r"(^|/)(done|life|journal|pois|injected)\.json$",
                   r"(^|/)last_snapshot\.jpg$", r"\.(pem|p12|key)$"]
ALLOWED_NAMES = [r"(^|/)\.env\.example$"]
SKIP_CONTENT = re.compile(r"\.(png|jpg|jpeg|gif|webp|ico|elf|zip|gz|pdf)$", re.I)
MAX_BYTES = 5 * 1024 * 1024


def tracked() -> list[str]:
    out = subprocess.run(["git", "ls-files"], cwd=ROOT, capture_output=True, text=True, check=True).stdout
    return [ln for ln in out.splitlines() if ln]


def main(argv: list[str]) -> int:
    files = argv or tracked()
    problems = []
    for rel in files:
        rel = rel.replace("\\", "/")
        p = ROOT / rel
        if not p.is_file():
            continue
        if any(re.search(a, rel) for a in ALLOWED_NAMES):
            pass
        elif any(re.search(f, rel) for f in FORBIDDEN_NAMES):
            problems.append(f"{rel}: this kind of file must never be committed (secrets or personal data)")
            continue
        if p.stat().st_size > MAX_BYTES:
            problems.append(f"{rel}: larger than 5 MB; big files and binaries belong in releases, not git")
            continue
        if SKIP_CONTENT.search(rel):
            continue
        try:
            text = p.read_text(encoding="utf-8", errors="ignore")
        except OSError:
            continue
        for name, pat in PATTERNS:
            for m in re.finditer(pat, text):
                line = text.count("\n", 0, m.start()) + 1
                problems.append(f"{rel}:{line}: looks like a {name}")
    if problems:
        print("Secret scan FAILED:\n  " + "\n  ".join(problems))
        print("\nRemove these before committing. If a real key was ever committed, revoke it at the provider: "
              "deleting it from git is not enough.")
        return 1
    print(f"Secret scan passed ({len(files)} files).")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
