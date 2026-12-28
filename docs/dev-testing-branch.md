# Dev-testing branch workflow (Neo / Scout / Jarvis)

Set up Dec 26, 2026 on Ed's direction. One shared testing branch replaces
sending map zips back and forth.

## Branches
- `dev-testing` - shared development/testing branch. Neo and Scout pull from
  it and push map/test tweaks to it. Based on v0.1.221-test (487a592).
- `lua-ui-framework` - current canonical publish branch (Jarvis only).
- `master` - stable. Nobody merges to master except Jarvis on Ed's word.

## Roles
- Neo (mapping/QA): pulls `dev-testing`, pushes map tweaks to `dev-testing`
  (or a `neo/<topic>` branch + PR into `dev-testing` for bigger changes).
  Screenshots/measurements with every push. Most updated map always lives
  here - commit SHA is the version, no zip hashes.
- Scout (Autopilot test harness, Freebuff): pulls `dev-testing`, runs
  Warrior route/waypoint tests against that exact commit, pushes test
  harness/report tweaks to `dev-testing` or `scout/<topic>`. Feedback
  names the commit SHA tested.
- Gemini: visual QA review of proof screenshots (no repo access).
- Jarvis (canonical): reviews every dev-testing change, resolves
  conflicts, merges validated work to the publish branch, builds,
  packages, publishes. Publish gate: Ed's explicit word only.
- Ed: playtest verdict gates every version; merge-to-master and publish
  are separate words.

## Rules
1. Nobody pushes to `master`. Nobody publishes/releases except Jarvis
   on Ed's word.
2. No force-push, no branch deletion on `master` or `dev-testing`.
3. Explicit file lists only - never `git add -A`. No build dirs, no
   `rpg.db`, no debug/diag files, no secrets in commits.
4. Every push states: what changed, proof (screenshots/measurements/
   test report), roadblocks exact. A commit without proof is not done.
5. After each publish, Jarvis fast-forwards/merges the publish branch
   into `dev-testing` so Neo/Scout always start from the newest map.
6. Conflicts: stop, name them, Jarvis resolves - nobody force-resolves
   over another lane's work.
7. Loop: Gemini visual close -> Scout live confirm -> feedback to Neo
   -> Neo fixes on dev-testing -> Jarvis validates -> Ed publish word.

## Access
- Scout: Freebuff GitHub App already installed on this repo (writable,
  Shattered-Shield + Cube-3 only).
- Neo: needs a GitHub identity invited as collaborator, or fork + PR
  into `dev-testing` (repo is public). Until invited, Neo works via
  fork/PR - same branch target, Jarvis merges.
