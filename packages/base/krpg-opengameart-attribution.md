# krpg interior models sourced from OpenGameArt

These models replace mapmodel slots in `packages/base/krpg.cfg` whose
original files were missing from the repo, so the entities using them
rendered nothing. Every model below is CC0 or CC-BY; no NC, ND, SA, or
GPL material is used. Models live under `packages/models/oga/<type>/`
as IQM (`<type>.iqm` + `iqm.cfg` + texture), converted from the
original downloads with Blender 4.0.2 and the io_scene_iqm exporter
(1 m = 35.8 game units, `mdlscale 100`).

## Models used

| Type (slot) | Source | Author | License |
|---|---|---|---|
| cart (13) | OpenGameArt, "Cart Rusted Prop" (direct page URL not recorded at sourcing time) | Vinrax | CC-BY 3.0 |
| candle (14) | OpenGameArt, "Medieval Candles" — https://opengameart.org/content/medieval-candles | AnyRPG | CC0 |
| vase (15) | OpenGameArt, "3D Interior Home Assets" — https://opengameart.org/content/3d-interior-home-assets | mabaci | CC0 |
| sack (16) | OpenGameArt, "Free Bag Pile" — https://opengameart.org/content/free-bag-pile | Rakshi Games | CC-BY 3.0 |
| chest (18) | OpenGameArt, "Treasure Chest" — https://opengameart.org/content/treasure-chest-3 | mastahcez | CC0 |
| firebowl (19) | OpenGameArt, "Modular Dungeon 2 - 3D Models" (direct page URL not recorded at sourcing time) | Keith at Fertile Soil Productions | CC0 |
| smplant (20) | OpenGameArt, "Low Spec Fan Palm - Potted (2)" — https://opengameart.org/content/low-spec-fan-palm-potted-2 | pistachio | CC0 |
| chair (25) | OpenGameArt, "Low Poly Medieval Chair" — https://opengameart.org/content/low-poly-medieval-chair | cgruslan | CC0 |
| bed (26) | OpenGameArt, "Bed (low poly)" — https://lpc.opengameart.org/content/bed-low-poly | Clint Bellanger | CC0 |
| woodchop (41) | OpenGameArt, "Medieval Props Pack" — https://opengameart.org/content/medieval-props-pack | System G6 (aka Qoma) | CC0 |
| table (42) | OpenGameArt, "Low Poly Medieval Table" — https://opengameart.org/content/low-poly-medieval-table | cgruslan | CC0 |
| torch (43) | OpenGameArt, "Basic 3d Torch" — https://opengameart.org/content/basic-3d-torch | Snabisch | CC0 |
| fire (45) | OpenGameArt, "Medieval Props Pack" — https://opengameart.org/content/medieval-props-pack | System G6 (aka Qoma) | CC0 |
| minekart (51) | OpenGameArt, "Mine Cart Set" — https://opengameart.org/content/mine-cart-set | Clint Bellanger | CC-BY 3.0 |

## Notes

- Slot 44 (`objects/torch_cold`) was NOT rewired: the map has zero
  entities using that slot (verified by parsing `krpg.ogz`), so it
  loads nothing and produces no error. The converted torch model
  could serve it if entities are ever placed on it.
- Slot 46 (`objects/sail01`, 2 entities) is still blank: no standalone
  sail model under CC0/CC-BY turned up on OpenGameArt. The only
  candidate was a whole sailing boat dual-licensed GPL 2.0 / CC-BY 3.0,
  which needs an explicit call before use. Those 2 entities still
  render nothing.
- The Avraman "Low Poly Medieval Models 163" pack was NOT used:
  OpenGameArt removed its file over licensing issues, and the author's
  own ReadMes disclose 26 of the 203 models started as Tripo
  AI-generated meshes that are not individually identified.
- CC-BY attribution: Vinrax (cart), Rakshi Games (sack),
  Clint Bellanger (minekart) — credited above and in the per-slot
  comments in `krpg.cfg`.
