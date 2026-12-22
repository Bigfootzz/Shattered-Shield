#!/usr/bin/env python3
"""Assert skinned armor attach IQMs are a joint prefix of their race body.

LINK_SKIN (src/engine/skelmodel.h sameskeleton/linkanimframes) skins an
attach model with a copy of the body model's animation frames. That is
only sound when the attach skeleton is an exact joint prefix of the body
skeleton: attach numbones > 0 and <= body numbones, first N joint names
and parents equal in order. Skinned armor IQMs are exported without the
body's trailing tag joints (elf armor 66 vs elf body 67, dwarf plate
torso 160 vs dwarf body 161), which is why prefix -- not exact count --
is the rule.

Rigid 0-joint attaches (helms, boots, pauldrons, quivers) are LINK_TAG
by design and are reported as SKIP, not failures.

The EXPECTED table encodes which race body each skinned attach is worn
on (native class sets plus the raceclass cross-combo reuse in
src/rpg/rpg.cpp raceclassattach). A skinned attach IQM that matches no
table row is a failure: extend the table when adding armor geometry.

Usage: python3 tools/check_attach_skeleton_prefix.py [--root REPO]
Exit: 0 = all skinned attaches are joint prefixes of their race body.
"""

import argparse
import glob
import os
import re
import struct
import sys

ATTACH = "packages/models/playermodels/attachments"
BODY = "packages/models/playermodels/{}/char.iqm"

# (attach glob under attachments/, [body model dirs it is worn on])
EXPECTED = [
    # Elf geometry (magi set 01; also elf-ranger / elf-warrior raceclass).
    ("armor/magi/male/*/01/*.iqm", ["wizard_male"]),
    ("armor/magi/male/*/01_l/*.iqm", ["wizard_male"]),
    ("armor/magi/male/*/01_r/*.iqm", ["wizard_male"]),
    ("armor/magi/female/*/01/*.iqm", ["sorceress_female"]),
    ("armor/magi/female/*/01_l/*.iqm", ["sorceress_female"]),
    ("armor/magi/female/*/01_r/*.iqm", ["sorceress_female"]),
    # Human Magi Classic robe 01_classic (Dec 22, 2026 PoC): Human-rig
    # geometry under the magi set, worn on the Human bodies; elf
    # rows above name the exact 01 / 01_l / 01_r dirs so they do
    # not also match 01_classic.
    ("armor/magi/male/**/01_classic*/*.iqm", ["ranger_male"]),
    ("armor/magi/female/**/01_classic*/*.iqm", ["ranger_female"]),
    # Human geometry (ranger boots; raceclass human-warrior/human-magi
    # reuse them). ranger_female joint order differs from ranger_male
    # at 10 hand/IK joints, so the female boots are the male geometry
    # transformed into ranger_female bind space (per-vertex blended
    # femaleBind * inv(maleBind), female joint binds, blend indices in
    # female order, Dec 18 2026) and prefix ranger_female; the male
    # boots prefix ranger_male only. The female Human body cfgs load
    # char.iqm under skeleton name "humanoid_female" (not the male
    # "humanoid") so the in-engine skeleton really is female-order and
    # LINK_SKIN engages; this checker only sees the files.
    ("armor/ranger/male/**/*.iqm", ["ranger_male"]),
    ("armor/ranger/female/**/*.iqm", ["ranger_female"]),
    ("armor/raceclass/human-warrior/male/**/*.iqm", ["ranger_male"]),
    ("armor/raceclass/human-warrior/female/**/*.iqm", ["ranger_female"]),
    ("armor/raceclass/human-magi/male/**/*.iqm", ["ranger_male"]),
    ("armor/raceclass/human-magi/female/**/*.iqm", ["ranger_female"]),
    # Legacy 01 warrior set: elf-rig geometry for the legacy warrior
    # bodies (superseded on dwarves by the 02 plate set below).
    ("armor/warrior/male/legs/01*/*.iqm", ["warrior_male"]),
    ("armor/warrior/male/head/01*/*.iqm", ["warrior_male"]),
    ("armor/warrior/male/feet/01*/*.iqm", ["warrior_male"]),
    ("armor/warrior/female/legs/01*/*.iqm", ["warrior_female"]),
    ("armor/warrior/female/head/01*/*.iqm", ["warrior_female"]),
    ("armor/warrior/female/feet/01*/*.iqm", ["warrior_female"]),
    # Dec 19: dwarf warrior torso 01 rebuilt as dwarf segment swap.
    ("armor/warrior/male/torso/01/*.iqm", ["warrior_male_dwarf"]),
    ("armor/warrior/female/torso/01/*.iqm", ["warrior_female_dwarf"]),
    # Dwarf plate torso (also dwarf-ranger / dwarf-magi raceclass).
    ("armor/warrior/male/torso/02/*.iqm", ["warrior_male_dwarf"]),
    ("armor/warrior/female/torso/02/*.iqm", ["warrior_female_dwarf"]),
    # Dec 19 round 3: dwarf plate legs/feet skinned to the dwarf
    # skeleton (160-joint prefix, weight transfer from segmented
    # Body_Legs/Body_Feet) so knees/ankles bend; was rigid LINK_TAG.
    # Variants 03-08 and dwarf-ranger/dwarf-magi reuse these IQMs.
    ("armor/warrior/male/legs/02/*.iqm", ["warrior_male_dwarf"]),
    ("armor/warrior/male/feet/02_l/*.iqm", ["warrior_male_dwarf"]),
    ("armor/warrior/male/feet/02_r/*.iqm", ["warrior_male_dwarf"]),
    ("armor/warrior/female/legs/02/*.iqm", ["warrior_female_dwarf"]),
    ("armor/warrior/female/feet/02_l/*.iqm", ["warrior_female_dwarf"]),
    ("armor/warrior/female/feet/02_r/*.iqm", ["warrior_female_dwarf"]),
]


def iqm_joints(path):
    """Return [(name, parent), ...] from an IQM file (src/engine/iqm.h)."""
    with open(path, "rb") as fh:
        data = fh.read()
    if data[:16] != b"INTERQUAKEMODEL\x00":
        raise ValueError("not an IQM file")
    # Header uints after magic: version, filesize, flags, num_text,
    # ofs_text, num_meshes, ofs_meshes, num_vertexarrays, num_vertexes,
    # ofs_vertexarrays, num_triangles, ofs_triangles, ofs_adjacency,
    # num_joints, ofs_joints, ...
    fields = struct.unpack_from("<15I", data, 16)
    num_text, ofs_text = fields[3], fields[4]
    num_joints, ofs_joints = fields[13], fields[14]
    text = data[ofs_text:ofs_text + num_text]
    joints = []
    for i in range(num_joints):
        # iqmjoint: uint name, int parent, vec pos, quat orient, vec size.
        name_off, parent = struct.unpack_from("<Ii", data, ofs_joints + i * 48)
        end = text.find(b"\x00", name_off)
        joints.append((text[name_off:end].decode("utf-8", "replace"), parent))
    return joints


def prefix_failure(attach, body):
    """None if attach is a joint prefix of body, else a reason string."""
    if not attach:
        return "attach has 0 joints (rigid, LINK_TAG)"
    if len(attach) > len(body):
        return "attach has %d joints, body only %d" % (len(attach), len(body))
    for i, (joint, body_joint) in enumerate(zip(attach, body)):
        if joint != body_joint:
            return "joint %d differs: attach %r vs body %r" % (i, joint, body_joint)
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", default=os.path.join(os.path.dirname(__file__), ".."),
                        help="repo root (default: parent of tools/)")
    args = parser.parse_args()
    root = os.path.abspath(args.root)
    attach_root = os.path.join(root, ATTACH)

    bodies = {}
    def body_joints(model_dir):
        if model_dir not in bodies:
            bodies[model_dir] = iqm_joints(os.path.join(root, BODY.format(model_dir)))
        return bodies[model_dir]

    failures = []
    checked = skipped = 0
    covered = set()
    for pattern, model_dirs in EXPECTED:
        for path in sorted(glob.glob(os.path.join(attach_root, pattern), recursive=True)):
            covered.add(os.path.normpath(path))
            rel = os.path.relpath(path, root)
            joints = iqm_joints(path)
            if not joints:
                skipped += 1
                print("SKIP rigid 0-joint %s" % rel)
                continue
            for model_dir in model_dirs:
                checked += 1
                body = body_joints(model_dir)
                reason = prefix_failure(joints, body)
                if reason:
                    failures.append("%s on %s: %s" % (rel, model_dir, reason))
                    print("FAIL %s (%d joints) on %s (%d joints): %s"
                          % (rel, len(joints), model_dir, len(body), reason))
                else:
                    print("OK   %s (%d joints) prefix of %s (%d joints)"
                          % (rel, len(joints), model_dir, len(body)))

    # Every skinned attach IQM on disk must be covered by the table;
    # rigid ones outside the table are fine (LINK_TAG).
    for path in sorted(glob.glob(os.path.join(attach_root, "**", "*.iqm"), recursive=True)):
        if os.path.normpath(path) in covered:
            continue
        joints = iqm_joints(path)
        rel = os.path.relpath(path, root)
        if joints:
            failures.append("%s: skinned (%d joints) but not in EXPECTED table"
                            % (rel, len(joints)))
            print("FAIL %s: skinned (%d joints) but not in EXPECTED table"
                  % (rel, len(joints)))
        else:
            skipped += 1
            print("SKIP rigid 0-joint %s" % rel)

    # Raceclass attach cfgs must reference IQMs that exist.
    raceclass = os.path.join(attach_root, "armor", "raceclass")
    for cfg in sorted(glob.glob(os.path.join(raceclass, "**", "iqm.cfg"), recursive=True)):
        with open(cfg, errors="ignore") as fh:
            for match in re.finditer(r'iqmload\s+"([^"]+\.iqm)"', fh.read()):
                target = os.path.normpath(os.path.join(os.path.dirname(cfg), match.group(1)))
                if not os.path.isfile(target):
                    failures.append("%s: iqmload target missing: %s"
                                    % (os.path.relpath(cfg, root), match.group(1)))
                    print("FAIL %s: iqmload target missing: %s"
                          % (os.path.relpath(cfg, root), match.group(1)))

    print("\n%d skinned attach/body checks, %d rigid skips, %d failures"
          % (checked, skipped, len(failures)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
