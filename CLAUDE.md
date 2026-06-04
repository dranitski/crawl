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
- **confused_hold** — while `you.confused()`, NEVER move (every move randomizes → staggers into
  foes); attack an adjacent foe (cleave), else `CMD_WAIT` it out. Survival quaffs curing if held.
- **vs_summoner / smiter-choke** (`_mode_vs_summoner`, above reach_choke) — vs a summon-flood
  (Eustachio's imps) OR a SMITER pack (a priest + ≥2 ranged), funnel to a 1-wide choke so summons
  come single-file and only ONE priest holds LOS. Fires even with one foe adjacent.
- **reach_choke / position** — back into a corridor/corner vs a closing pack (everywhere; needs ≥3
  near for reach_choke; position needs ≥3 within 2).
- **buff** — Trog Berserk / Okawaru Finesse(≥TOUGH) / Heroism for a tough+ fight.
- **combat** — attack best target: SUMMONER (non-summoned) first when summons present, then
  ranged/casters, then kill-weakest; avoid chasing kiting casters / submerged.
- **gear / shop / god / rest / explore / descend** — equip best known; join Trog/Okawaru (Temple
  detour); **REST TO FULL HP before exploring** (`AP_REST_PCT`, default 100 — user rule: never
  explore unhealthy/berserk-exhausted; only fires with no hostile in view); explore; descend.

**Nav-memory persistence (critical for peel/stairdance across a reload):** the cleared-levels set
+ recorded sub-branch/Lair entrances + avoid-set are mirrored into `you.props` every turn
(`_persist_ap_state`) and restored once on load (`_restore_ap_state`). Without this, a resumed
game (every test, and any user reload) loses `_safe_to_ascend` and all ascend/peel tactics break.

**Anti-stuck watchdog** (in `_decide`, USER RULE): a stuck loop (confined+XP-starved for
`AP_STUCK_TURNS`, or busy-spin) **SUICIDES immediately** — terminates with a `trapped` record — it
does NOT reroute (`_unstick` deleted). Rationale: a hidden reroute MASKS bugs (it hid seed 6's
20k-turn D:3↔D:4 oscillation as "alive"); suiciding makes stalls VISIBLE so they get fixed at the
source. A genuine nav gap must be fixed in the relevant policy, never rescued here. Plus a hard
**`CRAWL_AP_MAX_TURNS`** cap (test harness sets 3000). Diagnostics (env-gated, write to telemetry):
`AP_SPIN_DIAG` (busy-loop cmd), `AP_COMBAT_DIAG` (target reachability), `AP_DESCEND_DIAG` (downstair
routing). **Refused-command guard:** `CMD_SAFE_WAIT`/`CMD_REST` are engine NO-OPs when a monster/
cloud is in view (turn doesn't elapse → spin → suicide); use `CMD_WAIT` for intent-to-wait, and
`_policy_rest` skips a rest that just no-op'd. `_step_toward` bails on self / non-adjacent pathfind
result (a (0,0) dir ASSERT-crashes `direction_to_command`). `_nearest_down_avoiding` routes to the
nearest REACHABLE downstair (a walled-off nearest one used to pin the bot in an infinite bounce).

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

## Debug harness — tune the bot BY HAND, turn-by-turn (spec: docs/superpowers/specs/2026-06-04-…)
Run WITHOUT `-autopilot` (you drive); keys (in `_keycode_to_command`, override their defaults):
**Ctrl-V** step one autopilot decision + auto-dump why/vars · **Ctrl-D** dump on demand (no turn) ·
**Ctrl-T** snapshot game+autopilot state aside. Dump → `CRAWL_AP_DEBUG_DIR` (default
`../../util/ap_tests/.debug/`, relative to the `crawl-ref/source` run dir): `latest.txt` (atomic;
view with `watch -n0.2 cat util/ap_tests/.debug/latest.txt`) + `decisions.jsonl`. Snapshots →
`CRAWL_AP_SNAP_DIR` (default `.snapshots/`, never overwritten); replay a throwaway copy by hand with
`util/ap_tests/play_snapshot.sh [name]`. Per-policy reasons via `_ap_why(...)` (combat target +
descend stair instrumented; others show pol name — add more on demand). **Post-move model:** the
dump reflects the decision AS COMPUTED — pre-execution for plain commands, post-hoc for the
`CMD_NEXT_CMD` act-then-return policies (quaff/berserk/teleport/travel); snapshot-before-step on a
suspicious turn to make those replayable. (KNOWN, unfixed by request: stepping re-enters the full
`_decide` incl. the watchdog/turn-cap — sitting ~4000 turns on one level then stepping can suicide;
and first Ctrl-V runs the one-shot `configured` block that disables the human's confirm prompts.)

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

## Status (18-case suite, seeds 1-8) -- 75% TARGET MET; GROWTH STALLED ON GODLESS POWER
- **9/12 active PASS = 75%** (gate met, knife-edge). 18 cases, 6 wontpass: s1_D-5 (xl6 godless vs
  orc+wizard+priest+shadow-imp triple-caster), s1_D-6 (shaft), s2_D-8 (xl9 NASTY killer-bee+2headed-
  ogre+pyromancer), s4_D-8 (mega-warband), s7_D-4 (two-headed ogre xl4), s8_D-2 (5 gnolls+adder xl3).
  Active FAIL (honestly unwon, godless deficits): s5_D-4 (2 orc priests = 24 AC-ignoring smite/turn),
  s6_D-2 (xl3 war-axe whiffs an evasive adder while poison ticks), s6_D-5 (ogre+priest stair-camp
  bursts on arrival). PASS incl. new deeper cases s4_D-7, s8_D-5.
- **WINS this session via SPECIFIC, zero-regression matchers** (the proven approach -- broad/positional
  changes fork-FLIP the whole suite, net-zero; narrow per-situation matchers win cleanly):
  `_mode_confused_hold` won s2_D-4 (orc-wizard confusion); `_mode_vs_summoner` won s6_D-4 (Eustachio).
- **Hard truth about the frozen suite:** deterministic RNG makes it FORK-NOISE-DOMINATED -- any
  behavior change reshuffles which marginal fights are won/lost. The old "9/12" leaned partly on a
  BUG (CMD_SAFE_WAIT no-op → spin → watchdog-flee escape) that the watchdog-suicide change removed.
  Tests STOP at `cleared` (never test descending), and checkpoints are frozen from an OLDER binary, so
  a green test ≠ the live bot clears that level from a fresh start.
- **Growth is HARD-GATED on godless power.** The early death-checkpoints capture the bot GODLESS at
  xl3-7 (it dies before reaching the Temple/Trog, so no Berserk -- its key tool). Multi-monster
  caster/priest/summoner packs genuinely out-trade a no-berserk MiFi. rest-to-full helps but also
  forks some from-start paths SHALLOWER (seed 2 D:8→D:4). `collect_cases --append` now mostly finds
  fork-artifacts at already-shallow levels, not genuine new DEPTH -- to grow meaningfully the bot must
  reach the Temple/Trog earlier (a from-start improvement that the frozen godless checkpoints can't
  show) OR survive the deepest current deaths (D:8) to reach D:9+.
- **Next-session levers to try:** break-LOS-to-smiters (retreat behind a wall vs orc priests, s5_D-4);
  win s6_D-5 by not re-descending into the camped ogre (avoid-down on peel); reach Trog earlier
  from-start to unlock berserk for the godless deficits → deeper → real growth.
