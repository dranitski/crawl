# Crawl auto-player — project notes

> **Keep this file current.** Whenever something critical changes — a new build
> step or dependency, a changed run/test command, a new autopilot policy or
> tuning knob, a new perf finding, or a new working agreement with the user —
> update the relevant section here in the same change. This file is the first
> thing a new session reads; stale info here wastes the next session's time.

## Goal
Native **C** auto-player for DCSS (no Lua, no external controller). Launch a game
with seed/species/background and it plays itself in the terminal with normal
rendering. Target: a **Minotaur Fighter (war axe)** that reaches **Lair:1**.
Enrich over iterations: pickup, gear, shopping, ability use, fighting tactics.

Branch: `auto-player` (from tag `0.34.1`).
Design doc: `docs/superpowers/specs/2026-06-02-c-auto-player-design.md`.

## Build
- One-time deps: `sudo apt install flex` (only missing tool); ncurses/sqlite/zlib/
  bison/pyyaml already present. Bundled Lua via:
  `git submodule update --init crawl-ref/source/contrib/lua`.
- Build (console): `cd crawl-ref/source && make -j"$(nproc)"`.
- First-ever launch builds the sqlite game DBs (slow ~7s). Pre-build once:
  `./crawl --builddb` (writes `saves/db` + `saves/des`).
- **Incremental builds are ~2.4s** because the autopilot logic lives entirely in
  `autopilot.cc`. KEEP IT THAT WAY: do NOT move autopilot config/state into
  widely-included headers (`state.h`, `options.h`, `command-type.h`) or add new
  `command_type` values — that triggers a near-full rebuild. Editing `main.cc`,
  `initfile.cc`, or `player-stats.cc` costs ~30–70s each (big TUs); only touch
  them for the stable hooks, not for tuning.

## Run (real play, with rendering)
```
./crawl -name foo -species Mi -background Fi -extra-opt-first "weapon=war axe" \
        -autoplay -seed 1
```
- `-autoplay` starts under autopilot. **Ctrl-A** toggles autopilot on/off so the
  user can take over or watch.
- Weapon names must match the background's menu options. MiFi axe = **`war axe`**
  (NOT "hand axe"). A wrong name silently falls back to the weapon menu and hangs.
- Pacing: env `CRAWL_AUTOPILOT_DELAY` = ms between actions (default 50; 0 = max
  speed). Also sets the engine's travel/explore step delay.

## Test & benchmark (fast iteration)
- `util/autoplay-test.py [seed] [timeout_s]` — one run at full speed; prints depth
  + turns/s. A full short game runs in **~3–6s**.
- `util/autoplay-bench.py [n_seeds] [timeout_s]` — runs seeds 1..N in parallel;
  prints per-seed depth and a summary (median rank, count reaching D:7+, count
  reaching Lair, best). Use this to judge whether a change helps in aggregate —
  per-seed results are noisy because each policy change shifts the RNG trajectory.
- Both use headless fast mode + the prebuilt DB and feed **no** keystrokes; the
  autopilot drives purely via APIs.
- Progress/debug log: env `CRAWL_AUTOPILOT_LOG=/path`. Logs place changes, a
  throttled decision trace (`cmd=<command_type int>`), and profiling counters.

## Performance (profiled with perf — needs `sudo sysctl kernel.perf_event_paranoid=1`)
The autopilot's own logic is only ~9% of CPU (pathfinding ~3%). Two big wins:
1. **Startup DB rebuild was the killer.** A fresh `-dir` makes crawl rebuild its
   whole sqlite DB by parsing every `.des` through Lua: **~7s** (`dgn_load_des_file`
   ≈ 67% of a short run). The DB lives at `<dir>/saves/db` + `<dir>/saves/des`.
   Reusing a prebuilt copy → **~0.3s startup**. The harnesses symlink the repo's
   `saves/db` + `saves/des` into each run dir. A real user's DB persists, so only
   their first-ever launch pays this.
2. **Headless fast mode.** Env `CRAWL_AUTOPILOT_FAST=1` makes `-autoplay` call
   `enter_headless_mode()` at startup (no rendering, no terminal needed) — for
   speed/testing only; normal play renders as usual. Rendering is NOT the real
   bottleneck; the earlier "render is slow" was pty backpressure in the harness.
- After those, gameplay is ~500 turns/s, spread across engine travel-pathfinding
  (~11%), LOS (~9%), view/feature lookup (~10%) — no single hog. Going faster
  would mean editing engine internals (out of scope: autoplayer logic only).
- Profile: `perf record -F1999 -o /tmp/c.perf -- env CRAWL_AUTOPILOT_FAST=1 ./crawl … -autoplay`
  then `perf report -i /tmp/c.perf --stdio` (and `-g graph,…,caller` for callers).

## Architecture
`autopilot.cc` / `autopilot.h` is a self-contained brain. `autopilot_next_command()`
runs a fixed **priority of policies**; each returns a `command_type`, or
`CMD_NO_CMD` to pass to the next policy, or `CMD_NEXT_CMD` if it performed a
direct API action (e.g. quaff/equip). Current order:
1. **survival** — quaff a known heal/curing potion when HP < 40%.
2. **retreat** — when HP < 30% with a reachable hostile, flee to and take stairs
   (prefer down) instead of trading blows. *(Marginal so far; see Status.)*
3. **combat** — single-step toward / attack the nearest **reachable** hostile
   (via `travel_pathfind`). Unreachable monsters are ignored so they can't block
   explore/descent.
4. **gear** — when safe, equip armour into empty light aux slots (cloak/gloves/
   boots/offhand). Body-armour swaps are intentionally skipped (encumbrance).
   Armour is added to autopickup (`Options.autopickups`) so it reaches the pack.
5. **rest** — when no hostile is in view and HP < max, `CMD_REST` to heal.
6. **explore** — pathfinder frontier search (`travel_pathfind` floodfill), single-
   step or autotravel toward nearest unexplored; autopickup fires on each step.
   Frontier empty ⇒ level explored ⇒ fall through to descend. (We do NOT use
   `CMD_EXPLORE`/autoexplore: it refuses/prompts when monsters are in view.)
7. **descend** — head to the Lair entrance if known, else nearest down stair;
   `CMD_GO_DOWNSTAIRS` on one. Autotravel when safe, single-step when travel
   refuses (monster in view). Goal stop: disengages when the branch becomes Lair.

Hooks (stable, keep minimal):
- `main.cc` `_get_next_cmd()` calls the autopilot when active and idle; Ctrl-A
  handled in `_keycode_to_command`.
- `initfile.cc` adds the `-autoplay` flag (`CLO_AUTOPLAY`, appended **last** in the
  enum + `cmd_ops` to preserve the hard-coded `o==2/3` race/class indices) and the
  `CRAWL_AUTOPILOT_FAST` headless trigger.
- `player-stats.cc` `attribute_increase()` auto-picks Strength under autopilot
  (the level-up S/I/D prompt would otherwise block).
- `Makefile.obj` lists `autopilot.o`.

**Principles:** no game-code hacking — only read published state (`you.*`, `env.*`)
and issue ordinary commands / call player-action APIs (`drink`, `start_travel`,
`try_equip_item`, `modify_stat`). No keystroke injection anywhere. The autopilot
sets a few runtime settings for unattended play: `crawl_state.show_more_prompt=false`
(no `--more--` stalls), travel/explore/rest delays, and gear autopickup.
**Forced modal prompts** (like stat gain) are resolved via API at their call site,
gated by `autopilot_active()` — add the same minimal treatment if new ones appear.

## Status / next
- **Working & fast:** boots MiFi war axe, explores, fights, rests, equips aux
  armour, descends. Full short game ~3–6s (~500 turns/s). No keystroke injection.
- **Current depth:** benchmark (20 seeds) ≈ median **D:4**, best ~**D:7**; **does
  not yet reach Lair:1**. Dies mid-dungeon (D:3–D:6), often underleveled (e.g. XL4
  at D:4), to uniques (Sigmund, Menkaure) and basic monsters / poison.
- **Open problem = survival/tactics.** Tried rest (helps some seeds), retreat (at
  30% — too late vs burst, marginal), and aux-gear (neutral). None broke past the
  ~D:4 wall in aggregate; RNG variance is high. Promising next directions:
  fight only at high HP and disengage *earlier* (≥50%) to a corridor/upstairs;
  avoid OOD uniques; quaff/identify consumables; level up more before diving;
  smarter target selection (kill casters/ranged first, don't get surrounded).
- Use `util/autoplay-bench.py` to validate any change in aggregate before keeping.
