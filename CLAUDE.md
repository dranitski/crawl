# Crawl auto-player — project notes

## Goal
Native **C** auto-player for DCSS (no Lua, no external controller). Launch a game
with seed/species/background and it plays itself in the terminal with normal
rendering. Target: a **Minotaur Fighter (war axe)** that reaches **Lair:1**.
Enrich over iterations: pickup, gear, shopping, ability use, fighting tactics.

Branch: `auto-player` (from tag `0.34.1`).
Design doc: `docs/superpowers/specs/2026-06-02-c-auto-player-design.md`.

## Build
- One-time deps: `sudo apt install flex` (only missing tool). ncurses/sqlite/zlib/
  bison/pyyaml already present. Bundled Lua via:
  `git submodule update --init crawl-ref/source/contrib/lua`.
- Build (console): `cd crawl-ref/source && make -j"$(nproc)"`.
- First-ever launch builds the sqlite game DBs (slow). Pre-build once:
  `./crawl --builddb`.
- **Incremental builds are ~2.4s** because the autopilot logic lives entirely in
  `autopilot.cc`. KEEP IT THAT WAY: do NOT move autopilot config/state into
  widely-included headers (`state.h`, `options.h`, `command-type.h`) or add new
  `command_type` values — that triggers a near-full rebuild. Editing `main.cc`/
  `initfile.cc` costs ~70s (one big TU each); avoid unless changing the hooks.

## Run (real play, with rendering)
```
./crawl -name foo -species Mi -background Fi -extra-opt-first "weapon=war axe" \
        -autoplay -seed 1
```
- `-autoplay` starts under autopilot. **Ctrl-A** toggles autopilot on/off so the
  user can take over or watch.
- Weapon names must match the background's menu options. MiFi axe = **`war axe`**
  (NOT "hand axe"). Wrong names silently fall back to the weapon menu and hang.
- Pacing: env `CRAWL_AUTOPILOT_DELAY` = ms between actions (default 50; set 0 for
  max speed). Also sets engine travel/explore step delay.

## Test (fast iteration)
- `util/autoplay-test.py [seed] [timeout_s]` — runs the autopilot at full speed
  and prints depth reached + turns/s. A full short game runs in **~3–6s**.
  The autopilot drives via APIs only; the harness feeds **no** keystrokes.
- Progress log: env `CRAWL_AUTOPILOT_LOG=/path`. Logs place changes plus a
  throttled decision trace and profiling counters (decide_cpu/path_cpu).

## Performance (profiled with perf — paranoid must be ≤1)
Two big wins; the autopilot's own logic is only ~9% of CPU (pathfinding ~3%).
1. **Startup DB rebuild was the killer.** With a fresh `-dir`, crawl rebuilds
   its whole sqlite DB by parsing every `.des` through Lua: **~7s**, which was
   `dgn_load_des_file` ≈ 67% of a short run. The DB lives at `<dir>/saves/db`
   and `<dir>/saves/des`. Reusing a prebuilt copy → **~0.3s startup**. The test
   harness symlinks the repo's `saves/db` + `saves/des` into each run dir. A
   real user's DB persists, so only their first-ever launch pays this.
2. **Headless fast mode.** Env `CRAWL_AUTOPILOT_FAST=1` makes `-autoplay` enter
   `enter_headless_mode()` at startup (no rendering, no terminal needed) — for
   speed/testing. Normal play omits it and renders as usual. Rendering is NOT
   the real bottleneck; earlier "render is slow" was pty backpressure in the
   test harness, not real terminal cost.
- After those, gameplay is ~500 turns/s, spread across engine travel-pathfinding
  (~11%), LOS/vision (~9%), view/feature lookup (~10%) — no single hog. Further
  speedups would mean changing engine internals (out of scope: autoplayer only).
- To profile: `perf record -F1999 -o /tmp/c.perf -- <crawl ... -autoplay>` then
  `perf report -i /tmp/c.perf --stdio`. Needs `sudo sysctl kernel.perf_event_paranoid=1`.

## Architecture
- `autopilot.cc` / `autopilot.h`: self-contained brain. `autopilot_next_command()`
  runs a priority of policies, each returning a `command_type` (or `CMD_NO_CMD`
  to pass, `CMD_NEXT_CMD` if it performed a direct API action):
  1. **survival** — quaff a known heal/curing potion when HP < 40%.
  2. **combat** — single-step toward / attack nearest **reachable** hostile
     (via `travel_pathfind`; unreachable monsters are ignored so they can't
     block explore/descent).
  3. **explore** — `CMD_EXPLORE` (autoexplore; also does pickup + map reveal).
     "Explored" is inferred when an explore command makes no turn progress.
  4. **descend** — head to the Lair entrance if known, else nearest down stair;
     `CMD_GO_DOWNSTAIRS` when standing on one. Uses engine autotravel when safe,
     single-steps when travel refuses (e.g. monster in view).
  Goal stop: disengages when the branch becomes Lair.
- Hooks (stable, keep minimal): `main.cc` `_get_next_cmd()` calls the autopilot
  when active and idle; Ctrl-A handled in `_keycode_to_command`. `initfile.cc`
  adds the `-autoplay` CLI flag (`CLO_AUTOPLAY`, appended last in the enum +
  `cmd_ops` to preserve `o==2/3` race/class indices). `Makefile.obj` lists
  `autopilot.o`.
- Principle: **no game-code hacking** — only read published state (`you.*`,
  `env.*`) and issue ordinary commands / call player-action APIs (`drink`,
  `start_travel`, `try_equip_item`). The autopilot adjusts a couple of runtime
  settings for unattended play: `crawl_state.show_more_prompt=false` (no --more--
  stalls) and travel/explore delays.

## Status / next
- Working: boots MiFi war axe, explores, fights, descends D:1→D:2→… No keystroke
  injection anywhere.
- TODO (planned enrichment): equip better weapon/armour (`try_equip_item`),
  smarter survival (retreat, more consumables), shopping, ability/evocable use,
  fighting tactics, and confirming a full Lair:1 reach. Speed-ups if needed.
