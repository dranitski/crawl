# Autopilot debug harness — design

**Date:** 2026-06-04
**Status:** approved, ready for implementation plan

## Purpose

Give a human the ability to **single-step the native-C DCSS autopilot turn-by-turn while
driving the game by hand**, and to **see exactly what the autopilot decided and why** after
each step. This replaces the previous "tune blindly against a frozen test suite" workflow
(which has stalled for several sessions, dominated by deterministic-RNG fork noise) with a
hands-on loop: the human watches the bot's reasoning live, spots a wrong decision, snapshots
that exact situation, and we fix the responsible policy and replay the *identical* state.

The goal is **observability + fine-tuning ergonomics**, not new autopilot tactics.

## Background / constraints (verified against the live code)

- `autopilot_next_command()` → `_decide()` (`autopilot.cc:4142`/`4151`) runs a fixed priority
  of policies. Each returns a `command_type`, `CMD_NO_CMD` to pass, or `CMD_NEXT_CMD` if it
  **already performed a direct API action** (travel/ability/quaff/read). There are ~30
  `CMD_NEXT_CMD` (act-then-return) sites, so a *pure* pre-execution dry-run is not free.
- `_decide()` already computes `(result, pol)` and calls `_telemetry_tick(result, pol)` at the
  end — the chosen policy + command is centralized there.
- `_keycode_to_command()` (`main.cc:2787`) intercepts raw keys **before** the keymap, and
  already does exactly this for `CONTROL('A')` (toggles autopilot, returns `CMD_NEXT_CMD` so no
  game turn elapses). New `case CONTROL('X'):` entries drop in the same way.
  - **No new `command_type` values** → no widely-included-header rebuild → keeps the ~4s
    incremental-build constraint from CLAUDE.md.
  - Interception there **overrides** any default keymap binding for that key.
- `save_game(false)` (`files.cc:2628`, via `save_game_state()`) writes the save **package
  without exiting**. Autopilot nav-memory is already mirrored into `you.props` every turn by
  `_persist_ap_state()` (`autopilot.cc:4093`) and restored by `_restore_ap_state()`, so a saved
  package is a self-contained snapshot of both game state and autopilot memory.
- An existing `util/ap_tests/play_snapshot.sh` already copies an immutable snapshot into a
  throwaway dir and launches crawl **without** `-autopilot` for hand-play. The save naming
  convention is `s<seed>` (e.g. `s6.cs`).

### Design decisions (locked during brainstorming)

1. **Post-move dump** model (not a true pre-move dry-run): we dump the decision as it is
   computed. For plain-`command_type` policies this is effectively pre-execution; for the ~30
   act-then-return policies it is post-hoc. Robust, low-risk, no preview≠reality drift.
2. **Human-readable `latest.txt` (overwritten) + appended `decisions.jsonl` log.**
3. **Step granularity = one autopilot *decision*.** A run-type command (explore/rest/travel)
   is allowed to run to completion; crawl auto-interrupts these on danger, so control naturally
   re-enters the decision loop at the interesting moments.

## Out of scope

- No new autopilot *tactics* or policy behavior changes.
- No changes to the headless test-suite run path. All new code is additive and gated behind
  the new keys / an env var, so `run_tests.py` / `collect_cases.py` behavior is unchanged.
- The uncommitted `_mode_stair_camp_bail` + `CRAWL_AP_SAVE_AT_TURN` working-tree diff is
  prior-session tactic work and is left untouched by this feature.
- No true side-effect-free dry-run (explicitly deferred; the post-move dump is the chosen
  fallback). A future enhancement could guard the ~30 act-then-return sites.

## Components

### 1. Decision instrumentation (`autopilot.cc`)

A file-static struct records the most recent decision, populated inside `_decide()` right where
`(result, pol)` are finalized (next to the existing `_telemetry_tick` call):

```
struct ap_decision {
    int          turn;        // you.num_turns
    string       place;       // level_id::current().describe()
    int          xl, hp, hp_max;
    command_type command;     // the chosen command (result)
    const char  *pol;         // policy name that fired
    string       why;         // human reason (see below)
    // plus a snapshot of the autopilot's tracked state (see dump fields)
};
static ap_decision g_ap_last;
```

**`why` string — what's actually achievable:** `_decide()` only sees the final `(result, pol)`
pair; it cannot observe *why* a policy chose what it did (which combat target, which internal HP
gate, which monster triggered a retreat). So the honest baseline `why` is **the policy name plus
a recomputed generic state summary** (the danger survey + key flags), NOT the policy's true
internal reasoning.

To get real reasons, add a lightweight `_ap_why(fmt, ...)` helper (writes a file-static
`g_ap_why`, reset at the top of each `_decide()`). A policy calls it at its decision point, e.g.
`_ap_why("combat: target %s @%d (ranged-first)", name, dist)`. The few highest-value policies
(combat target choice, survival, the `_mode_*` matchers, descend/explore target) are instrumented
**from the start** — that per-policy reason is the actual value of the dump. Uninstrumented
policies fall back to the baseline (pol-name + survey). More reasons are added on demand as
confusing cases surface.

The instrumentation is cheap (a struct assignment per turn) and always on; it does not depend
on `s_active`, so it works whether or not the game was launched with `-autopilot`.

### 2. State dump — `autopilot_dump_state()` (`autopilot.cc`, exported in `autopilot.h`)

Writes to a debug directory: `CRAWL_AP_DEBUG_DIR` env, default `util/ap_tests/.debug/`
(created on first write; gitignored).

- **`latest.txt`** — overwritten each call. Human-readable, sections:
  - Header: turn, place, XL, HP/maxHP, gold, god + piety, hunger/berserk/confused status.
  - **Decision:** `pol`, `command` (symbolic name), `why`.
  - **Autopilot vars:** cleared-levels set, `s_avoid_down`, `s_lair_pos`, `s_subbranch`(+diff),
    `s_temple_done`, `s_standoff`, `s_lure_fled`, watchdog counters (anchor/xp/spin turns),
    config knobs (`branch_xl`, `stuck_turns`, rest pct).
  - **Threat survey:** monsters in view — name, distance, threat level, adjacency, ranged/caster/
    priest flags; counts (adjacent / within-5 / total).
  - View with `watch -n0.2 cat util/ap_tests/.debug/latest.txt` in a second terminal pane.
- **`decisions.jsonl`** — one JSON line appended per dump (same fields, machine-readable) for
  scrollback and replay.

`latest.txt` is written **atomically** (write `latest.txt.tmp`, then `rename()` over
`latest.txt`) so a `watch cat` in the other pane never catches a torn half-written file.

Symbolic command names use the existing **`command_to_name(cmd)`** (macro.cc) — no local switch.

### 3. Keybindings (`main.cc`, in `_keycode_to_command`)

Each new `case` calls an autopilot function and returns `CMD_NEXT_CMD` (no turn) unless noted.
Key choices verified free / low-value in normal console play; defined so they are easy to change
in one place. Shadowed defaults noted.

| Key      | Action                                                            | Shadows (default) |
|----------|-------------------------------------------------------------------|-------------------|
| `Ctrl-V` | **Step:** run one autopilot decision, then auto-dump.             | (unbound)         |
| `Ctrl-D` | **Dump:** dump current state + last decision on demand. No turn.  | `CMD_MACRO_MENU`  |
| `Ctrl-T` | **Snapshot:** save game+autopilot state aside. No turn.           | (unbound)         |

- **`Ctrl-V` (step):** calls `autopilot_next_command()` once and **returns its result** so the
  engine's normal `process_command` executes it (advancing the game by that decision). Before
  returning, it calls `autopilot_dump_state()` so `latest.txt` reflects the decision being made.
  - For a plain `command_type` result the move has not executed yet → dump is pre-execution.
  - For a `CMD_NEXT_CMD` result the action already ran inside the call → dump is post-hoc.
  - Works regardless of whether `-autopilot` was passed.
- **`Ctrl-D` (dump):** calls `autopilot_dump_state()` only; returns `CMD_NEXT_CMD`. Useful after
  the human moves manually and wants to inspect current state + the last recorded decision.
- **`Ctrl-T` (snapshot):** calls `autopilot_snapshot()`; returns `CMD_NEXT_CMD`.

### 4. Snapshot — `autopilot_snapshot()` (`autopilot.cc`, exported)

1. `_persist_ap_state()` — mirror autopilot vars into `you.props` (so they ride inside the save).
2. `save_game_state()` (files.cc:2683, the public "save without exiting" wrapper that also
   handles the `seen_hups` edge) — commit the save package without exiting.
3. Copy the live save package (`you.save->get_filename()`, the `.cs`) to
   `<SNAP_DIR>/<label>/saves/<name>.cs`, where:
   - `SNAP_DIR` = `CRAWL_AP_SNAP_DIR` env, default `util/ap_tests/.snapshots/`.
   - `<label>` = an auto-incrementing counter (`snap-001`, `snap-002`, …) plus place+turn in the
     name for readability, e.g. `snap-003_D-4_t512`. Snapshots are **never overwritten**.
4. Print a one-line confirmation to the message area with the snapshot path.

The copied package is treated as immutable. Resume a throwaway copy with `play_snapshot.sh`
(generalized to take the `-name` / snapshot dir rather than the hard-coded `s6`).

### 5. Resume / replay (`util/ap_tests/play_snapshot.sh`)

Generalize the existing script: accept a snapshot dir and derive `-name` from the `.cs` filename
(instead of hard-coding `s6`). Behavior otherwise unchanged: copy the immutable snapshot into a
fresh `mktemp` dir, symlink `saves/db` + `saves/des`, launch crawl **without** `-autopilot` so
the human plays the exact captured situation by hand, replayable any number of times.

## The workflow this enables

1. Launch seed 1 by hand:
   `./crawl -name s1 -species Mi -background Fi -extra-opt-first "weapon=war axe" -seed 1`
2. In a second pane: `watch -n0.2 cat util/ap_tests/.debug/latest.txt`
3. Press `Ctrl-V` to step the autopilot one decision at a time; read the policy + `why` + vars.
   Between steps, freely inspect map / inventory / skills / known items / overmap by hand.
4. When a decision is wrong, press `Ctrl-T` to snapshot the exact state, quit.
5. We fix the responsible policy, `make -j"$(nproc)"`, then `play_snapshot.sh <snap>` to replay
   the identical situation and confirm the corrected decision (deterministic A/B; immune to the
   RNG re-forking that plagues from-start runs).

## Error handling

- Dump/snapshot before the game world exists (main menu) or with no save: guard on
  `crawl_state.io_inited` / `you.on_current_level`; no-op with a message rather than crash.
- Debug/snapshot directories created on demand (`mkdir -p` semantics); failures print a message
  and are non-fatal (never abort the game).
- `save_game(false)` asserts `you.on_current_level || Options.no_save`; the snapshot key only
  fires during normal play so this holds.

## Testing

- **Build:** confirm incremental `autopilot.cc`-only and `main.cc`-only builds still succeed and
  stay fast (no new `command_type`).
- **Manual smoke (seed 1):** launch by hand; `Ctrl-V` advances exactly one decision and writes
  `latest.txt`; `Ctrl-D` re-dumps without advancing; `Ctrl-T` writes an immutable snapshot dir.
- **Resume:** `play_snapshot.sh <snap>` loads the captured state for hand-play; original snapshot
  file is unchanged after a load (load consumes only the throwaway copy).
- **Regression:** `run_tests.py` produces identical results to before (new code is gated; the
  headless path is untouched). Spot-check telemetry determinism note in CLAUDE.md still holds.

## File touch list

- `crawl-ref/source/autopilot.cc` — decision struct + `_decide()` population; `autopilot_dump_state()`;
  `autopilot_snapshot()`; command-name helper.
- `crawl-ref/source/autopilot.h` — declare the two exported functions.
- `crawl-ref/source/main.cc` — three `case CONTROL(...)` entries in `_keycode_to_command`.
- `util/ap_tests/play_snapshot.sh` — generalize `-name`/snapshot-dir handling.
- `.gitignore` (ap_tests) — ignore `util/ap_tests/.debug/` and `util/ap_tests/.snapshots/`
  (saves are large binaries; both are already effectively untracked).
- `CLAUDE.md` — document the debug keys + the new tune-by-hand workflow.
```
