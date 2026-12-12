#!/usr/bin/env python3
"""
make_patch_zip.py - Build a Shattered Shield patch zip from two stage dirs.

A patch zip contains ONLY the files that changed (or were added) between the
previous release stage and the new release stage, at paths relative to the
game install dir (ShatteredShield/). The launcher extracts it directly into
the game install dir, overwriting. There is NO ShatteredShield/ wrapper folder
inside the patch zip.

Usage:
    make_patch_zip.py <prev_stage> <new_stage> <new_version> <out_zip>

    <prev_stage>   e.g. ~/workspace/ss-stage-v172
    <new_stage>    e.g. ~/workspace/ss-stage-v173test
    <new_version>  e.g. 0.1.173-test
    <out_zip>      e.g. ~/workspace/shattered-shield-v0.1.173-test-patch.zip

Comparison is by file content (MD5), not timestamps, so a rebuild that
produces identical bytes does not end up in the patch.

The patch always includes version.txt (the new version) at the root, so the
launcher can verify the local version after applying the patch. If the new
stage already contains a version.txt at ShatteredShield/version.txt it is
used; otherwise one is written from <new_version>.

Out of scope for v1:
- Deleted files are NOT handled. If a file existed in the previous stage and
  is gone in the new stage, it stays in the player's install dir. Deletions
  need a manifest/removal list, which is a later version.
- No signature or checksum file is embedded yet; the download comes from the
  official GitHub release over HTTPS.

Never included, even if changed:
- rpg.db (player database, never ships)
- build-* directories (build artefacts, never in a stage)
- Old effect iterations (arcanenova-v*, flamestrike-v*, flamestrike-s*,
  test-*.efkproj, *-asis, *-scaled30, *-standin, *-real-v1) -- only the live
  effect files ship. These should not be in a stage at all, but the exclusion
  is belt-and-braces.
"""

import hashlib
import os
import re
import sys
import zipfile

# Filenames (basename) that must never be in a patch.
EXCLUDE_BASENAMES = {
    "rpg.db",
}

# Directory names (any level) that must never be in a patch.
EXCLUDE_DIRNAMES = set()

# Basename patterns for old/test effect iterations that must never ship.
EXCLUDE_EFFECT_PATTERNS = [
    re.compile(r"^arcanenova-v\d+"),
    re.compile(r"^arcanenova-magicarea-asis"),
    re.compile(r"^arcanenova-scaled30"),
    re.compile(r"^arcanenova-v\d+b"),
    re.compile(r"^flamestrike-v\d+"),
    re.compile(r"^flamestrike-s\d+"),
    re.compile(r"^flamestrike-laser01-standin"),
    re.compile(r"^flamestrike-real-v1"),
    re.compile(r"^test-"),
]


def md5_of(path):
    h = hashlib.md5()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def is_build_dir(relpath):
    # A path component that starts with build- (build-win-*, build-linux-*).
    return any(part.startswith("build-") for part in relpath.split(os.sep))


def excluded(relpath):
    base = os.path.basename(relpath)
    if base in EXCLUDE_BASENAMES:
        return True
    if is_build_dir(relpath):
        return True
    if any(p.search(base) for p in EXCLUDE_EFFECT_PATTERNS):
        return True
    return False


def walk_files(root):
    """Yield (relpath, abspath) for every file under root, sorted."""
    out = []
    for dirpath, dirnames, filenames in os.walk(root):
        # Prune build dirs from the walk entirely.
        dirnames[:] = [d for d in dirnames if not d.startswith("build-")]
        for name in filenames:
            full = os.path.join(dirpath, name)
            rel = os.path.relpath(full, root)
            out.append((rel, full))
    out.sort()
    return out


def main(argv):
    if len(argv) != 5:
        print(__doc__)
        return 2

    prev_stage, new_stage, new_version, out_zip = argv[1:5]

    prev_root = os.path.join(prev_stage, "ShatteredShield")
    new_root = os.path.join(new_stage, "ShatteredShield")
    for label, root in (("previous", prev_root), ("new", new_root)):
        if not os.path.isdir(root):
            print(f"error: {label} stage has no ShatteredShield/ dir: {root}")
            return 1

    prev_files = dict(walk_files(prev_root))
    new_files = dict(walk_files(new_root))

    changed = []
    for rel, full in sorted(new_files.items()):
        if excluded(rel):
            continue
        if rel not in prev_files:
            changed.append((rel, full, "added"))
        elif md5_of(prev_files[rel]) != md5_of(full):
            changed.append((rel, full, "changed"))

    # version.txt is always in the patch (it is the post-apply check).
    version_rel = "version.txt"
    if version_rel not in [c[0] for c in changed]:
        staged_version = os.path.join(new_root, "version.txt")
        if os.path.isfile(staged_version):
            changed.append((version_rel, staged_version, "version"))
        else:
            # Write a temp version.txt with the new version and use it.
            tmp = os.path.join(os.path.dirname(out_zip), ".patch-version.txt")
            with open(tmp, "w", encoding="utf-8", newline="\n") as f:
                f.write(new_version + "\n")
            changed.append((version_rel, tmp, "version"))

    changed.sort(key=lambda c: c[0])

    total_bytes = 0
    with zipfile.ZipFile(out_zip, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        for rel, full, why in changed:
            z.write(full, arcname=rel.replace(os.sep, "/"))
            total_bytes += os.path.getsize(full)

    # Guard (2026-12-12, .188-.190 wrapper bug): a hand-zipped patch with a
    # ShatteredShield/ wrapper extracts nested inside the game dir and the
    # launcher reports "version is still <old>". Fail loudly if this zip
    # ever has the wrapper or lacks version.txt at the root.
    with zipfile.ZipFile(out_zip) as z:
        names = z.namelist()
    bad = [n for n in names if n.startswith("ShatteredShield/")]
    if bad or "version.txt" not in names:
        print(f"error: patch zip layout wrong (wrapper entries: {bad}, "
              f"version.txt at root: {'version.txt' in names})")
        return 1

    print(f"patch zip: {out_zip}")
    print(f"files: {len(changed)}")
    print(f"uncompressed bytes: {total_bytes}")
    print(f"zip bytes: {os.path.getsize(out_zip)}")
    for rel, full, why in changed:
        print(f"  [{why}] {rel}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
