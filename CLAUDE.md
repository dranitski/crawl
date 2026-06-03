# Crawl auto-player — project notes

> **Keep this file current and LEAN.** First thing a new session reads. Update it in
> the same change whenever the goal, the test workflow, a build/run command, or a core
> autopilot tactic changes. No status logs / narrative history — just what the next
> session needs to act.

## Goal (current)
Build a **re-runnable death-checkpoint TEST SUITE** for the native-C DCSS autopilot and
tune the autopilot until **≥75 % of the active tests pass**. Once 75 % is reached, **add
more tests** (grow toward 40 total via `collect_cases.py --append`; only add when the
current set is already ≥75 %). A few genuinely-unwinnable cases may be marked `wontpass`
(with a reason) so they don't block the target — but **never delete a case**.

Each case is a **unique `(seed, place)`** — same seed at different depths is fine
(`seed3 D:4` + `seed3 D:5`), but never two identical `(seed, place)`.

**Workflow (strict):** concentrate on **ONE failing case at a time** — trace it, fully
understand the losing fight, fix it, confirm that one case passes — and only THEN run the
full suite (to catch regressions). Do not tune blindly against the whole suite.

A *test case* = `(seed, place)` where `place` is a level the autopilot died/got trapped on.
The harness checkpoints the **first entry** of that level and resumes the autopilot from it.
**The ONLY pass criterion: the original death level is FULLY EXPLORED** — a `cleared`
telemetry event for that level (frontier emptied with nothing in view). Descending past it,
fleeing, or surviving-without-clearing does **NOT** count. FAIL = died/trapped before clearing
it, or timed out without clearing it.

## The autopilot (native C, no Lua/controller)
`crawl-ref/source/autopilot.cc` (+ `.h`) is a self-contained brain. `autopilot_next_command()`
runs a fixed **priority of policies**; each returns a `command_type`, `CMD_NO_CMD` to pass to
the next, or `CMD_NEXT_CMD` if it performed a direct API action. Dispatch order lives in
`_decide()`. Principles: read published state + issue ordinary commands / player-action APIs
only (no keystroke injection, no game-code hacks); no wands for the fighter; eliminate stucks.

Key tactics (anti-surround is the theme — **never fight surrounded; keep a stair/corner to lure to**):
- **survival** — cure lethal poison; quaff known heal/cure; Trog's Hand; **Berserk when ≥2 adjacent
  or a tough one is** (even below the buff HP gate); known teleport; last-ditch unid quaff/scroll.
- **retreat / stair_lure** — bail a dangerous pack up a CLEARED level before contact, reroute a
  different stair (`s_avoid_down`) to land away from it.
- **stairdance** (primary anti-surround) — vs a pack (≥3 within 5), lure them to an up-stair and
  peel 1-2 onto the cleared level above; works at ALL depths.
- **reach_choke / position** — back into a corridor/corner vs a closing pack (everywhere; needs ≥3
  near for reach_choke; position needs ≥3 within 2).
- **buff** — Trog Berserk / Okawaru Finesse(≥TOUGH) / Heroism for a tough+ fight.
- **combat** — attack best target (ranged/casters first); avoid chasing kiting casters / submerged.
- **gear / shop / god / rest / explore / descend** — equip best known; join Trog/Okawaru (Temple
  detour); rest when hurt; explore frontier; descend stone stairs toward depth.

**Nav-memory persistence (critical for peel/stairdance across a reload):** the cleared-levels set
+ recorded sub-branch/Lair entrances + avoid-set are mirrored into `you.props` every turn
(`_persist_ap_state`) and restored once on load (`_restore_ap_state`). Without this, a resumed
game (every test, and any user reload) loses `_safe_to_ascend` and all ascend/peel tactics break.

**Anti-stuck watchdog** (in `_decide`): terminates a run that's confined+XP-starved or busy-spinning,
so no run loops forever. Plus a hard **`CRAWL_AP_MAX_TURNS`** cap (the test harness sets 3000).

## Build
`cd crawl-ref/source && make -j"$(nproc)"`. Incremental autopilot.cc-only builds are ~4s; keep it
that way (don't move autopilot state into widely-included headers or add `command_type` values).
One-time: `sudo apt install flex`; bundled Lua via `git submodule update --init contrib/lua`;
prebuild DBs once with `./crawl --builddb`.

## Run (watchable)
```
./crawl -name foo -species Mi -background Fi -extra-opt-first "weapon=war axe" -autopilot -seed 30
```
`-autopilot` drives it; **Ctrl-A** toggles. `CRAWL_AUTOPILOT_DELAY=<ms>` paces actions.
Headless fast mode: `CRAWL_AUTOPILOT_FAST=1` (no rendering; for tests/speed).

## Test suite — `util/ap_tests/`
- `cases.json` — the committed case list: `[{"seed","place","outcome", optional "wontpass":"reason"}]`.
  `wontpass` cases are excluded from the pass-rate denominator (still kept + reported).
- `.checkpoints/` (gitignored) — saved games at first-entry of each case's level. **Stable artifacts:
  build ONCE, do NOT rebuild while tuning** (tuning changes only the *resume* behaviour). Rebuilding
  with a changed binary re-collects different deaths and moves the target.
- `collect_cases.py [N] [max_seed] [timeout] [workers]` — run seeds in parallel, pick N distinct
  death levels → `cases.json`.
- `build_checkpoints.py [timeout] [workers] [--force]` — build the checkpoints (CRAWL_AP_SAVE_AT).
- `run_tests.py [wall_timeout=90] [workers] [--turns=3000] [-v]` — parallel, isolated, turn-capped.
  Deterministic (verified: identical across runs). Exit 0 iff all ACTIVE (non-wontpass) tests pass.
- `trace_case.py <case_id|all> [tail] [timeout]` — dump a resume's last turns + death (debug a case).
- `test.sh [...]` — build + run from any cwd (`--build` to rebuild first).
- Run from `util/ap_tests/`. A full run is ~45-90s on 16 cores (bounded by the turn cap).

**Telemetry:** `CRAWL_AUTOPILOT_TELEMETRY=<path>` → JSONL: per-turn `t` snapshots (place/xl/hp/
policy/monsters/danger/resources), authoritative `death`/`trapped` records, and `cleared` (level
fully explored). NOTE: telemetry emission is NOT RNG-pure — keep it ON consistently.

## Status (15-case suite, seeds 1-8) -- TARGET MET, GROWING
- **9/12 active PASS = 75%** (target met). 15 cases total, 3 wontpass (genuine raw-power deficits, not
  tactics gaps): s1_D-6 (xl4 shafted to D:6), s4_D-8 (~8-monster mega-warband at xl9), s7_D-4 (xl4
  godless vs a two-headed ogre that out-trades it 2:1). Active FAIL: s1_D-5, s8_D-2 (xl3 vs 5 gnolls),
  s8_D-4 (hp10 checkpoint). PASS: s2_D-4, s2_D-8, s3_D-1, s4_D-6, s5_D-4, s5_D-6, s6_D-4, s6_D-5, s7_D-3.
- **The lever that worked: KILL-WEAKEST-FIRST combat** (target lowest-HP reachable enemy -> pack thins
  fastest -> incoming DPR drops each turn). Robustly won the marginal godless pack fights where
  POSITIONAL tactics (corridor-lure/reach_choke/stairdance) only thrashed (the fights are at the
  win/lose edge, so positional changes fork-FLIP cases unpredictably; a robust combat change doesn't).
- Shipped tactics: nav-memory PERSISTENCE, no-dither vs casters, berserk-when-surrounded, Okawaru
  Finesse on tough, descend-discipline (never flee down; never descend with a hostile in view; level
  CLEARED before a Dungeon down-stair), combat HOLD-COVER, KILL-WEAKEST-FIRST (+NASTY-first tried,
  reverted -- forked a case).
- **Workflow proven:** reach 75% -> `collect_cases.py --append` (improved bot dies at new deeper
  levels = new unique (seed,place) cases) -> build+commit their .cs fixtures -> tune the batch back to
  >=75% (win the winnable; wontpass genuine power-deficits) -> repeat toward 40.
- **To grow further you must first make the bot die DEEPER** (append re-runs the same seeds; with an
  unchanged binary it finds no new deaths). So growth is gated by genuine bot improvement -- the next
  batch needs the bot to survive the current deepest deaths and reach new levels.
