# Autopilot run-log — design

## Goal
Each autopilot run produces an extensive, human-readable, per-turn event log so the
human can read what happened and find autopilot problems. Format: one event per line,

```
<turn> [<SYSTEM>] <text>
```

Many lines per turn, in the order events occur. Six systems: `GAME`, `DAMAGE`,
`ENEMY`, `DECISION`, `EQUIP`, `SKILL`.

This is a **new artifact**, distinct from the existing JSONL telemetry
(`CRAWL_AUTOPILOT_TELEMETRY`) and the `latest.txt` decision dump. It is the ground-truth
human-readable narrative: the engine's own message stream plus measured damage.

## Constraints
- **Self-contained in `crawl-ref/source/autopilot.cc`** — no engine/main.cc edits, no new
  widely-included header state, so the ~4s incremental autopilot-only build stays fast.
- **Read-only / RNG-pure** except the log file write. No game-state mutation, no extra
  player actions. Must not perturb the deterministic per-seed trajectory.
- Off unless `CRAWL_AP_RUNLOG=<path>` is set.

## Output
- Env var **`CRAWL_AP_RUNLOG=<path>`**. Unset → feature off (no file, no tee, zero cost).
- Line format `<num_turns> [<SYSTEM>] <text>\n`. Turn = `you.num_turns` at emit time.
- One append-mode `FILE*` (lazy-opened, like `_telem_file()`), flushed periodically
  (every ~16 lines) plus on the death record so nothing important is lost.

## Helper
`static void _runlog(const char *sys, PRINTF_FMT, ...)` — formats the message, prefixes
`<num_turns> [sys] `, writes the line. A `_runlog_file()` (mirrors `_telem_file()`) returns
the lazily-opened handle or `nullptr` (feature off). Every emit site early-returns when off.

## Systems

### GAME — engine message stream (faithful)
A long-lived `struct ap_runlog_tee : msg::tee` whose `append_line(const string &s,
msg_channel_type ch)` emits `_runlog("GAME", "(%s) %s", <channel-name>, s)`. The engine
already broadcasts every `mpr()` to all registered tees (`current_message_tees` in
message.cc), so subclassing `tee` captures exactly what a human sees — combat hits/misses,
pickups, `You feel…`, status changes — with the correct live `num_turns`, including during
multi-turn autoexplore/travel.

- Instantiated once, lazily, the first time `_runlog_file()` opens successfully; never
  destroyed (static pointer). Registration happens in the base `tee()` ctor.
- Channel name from a small `switch (ch)` over the common `MSGCH_*` values
  (combat / sound / talk / god / duration / plain / …), default the numeric id.
- No filtering in v1 (capture everything); noisy channels can be dropped later if needed.

### DAMAGE — measured, from state diff (ground truth)
Computed in `_runlog_tick()` (per autopilot decision; combat is turn-by-turn so a decision
boundary == a turn during any fight, which is the only time damage occurs — autoexplore
halts on monster sighting):
- **Dealt:** keep `static map<int /*mid*/, pair<int /*hp*/, string /*name*/>>`. Each tick,
  for every hostile in view, if its tracked hp dropped, emit
  `dealt <Δ> to <name> (<old>-><new>)`. Update the map; entries for monsters no longer
  present are reconciled by ENEMY (below).
- **Taken:** `static int s_runlog_last_hp`. If `you.hp < last`, emit
  `took <Δ> (hp <old>-><new>)`. (HP regen/heal raises it — not logged as damage.)
- Combined onto one line when both occur in a tick.

### ENEMY — roster diff
In the same tick, diff the set of visible hostiles (by `mid`) against last tick:
- New mid → `+<name> @<dist> thr<0..3>` (reuse `mons_threat_level`, `grid_distance`).
- Vanished mid that the engine reports dead → `-<name> died`; otherwise `-<name> left`.
  (Distinguish via `monster::alive()` / a death message is not reliably attributable, so
  v1 uses: if the monster object is gone from `env` → `left/died` lumped as `gone`; a
  precise died/fled split is out of scope.)
- Multiple same-named appearances collapsed as `+N <name>`.

### DECISION — policy + why + model
After `_decide()` returns, emit from the already-captured `g_ap_last`:
`<policy> -> <cmd-name> | why="<why>"` and, when a hostile is in view, append the
fight-model snapshot `model:odpr=<x> incoming=<y>` (from `_eval_fight` on the nearest
hostile). This lets the reader compare the model's prediction against the next turn's
measured DAMAGE — the primary tool for finding fight-model bugs.

### EQUIP — gear actions
One `_runlog("EQUIP", …)` at each acting site in `_policy_equip_gear` / `_ap_take_item`:
`wield <item>` / `wear <item>` / `put on <item>` / `take off <item>` / `drop <item>` /
`materialize <item> from <place>`, each with the projected gain that motivated it
(`proj gain +<Δ>`), so a wrong equip is visible alongside its score.

### SKILL — training changes
One `_runlog("SKILL", …)` at the skills-domain act site:
`train 100% <skill> (was <prev>)` whenever the autopilot flips the single training target.

## Wiring
- `_runlog_tick()` is called from the existing per-decision path (same place
  `_telemetry_tick` is invoked) so it runs once per autopilot decision and shares the
  turn cadence. It does DAMAGE + ENEMY diffing and the DECISION emit.
- The GAME tee is independent (fires on every message). EQUIP/SKILL are inline at their
  action sites.
- All state is file-static in `autopilot.cc` (`s_runlog_last_hp`, the mid→hp map, the
  tee pointer, the last-roster set). No header changes.

## Producing the seed-1 log + analysis
1. `cd crawl-ref/source && make -j"$(nproc)"`.
2. Run seed 1 headless under full autopilot with the run-log on and a turn cap:
   ```
   CRAWL_AP_RUNLOG=../../util/ap_tests/.debug/run.log \
   CRAWL_AUTOPILOT_FAST=1 CRAWL_AP_MAX_TURNS=<cap> \
   ./crawl -autopilot -name s1 -species Mi -background Fi \
     -extra-opt-first "weapon=war axe" -seed 1
   ```
3. Read `run.log` and analyze for autopilot problems: fight-model mispredictions
   (DECISION model vs next-turn DAMAGE), bad combat target / equip / skill picks,
   stucks / wasted turns, unused escape resources before damage spikes.

## Death-time debugging dump (for the equip/drop audit)
The user's primary review target is the **EQUIP/SKILL/drop** system: was the bot properly
geared when it died? So on death, append a rich `RUNLOG` block to `run.log`:
- `DEATH` line: cause, turn, place, XL, HP/AC/EV/SH, str/int/dex.
- `INVENTORY` lines — **every carried item by true identity** (`item.name(DESC_INVENTORY,
  false, true)`), grouped: worn/wielded marked `[equipped]`, rest as pack. This shows what
  the bot was holding vs. wearing at death.
- `WORN` line — the full equipped set across every slot (weapon + each armour slot +
  rings/amulet), so a missing/empty slot (e.g. naked body armour while a plate sat in the
  pack) is obvious.
- `TABLES` block — the full unified benefit-projection dump (the same text
  `_render_domain` produces for every domain: Skills + 6 armour slots + Weapon +
  Ring/Amulet), force-recomputed at death so each domain's winner row (`would wear/wield/
  train`) reflects the death state. This is exactly what `autopilot_dump_state` writes to
  `latest.txt`; reuse that renderer.

Driven from `autopilot_record_death()` (already called from `end.cc`). Guarded by the same
`CRAWL_AP_RUNLOG` toggle. Read-only (force-recompute is already RNG-pure).

## Out of scope (v1)
- Precise died-vs-fled attribution for ENEMY.
- Exact per-source damage attribution for player DAMAGE (only net HP delta).
- Any engine/main.cc hook for sub-turn fidelity during multi-turn engine actions.
- Log rotation / size cap (run is turn-capped; file is fine for one run).
