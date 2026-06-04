# Crawl auto-player — project notes

> **Keep this file current and LEAN.** First thing a new session reads. Update it in the
> same change whenever the goal, a build/run command, the key files, or a core autopilot
> tactic changes. No status logs / narrative history — just what the next session needs to act.

## Goal (current)
Let a **human drive the autopilot turn-by-turn in a real terminal game session**, watch its
decision dump, and use that to **make the autopilot and its tooling better**. Workflow: launch a
seed in manual mode, step the bot one decision at a time (`Ctrl-V`), read why it chose what it did
(`latest.txt`), and when a decision is wrong — snapshot it (`Ctrl-T`), fix the policy, rebuild,
replay the snapshot.

**We do NOT run the test suite or collect cases now** — `util/ap_tests/run_tests.py`,
`collect_cases.py`, `build_checkpoints.py`, `cases.json`, `.checkpoints/` are **legacy** (kept, not
used). Tune by hand against live play, not the frozen suite.

## Branch baseline + dirs changed
Branch **`auto-player`** is based on the **`0.34.1`** tag. Everything we own is the
`0.34.1...auto-player` diff (51 files, ~7.3k insertions). Dirs touched:
- **`crawl-ref/source/`** — the engine + the autopilot (12 files; see Key files).
- **`crawl-ref/source/util/`** — `autopilot-*.py` analysis/bench helpers (older, mostly legacy).
- **`util/ap_tests/`** — the by-hand debug/snapshot dirs + the legacy test harness.
- **`docs/superpowers/specs/`** — the design specs behind the features.

## Key files
- **`crawl-ref/source/autopilot.cc`** (~5100 lines) — the self-contained brain: the `_decide()`
  policy chain, an RNG-free fight model (`_eval_fight`/DPR/incoming), the skill-benefit projection
  + 100%-focus auto-switcher, and the debug dump (`autopilot_dump_state`) / snapshot
  (`autopilot_snapshot`) + telemetry.
- **`crawl-ref/source/autopilot.h`** — public API (`autopilot_next_command`, `autopilot_dump_state`,
  `autopilot_snapshot`, `autopilot_record_death`, `autopilot_toggle`, `autopilot_pace`).
- **`crawl-ref/source/main.cc`** — `_get_next_cmd()` calls the autopilot when idle; in
  `_keycode_to_command()`: **Ctrl-A** toggle + the debug keys **Ctrl-V / Ctrl-D / Ctrl-T** (these
  intercept before the keymap, so no new `command_type`).
- Small engine hooks: **`end.cc`** (death telemetry), **`initfile.cc`** (`-autopilot` CLI flag),
  **`prompt.cc`** (auto-answer yes/no for unattended play), **`package.cc`** (save-file path for
  snapshots), **`shopping.cc/.h`** + **`player-stats.cc`** (helpers the bot reads),
  **`stash.h`** (made `StashTracker::get_matching_stashes` public — visibility only — so the armour
  projection can run the whole-dungeon "everything seen" query), **`Makefile`/`Makefile.obj`** (build
  `autopilot.o`).
- **`util/ap_tests/play_snapshot.sh`** — replay a snapshot by hand (copies it to a throwaway dir,
  launches crawl WITHOUT `-autopilot`).
- **`util/ap_tests/.debug/`** (gitignored) — live dump: `latest.txt` (current decision, atomic) +
  `decisions.jsonl` (history). **`util/ap_tests/.snapshots/`** (gitignored) — immutable snapshot saves.
- **`docs/superpowers/specs/`** — `…c-auto-player`, `…autopilot-debug-harness`,
  `…skill-investment-projection`, `…stair-camp-avoid-reroute`.

## Build
`cd crawl-ref/source && make -j"$(nproc)"`. Incremental autopilot.cc-only builds are ~4s; keep it
that way (don't move autopilot state into widely-included headers or add `command_type` values).
One-time: `sudo apt install flex`; bundled Lua via `git submodule update --init contrib/lua`;
prebuild DBs once with `./crawl --builddb`.

## Run — drive it by hand, turn-by-turn
```
# start new game (you drive; NO -autopilot)
cd crawl-ref/source
./crawl -name s1 -species Mi -background Fi -extra-opt-first "weapon=war axe" -seed 1

# watch decisions (separate pane)
watch -n0.2 cat util/ap_tests/.debug/latest.txt
```
keys (in-game):
- **Ctrl-V** — step the autopilot one decision; auto-dumps policy + why + threat + nav-memory to `latest.txt`
- **Ctrl-D** — re-dump current state without taking a turn (e.g. after you move by hand)
- **Ctrl-T** — snapshot the exact situation to `util/ap_tests/.snapshots/snap_<place>_t<turn>/` (immutable)

Replay a snapshot by hand: `util/ap_tests/play_snapshot.sh [name]` (default: newest).
`Ctrl-A` toggles full autopilot. The dump reflects the decision AS COMPUTED — pre-execution for
plain commands, post-hoc for the `CMD_NEXT_CMD` act-then-return policies (quaff/berserk/travel);
snapshot-before-step on a suspicious turn to make those replayable.

## Autopilot architecture (how to improve it)
`autopilot_next_command()` → `_decide()` runs a fixed **priority of policies**; each returns a
`command_type`, `CMD_NO_CMD` to pass to the next, or `CMD_NEXT_CMD` if it performed a direct API
action. The dispatch order lives in `_decide()` — **to change behaviour, edit/insert a policy there.**
Each policy can call `_ap_why("…")` at its decision point so the reason shows in the dump (combat
target + descend stair instrumented; add more as needed).

**Principles:** read published state + issue ordinary commands / player-action APIs only (no
keystroke injection, no game-code hacks); never fight surrounded (keep a stair/corner to lure to);
eliminate stucks.

**Key tactics** (priority order): `survival` (cure poison / quaff heal / Trog's Hand / Berserk when
≥2 adjacent / teleport) → `confused_hold` (never move while confused) → `retreat`/`stair_lure`
(bail a pack up a cleared level, reroute via `s_avoid_down`) → `stairdance` (peel a pack 1-2 at a
time up an up-stair) → `vs_summoner`/`reach_choke`/`position` (funnel to a corridor/corner) →
`buff` (Berserk/Finesse/Heroism) → `combat` (summoner-first, then ranged, then kill-weakest) →
`equip_armor`/`gear`/`shop`/`god`/`rest` (rest to full before exploring) → **`explore`** → `descend`.

- **Explore = the engine's own `CMD_EXPLORE` only** (greedy: visits + grabs item piles, routes
  natively). A level is marked **`cleared`** when autoexplore reports "Done exploring." (a zero-turn
  no-op). Descend is gated on `cleared`, so the bot fully explores before descending. (The old
  custom frontier flood + stair-sweep are off; `AP_SWEEP` re-enables the sweep for A/B.)
- **Skill training (default ON):** every `AP_SKILL_RECONSIDER_TURNS` (200) turns the bot projects
  +N skill-points into each allowed skill (Fighting / wielded-weapon / Dodging / Armour /
  Shields-if-equipped) using REAL engine math, scores each by survival/kill rounds vs a curated
  depth archetype, and trains the single best at 100%. The dump's SKILL BENEFIT PROJECTION table
  shows it (`NOW` = current focus, `*` = would-pick). `AP_NO_AUTO_SKILLS` reverts to engine training.
- **Armor projection + summon/equip (default ON):** mirrors skills — for every armour slot it
  enumerates the KNOWN dungeon pieces via the **whole-dungeon stash search**
  (`StashTrack.get_matching_stashes` with a match-all pattern — the same query Ctrl-F ".." runs; we
  do NOT use `ST_ItemIterator`, which silently terminates early when a level's first stash is a
  featureless feature → table collapsed to inventory-only) plus inventory, minus shops; deduped: artefacts
  each, else one-per-`(sub_type,ego)` keeping highest enchant), projects equipping each (AC/EV/SH via
  an exact content-swap of the worn item read through the engine getters; analytic for empty slots),
  scores by archetype `dieR` + net-new resist, and picks a per-slot winner. Table layout: a `[worn]`
  baseline row per occupied slot, then **identified** candidates (scored + winnable), then
  **unidentified** floor pieces as INFO-ONLY rows (`[D:n, unid -- assume +0]` — never auto-summoned,
  since their hidden stats would let them perpetually re-win and thrash; they get picked up normally
  on explore, which IDs them). `_policy_equip_armor`, when safe: equips the best identified winner,
  **SUMMONING it straight into the pack if not held** (the item-teleport HACK, below — NO walking),
  then drops every unequipped armour spare (pack = equipped gear only; we re-summon on demand). The
  dump's ARMOR BENEFIT PROJECTION shows it. Recomputed + CACHED on a real trigger (new armour seen /
  branch change / `AP_ARM_RECONSIDER_TURNS`) and after each equip/drop; SKILL table cached the same
  way. `AP_NO_ARMOR_PROJ` keeps the table but stops the acting.
- **GAME-LOGIC HACK — item teleport (`_ap_summon_item`):** the armor system deliberately VIOLATES the
  "read state + ordinary commands only" principle: instead of travelling to a known floor item, it
  **fabricates the item directly into inventory** from the stash-tracker's identified copy (via the
  engine pickup primitive `move_item_to_inv`, zero turn cost — same call acquirement uses). This
  eliminates long cross-level walks while keeping the compare-against-all-ever-seen logic. Trade-off:
  the physical original on an unvisited level is left in place, so the summon makes a benign world
  DUPLICATE we never revisit (the table dedup collapses it). Dropped spares get `ISFLAG_DROPPED`, so
  autopickup + greedy explore don't re-grab them (no thrash). This is the ONLY intentional game-state
  mutation in the autopilot — everything else still uses published state + player APIs.
- **Nav-memory persistence:** the cleared-levels set + sub-branch/Lair entrances + avoid-set are
  mirrored into `you.props` each turn (`_persist_ap_state`) and restored once on load
  (`_restore_ap_state`) so ascend/peel/stairdance survive a reload.
- **Anti-stuck watchdog** (USER RULE): a stuck loop (confined+XP-starved for `AP_STUCK_TURNS`, or a
  busy-spin) **SUICIDES** with a `trapped` record rather than rerouting — a hidden reroute masks
  bugs. Fix the real nav gap in the responsible policy. (Caveat for hand-stepping: `_decide`
  re-enters this watchdog, so sitting ~4000 turns on one level then stepping can suicide.)

## Env knobs
- **Debug/run:** `CRAWL_AP_DEBUG_DIR` (dump dir, default `../../util/ap_tests/.debug/`),
  `CRAWL_AP_SNAP_DIR` (snapshots), `CRAWL_AUTOPILOT_DELAY=<ms>` (pace), `CRAWL_AUTOPILOT_FAST=1`
  (no rendering), `CRAWL_AUTOPILOT_TELEMETRY=<path>` (JSONL telemetry; keep ON consistently — not
  RNG-pure), `CRAWL_AP_MAX_TURNS` (hard cap), `AP_STUCK_TURNS` (watchdog).
- **Skill switcher:** `AP_NO_AUTO_SKILLS` (disable), `AP_SKW_SURVIVE` / `AP_SKW_KILL` (score weights,
  default 1 / 20), `AP_SKILL_RECONSIDER_TURNS` (200), `AP_SKILL_PROJECT_XP` (override N).
- **Armor projection:** `AP_NO_ARMOR_PROJ` (stop summon/equip/drop; keep table), `AP_ARM_SURVIVE` /
  `AP_ARM_RESIST` (score weights, default 1 / 0.5), `AP_ARM_RECONSIDER_TURNS` (200; safety-net
  recompute cadence).
- **Headless dump:** `AP_DUMP_EVERY=N` writes the full state dump (incl. both projection tables) to
  `latest.txt` every N autopilot decisions (the Ctrl-V/D keys never fire under `-autopilot`).
- **Tactic toggles (A/B):** `AP_SWEEP` (re-enable stair-sweep), `AP_NO_STAIRDANCE`, `AP_NO_CHOKE`,
  `AP_NO_LURE`, `AP_NO_PORTAL`, `AP_NO_RUNE_RUSH`, `AP_NO_JEWEL`, `AP_LAIR_XL`, `AP_REST_PCT`.
- **Diagnostics (→ telemetry):** `AP_SPIN_DIAG`, `AP_COMBAT_DIAG`, `AP_DESCEND_DIAG`, `AP_MAPDUMP`,
  `AP_ALTARDUMP`, `CRAWL_AP_NOMODEL` (verify the fight model is RNG-free), `CRAWL_AUTOPILOT_LOG`.
