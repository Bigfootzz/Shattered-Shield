# UI Menu Redesign — Validation Handoff for Jarvis

**Branch:** `ui/menu-redesign` (from master @ `773f2c9`)
**Status:** fully committed, working tree clean, **not pushed**. Master is untouched
(HEAD still `773f2c9`, no redesign files on master).

**Commits (newest first):**

- `03ab985` — Menu redesign: Cinzel Options landing + shared options footer (presentation only)
- `779037b` — Menu redesign: panel-less main menu, dark character select, restyled About
- `fb67f40` — Menu redesign: dark glass window textures

**Author note:** this machine had no git identity configured, so the commits are authored
repo-locally as `Neo (Muse agent) <neo@muse.local>`. Amend the author when moving if they
should sit under Ed's name.

---

## What this branch does

Reskins the front screens of the game to the approved modern-MMO design (dark glass +
gold/ember over the existing backdrop key art, Cinzel display type), presentation only:

- **Main menu** — panel-less over the backdrop: logo, Cinzel text buttons, thin rules,
  quiet grey version line.
- **Character select** — dark glass cards replace the tan parchment frame; selected card
  gets the gold frame + SELECTED tag; hero ENTER WORLD banner.
- **About** — same panel-less language, same content strings.
- **Options** — Cinzel treatment on the landing gui and the shared footer used by all
  Options submenus. Presentation only: no setting, cvar, binding, or navigation changed.

## Exact file list

**Added (6):**

- `packages/ui/rpg/windows/window_dark.png` — dark glass card texture
- `packages/ui/rpg/windows/window_dark_sel.png` — selected-card variant (gold edge, ember glow)
- `packages/ui/rpg/windows/window_hero.png` — ENTER WORLD banner texture
- `data/menus/main.cfg.premockup.bak` — byte-exact pre-redesign copy
- `data/menus/options/options.cfg.premockup.bak` — byte-exact pre-redesign copy
- `data/menus.cfg.premockup.bak` — byte-exact pre-redesign copy

(`data/menus/main.cfg.stock.bak` was already in the repo and is untouched.)

**Modified (3):**

- `data/menus/main.cfg` — only `newgui main`, `newgui about`, `newgui characters`, and their
  exclusive helpers `__charcard_filled` / `__charcard_empty`. Everything from the charcreate
  section onward is byte-identical to the original (verified by diff), including the
  archetype registry and helpers.
- `data/menus/options/options.cfg` — the `Options` landing gui only.
- `data/menus.cfg` — only the shared `part_optionsFooter` block (+6 lines: a `guifont cinzel`
  wrap and a comment). `part_backFooter` (used by customize / server browser / gamesetup)
  deliberately untouched.

## Engine findings (src/engine/menus.cpp, 3dgui.cpp, rendertext.cpp)

- **Panel-less is a built-in per-menu feature.** The window box, watermark, and tab skin are
  drawn by `gui::start()/end()`/`tab()` gated on `guimenuskindisabled()`. A menu opts out via
  the `guinoskin` command, which must run in the menu's **init script** (newgui's 3rd arg —
  `pushgui()` runs it right after the push). The title tab is removed separately: if newgui's
  4th (header) arg parses as an integer, `showtab = (val != 0)`, so passing `0` kills the tab.
  The redesign uses `newgui <name> [ … ] [ guinoskin ] 0` for main/about/characters.
- **Fonts:** `guifont <name> [ body ]` exists (pushfont/setfont/popfont); all
  `data/fonts/*.cfg` register at startup, and Cinzel is defined there (caps display serif,
  digits and lowercase included).
- **Text colors are limited.** Base colors are hardcoded: guitext/guibutton use the global
  persistent `guitextcolor*` vars (default 180,110,110); guititle is fixed `0xFF8855`.
  Changing those vars would recolor every menu in the game and persist to config, so they
  were **not** touched. Per-string color is only via `\f` escapes, with a fixed palette
  (rendertext.cpp): `\fw` white, `\fa` light grey 192, `\fA` dark grey, `\fY` dark yellow
  (172,172,0 — closest available to aged gold), `\f2` pure yellow, `\f6` orange-red.
  No exact #c9a24b text gold exists.
- **guiimage hover/pressed:** no alternate hover textures. Rollover brightens the image by
  +0.03/channel (near-invisible); mouse-down draws a dark translucent offset ghost
  (`guinopressed` opts out). guiimage **preserves aspect ratio**, centered in a square box of
  `scale × 2 × FONTH` — wide textures letterbox, which the hero banner layout compensates
  for. guiimage's colour argument is effectively a no-op.
- **Other bounds:** text-button **hover color is hardcoded to pure red `0xFF0000`** in
  `button_()` — that's why button labels carry **no** `\f` prefix (an escape would override
  the base color and kill hover feedback entirely). `guibar` draws a thin rule from
  guislider.png, untintable from cfg. Menus are content-sized and screen-centered — nothing
  can be pinned to the screen's bottom edge from cfg. No letterspacing support exists;
  Cinzel caps + scale carry the effect.

## Behavior preservation checklist

All verified by string audit against the `.premokup.bak` originals.

**Main menu** (`newgui main`): startup block unchanged
(`sleep 2500 [ if (! (isconnected)) [ showgui main ] ]`, runs before the gui). Logo image
unchanged. PLAY → `[rpg_charlist; showgui characters]`, OPTIONS → `[showgui Options]`,
ABOUT → `[showgui about]`, EXIT → `[quit]` — all identical. Version line still built as
`(concat "v" $VERSION " - Shattered Shield")`, now wrapped in `concatword "\fa"` (grey) only.

**Character select** (`newgui characters` + helpers): `guistayopen` retained. Cards still
driven by `$rpg_charn` and the same `rpg_charname*/charlevel*/chararch*/charmodel*` aliases.
Click card → `__char_selected = <slot>` (same action string, now on
window_dark/window_dark_sel). Delete X → identical action string (sets
`__char_delete_confirm`, clears `__char_delete_type`, `showgui chardelete`). Empty card →
`[showgui charcreate]`. ENTER WORLD renders **only** when `__char_selected >= 0` and fires
the identical `rpg_enterworld <name>` concatword; otherwise the "Select a character above"
hint shows. Back → `[showgui main]`. Charcreate/chardelete/battlegrounds guis and all
archetype helpers byte-identical.

**About** (`newgui about`): same strings ("SHATTERED SHIELD", `Version $VERSION`, both body
lines verbatim — now with a `\fa` prefix inside the string), Back → `[showgui main]`. The old
`guititle "About"` became a small Cinzel "ABOUT" eyebrow line (the engine tab that duplicated
it is now hidden).

**Options** (presentation only): all 10 category buttons keep their exact
`t:gui.options.*` labels and `showgui "Options: …"` targets; `optindent` logic unchanged; the
landing gui **keeps its engine skin on purpose** — Options is also opened in-game via
Settings in `data/menus/rpg.cfg`, where a panel-less screen would be unreadable over the
world. `part_optionsFooter` keeps its `$arg1` logic, `[ cleargui 1 ]` Back actions and the
`options_advanced` checkbox identical; it is shared by all 17 Options-submenu call sites, so
the whole tree's footer picks up the Cinzel treatment. No setting, cvar, binding or
navigation was changed anywhere. Submenu bodies otherwise remain stock.

## Texture specs

All PIL-generated, RGBA, palette charcoal #101216 / steel greys / aged gold #c9a24b /
ember #e8762d, alpha 238–255 (faint glass; reads as opaque dark if blending is off), subtle
vertical gradient + noise + lit top edge + corner accents:

- `window_dark.png` — 488×512 (exact footprint of window_statistic.png, so all existing card
  overlay math is unchanged), steel edge.
- `window_dark_sel.png` — 488×512, gold edge + faint ember inner glow.
- `window_hero.png` — 1024×256 (4:1) gold banner with ember glow and two diamond studs;
  drawn letterboxed in an 18-FONTH box at guiimage scale 9, with the ENTER WORLD guibutton
  overlaid via the cards' negative-strut pattern. The banner image is **inert** (empty
  action) and the button is the only click target — deliberately, so it cannot double-fire
  with Back (a clickable full-box image would overlap it).

## Closeness to the approved mockup, and known gaps

Main menu: very close — panel-less over the backdrop, logo, Cinzel caps buttons with PLAY
emphasized (1.6 vs 1.35 scale), thin rules, quiet grey version line. Character select:
close — dark glass cards, gold selected frame + gold SELECTED tag replacing `[ SELECTED ]`,
big portraits retained in-card, hero ENTER WORLD banner. About matches the same language.
Options: font-level match only (skin kept, see above).

Documented gaps:

1. Version line sits under the buttons, not pinned to the screen bottom — impossible from cfg.
2. No realm/status chip — none exists in the current cfg (see flags below).
3. Text-button hover is the engine's hardcoded red, and image hover is a +0.03 brighten —
   a gold hover needs a one-line engine change in `button_()`/`icon_()`, out of scope here.
4. No true letterspacing.
5. SELECTED tag uses palette `\fY` olive-gold, not #c9a24b — the gold frame texture carries
   the gold read.
6. The gui box grows when ENTER WORLD's banner appears/disappears with selection (original
   was same-height either way).
7. Charcreate still uses the parchment frame — its helper `__chararchcard` was outside the
   approved scope.

## In-game checks for the validator

1. Launch disconnected: main menu appears over the backdrop with **no window box, no
   watermark, no "main" tab**; logo + PLAY/OPTIONS/ABOUT/EXIT in Cinzel; version line grey
   at the bottom of the stack.
2. PLAY → character select, also panel-less; click each card (selection moves, frame turns
   gold, SELECTED tag appears), click a card twice / click empty space (gui must stay open —
   guistayopen), X → delete dialog, type-name confirm still works, empty slot → charcreate
   opens.
3. Select a character → ENTER WORLD banner appears, button vertically centered on the gold
   strip (the one layout number that could not be tested without running the game: the
   8.3-FONTH pads assume the button row is ~1.5 FONTH at textscale 1.5 — if it sits visibly
   high/low, nudge both pads equally); ENTER WORLD enters the world; Back returns to main
   **without** also triggering ENTER WORLD.
4. With no character selected: hint text shows, no banner.
5. ABOUT from main: panel-less, all text legible over the backdrop, Back returns.
6. OPTIONS from main **and** from in-game Settings: landing buttons in Cinzel, every category
   opens its submenu, footer Back works everywhere, "advanced" checkbox toggles as before,
   change a setting in any submenu and confirm it still applies.
7. Spot-check an unrelated menu (server browser, customize) — should look exactly as before
   (skin and `part_backFooter` untouched).

## Flags — NOT in this branch (follow-up work)

- **Login screen** (Login → Main Menu → Character Select): not implemented — no login gui
  exists anywhere in the current code to restyle. This is new functionality, not a reskin.
- **Realm indicator / selector** ("America - Online", more country servers to come): the
  chip in the mockup is furniture with no backing var/logic in the current code. Needs a
  realm-selection design + backing state before it can be built for real.

Both belong on a follow-up branch once Ed decides how accounts and realm selection should
work.
