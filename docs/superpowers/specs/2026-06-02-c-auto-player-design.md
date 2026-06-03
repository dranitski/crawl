# Native C Auto-Player — Design (Iteration 1)

**Branch:** `auto-player` (from tag `0.34.1`)
**Date:** 2026-06-02

## Goal

Let a user launch a normally-rendered DCSS game that plays itself in the
terminal:

```
crawl -seed 12345 -species Mi -background Be -autopilot
```

The game boots straight into a self-playing character. Iteration-1 behavior:

1. Fight hostile monsters in view.
2. Autoexplore the current level.
3. Descend when the level is explored.
4. Repeat until the character dies (natural game over).

Rendering, message log, and turn processing must behave exactly as in a
normal manual game. The decision logic lives in **C** — not in a Lua script
or external controller (this supersedes the older Lua-bridge + Python
approach in `[[project_dcss_agent]]`).

### Scope (locked decisions)

- **Activation:** `-autopilot` CLI flag boots into autopilot; a toggle key
  (Ctrl-A) pauses/resumes so the user can watch, take over, or hand back.
- **Stop condition:** death only. No HP-based retreat, no target-depth stop.
- **Pacing:** configurable per-action delay, default ~150 ms, settable to 0
  for max speed (option `autopilot_delay`).
- **Descent trigger:** descend as soon as autoexplore reports the level
  explored — uncleared-but-unreachable monsters are ignored.
- **Character:** validated with Minotaur Berserker (melee) only in iter 1.

### Explicit non-goals (iter 1)

- No spell/ability/item use, no shopping, no altar/god handling.
- No retreat, healing, or danger assessment.
- No branch selection — main Dungeon descent only.
- No win condition handling beyond "keep playing until dead."

## Architecture

### Integration point

Single hook in `_get_next_cmd()` (`main.cc:2745`). Today it blocks on
`_get_next_keycode()`. New flow:

```
static command_type _get_next_cmd()
{
    if (crawl_state.autopilot && !you.running)
    {
        if (autopilot_poll_toggle())     // non-blocking key check
            return CMD_NO_CMD;           // user toggled → fall back to manual next loop
        delay(Options.autopilot_delay);  // watchable pacing (skip if 0)
        return autopilot_next_command();
    }
    // ... existing keyboard path unchanged ...
}
```

Because the function returns an ordinary `command_type` into the existing
`process_command()` → `world_reacts()` pipeline, **all rendering and turn
handling are reused unchanged**. Multi-turn actions (autoexplore, travel)
drive themselves through the existing `you.running` machinery; autopilot only
re-decides when the engine is idle (`!you.running`). When a monster appears
mid-explore, the existing `explore_stop` logic halts travel, control returns
to the input loop, and the FSM picks the fight branch on the next call.

### Decision FSM — `autopilot_next_command()`

New unit `autopilot.cc` / `autopilot.h`. Pure C; no Lua. Evaluated only when
idle:

1. **Fight.** Nearest hostile monster in LOS (via `monster_near_iterator`,
   filtering by `mons_attitude`/visibility).
   - Adjacent → return the directional move command toward it (movement into
     a hostile resolves as a melee attack in the normal command path).
   - Not adjacent → return a step command toward it along the shortest known
     path (reuse existing pathing helpers from `travel.cc`).
   - Deliberately **not** `CMD_AUTOFIGHT`, which routes to the bundled Lua
     `hit_closest` (`main.cc:1921`). Re-implemented in C to honor the no-Lua
     constraint; sufficient for a melee MtBe.
2. **Explore.** No hostile in LOS and level not fully explored →
   `CMD_EXPLORE`.
3. **Descend.** Autoexplore reports done (detected via the travel/explore
   "nothing left to explore" state) → locate nearest known down stair
   (`DNGN_STONE_STAIRS_DOWN_*` / `DNGN_ESCAPE_HATCH_DOWN`), `start_travel()`
   there; once standing on a down stair → `CMD_GO_DOWNSTAIRS`.
4. Loop.

If none apply (e.g. transient state), return `CMD_SAFE_WAIT` to advance one
turn without stalling.

### State & options

- `state.h`: add `bool autopilot = false;` to `game_state`.
- `state.h`: reuse `show_more_prompt`; autopilot sets it false so
  `--more--` prompts never stall playback.
- `options.h` / `game-options.cc`: add `int autopilot_delay` (ms, default
  150), parsed as a normal init-file/`-extra-opt` option.

### CLI flag

`parse_args()` (`main.cc`, near the `-seed`/`-species`/`-background` block,
~`main.cc:522`): add `-autopilot` that sets `crawl_state.autopilot = true`.
Combined with the existing `-species`/`-background`/`-seed`, it boots a fully
specified character without the new-game menu. Add a help line in the usage
text (`main.cc:543` area).

### Toggle key

Ctrl-A polled non-blocking each autopilot step (`autopilot_poll_toggle()`).
Ctrl-A's only current use is inside text-entry line editing (`cio.cc:1036`),
not a game command, so it is free as a global toggle. Pressing it flips
`crawl_state.autopilot`; when turned off, the next `_get_next_cmd()` takes the
normal keyboard path, returning full control to the user. Pressing it again
re-enables autopilot. (Exact non-blocking read API to be confirmed against
`cio`/`macro` during implementation; fall back to a bound
`CMD_TOGGLE_AUTOPILOT` if a clean non-blocking read is unavailable.)

## Files touched

| File | Change |
|------|--------|
| `autopilot.cc` (new) | FSM, target selection, stair-finding, toggle poll |
| `autopilot.h` (new) | `autopilot_next_command()`, `autopilot_poll_toggle()` |
| `main.cc` | hook in `_get_next_cmd()`, `-autopilot` flag, usage text |
| `state.h` | `bool autopilot` on `game_state` |
| `options.h`, `game-options.cc` | `autopilot_delay` option |
| `Makefile` / build list | register `autopilot.cc` |

## Testing & verification

Deep unit testing of the FSM is impractical (it reads pervasive game
globals), so iteration 1 is verified by a **scripted live run**:

- Launch `crawl -seed <fixed> -species Mi -background Be -autopilot` with a
  short per-action delay.
- Confirm via console output / message log that the character: explores D:1,
  engages and kills monsters, and descends to D:2 (and continues) without
  manual input and without stalling on prompts.
- Confirm Ctrl-A pauses and resumes autopilot mid-run.

A fixed seed makes the run reproducible for regression checks.

## Risks / open items for implementation

- **Explore-done detection:** must read the correct travel/explore completion
  signal rather than guessing from lack of movement (avoid false "done").
- **Stuck states:** if neither fight/explore/descend makes progress (e.g. no
  reachable down stair), autopilot must not spin — `CMD_SAFE_WAIT` fallback
  plus a safety guard, with the user able to take over via Ctrl-A.
- **Prompt handling:** disabling `--more--` covers most stalls; any blocking
  yes/no prompt reached during iter-1 behavior should be enumerated and
  handled (or shown to the user, who can toggle to manual).
