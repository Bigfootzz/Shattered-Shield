# Armor body-part swapping readiness (Dec 18, 2026)

How a future armor set plugs in, no code change: add attach dirs
`attachments/armor/<set>/<sex>/<slot>/<variant>/` with `iqm.cfg`
(iqmdir/iqmload/iqmskin) + skinned mesh + texture, then point the
item's `ss_item_attach` (and `ss_item_attach_male`) in
`data/rpg/items.cfg` at it. Slot tag + hide bit come from the slot
in `src/fpsgame/render.cpp` armorslots; cross race/class combos
resolve through `raceclassattach()` in `src/rpg/rpg.cpp`
(race geometry + class texture, variant 01, dwarf 02).
Attach skeleton must be the body skeleton or an exact joint prefix
(guard: `tools/check_attach_skeleton_prefix.py`).

Hide bits (`hiddenmeshbit`, src/engine/skelmodel.h):
Body_Head 1 (never set; eyes are separate), Body_Torso 2,
Body_Legs 4, Body_Feet 8, Hair/Hair_Long 16, Quiver 32.
Arms have no hide bit on any race: arm armor is a capsule overlay
over the sleeve, by design (Morrowind rolling joints).

## Readiness per race/slot

| Race | Body segmented | Head | Torso | Legs | Feet | Shoulder |
|---|---|---|---|---|---|---|
| Human (122j, shared ranger body) | Yes: Body_Head/Torso/Arms/Legs/Feet + Hair/Hair_Long | STAT-ONLY (Ed Dec 18: shell read as painted scalp, keep off; hair always visible) | Swap: capsule torso attach, hides Body_Torso | Swap, hides Body_Legs | Swap L/R, hides Body_Feet | STAT-ONLY (Ed Dec 18) |
| Elf (71j, wizard_male/sorceress_female shared) | Yes: Body_Head/Torso/Arms/Legs/Feet + Elf hair (NOT in hide table, see flag) | Swap: real hood mesh, hair NOT hidden (flag) | Swap: capsule torso, hides Body_Torso | Swap, hides Body_Legs | Swap L/R, hides Body_Feet | STAT-ONLY (Ed Dec 18) |
| Dwarf (163j) | NO: single DwarfM/F_BodyMesh + hair/beard/cape meshes | Swap: real helm mesh over body, beard/hair stay | Overlay only: plate attach over unhidden body | Overlay only | Overlay L/R | STAT-ONLY (Ed Dec 18) |

Cross combos covered by raceclass attach dirs (both sexes):
elf-ranger, elf-warrior, human-warrior, human-magi,
dwarf-ranger, dwarf-magi, each head/torso/legs/feet.
Native combos use the item attach (ranger/warrior/magi sets,
warrior variants 01-08 dwarf plate repaints plug in by cfg only).

## Flags (not swap-ready / by decision)

- Human head + all shoulders: stat-only by Ed decision Dec 18.
  Shell/fitted geometry stays on disk; re-enable is one return in
  `equippedattach()` once a proper hood/pauldron exists.
- Dwarf body is one mesh: torso/legs/feet armor overlays instead
  of replacing a hidden segment. Works because plate is bulky;
  a slim dwarf set would need the body segmented first.
- Elf hair meshes (Elf_Male_Hair/Elf_Female_Hair) are not in the
  hide-bit table, so the hood does not hide elf hair. Currently
  reads as hair under hood; add names to hiddenmeshbit if a helm
  ever needs it gone.
- Arms: overlay-only everywhere (no Body_Arms hide bit).
- New race = new segmented body + raceclass dirs + one combo
  mapping line in raceclassattach(); new set for existing races
  = cfg + mesh + texture only.

## Dec 19, 2026 update
- Body_Arms hide bit 64 added; torso equip hides Body_Torso|Body_Arms (2|64).
  Every torso attach carries Armor_Arms (body arms copied, inflated) and
  Elf/Human Ranger carry Armor_Torso underlay, so armor swaps segments
  piece by piece with no regular body under it and complete backs.
- Dwarf bodies segmented Body_Head/Torso/Arms/Legs/Feet; dwarf warrior
  torso 01 rebuilt from dwarf segments (was Elf outfit geometry).
- Player armor textures graded dull/worn toward NPC values (Phase A
  in-place grade; xatlas UV + painted detail is the next reskin phase).

## Dec 20, 2026 update: segment joins + armor stacking order

- Elf bodies: segment cuts (neck/shoulder/hip/ankle) are true
  edge-loop bridges, split at the mid row between segments so hide
  bits still swap piece by piece; small convex roll, nothing
  dramatic. All races audited equipped/unequipped, every segment
  and join, magnified proof.
- Stacking rule (Ed): arms/legs segments go on FIRST, torso over
  them; torso never clips into arms/legs. Inner -> outer per zone:
  body segment (hidden equipped) < Armor_Arms/Armor_Legs underlay
  < Armor_Torso / outer garment at shoulder armhole and waist/hip
  (belt/skirt/tassets over legs top) < capsule/pauldron/bracer over
  sleeve, boot cuff/knee plate over legs hem, gauntlet cuff over
  wrist; hood over collar; Dwarf cape outermost over back.
- Clearance: 0.25-0.55u radial recess between adjacent layers in
  overlap zones (flush = shards in pose), outer edge overlaps inner
  edge by >=1.0-2.0u along the body. Shrink the inner layer along
  normals in the overlap zone first; inflate/flare the outer edge
  locally only when shrinking would open a gap. Never uniform-scale
  a piece onto a body; fit per sex, measure body vs piece.
- Shared geometry: Elf classes share attachments/armor/magi IQMs,
  Dwarf classes share attachments/armor/warrior var02 plate,
  Human Magi/Warrior share capsule geometry per sex; raceclass dirs
  repaint by cfg. Fix shared geometry once, proof every texture set.
- New armor: build inner segment first (clone body segment, keep
  UVs/weights), model plates/garment outside it with the clearance
  above, flare garment edges, verify stored normals point outward
  (ray-parity) before fitting, proof equipped front/back/side +
  magnified shoulder/waist/knee/wrist, hide bits as game,
  double-sided, plus flat-color layer proof.
- Full per-race specs + proof: ~/workspace/dec20-armor-layering/
  (human/elf/dwarf-stacking.md).
