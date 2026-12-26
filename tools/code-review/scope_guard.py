#!/usr/bin/env python3
"""Non-blocking scope guard: flag unexpected files in a PR diff.
Usage: scope_guard.py <changed-files-list>  (one path per line)
Exit 0 always (non-blocking); prints findings, writes summary.md fragment."""
import re, sys
from pathlib import Path

EXCLUDE_PREFIXES = ("packages/", "data/models/", "data/maps/")
RULES = [
    (r"(^|/)rpg\.db$", "game database must never ship in a PR"),
    (r"(^|/)build[^/]*/", "build directory"),
    (r"(^|/)\.env(\..*)?$", "env/secrets file"),
    (r"\.(pem|key|p12|pfx)$", "private key material"),
    (r"(^|/)(credentials|secrets?)(\.|/|$)", "credentials/secrets file"),
    (r"\.(exe|dll|obj|o|a|so|dylib|pdb|ilk)$", "compiled binary outside packages/"),
    (r"(^|/)\.git/", "git internals"),
]
def main():
    files = [l.strip() for l in Path(sys.argv[1]).read_text().splitlines() if l.strip()]
    findings = []
    for f in files:
        if f.startswith(EXCLUDE_PREFIXES):
            continue
        for pat, why in RULES:
            if re.search(pat, f):
                findings.append((f, why)); break
    out = ["## Scope guard", ""]
    if findings:
        out += [f"- ⚠️ `{f}` — {why}" for f, why in findings]
    else:
        out.append(f"✅ No unexpected files among {len(files)} changed file(s).")
    Path("scope-summary.md").write_text("\n".join(out) + "\n")
    print("\n".join(out))
    return 0
if __name__ == "__main__":
    sys.exit(main())
