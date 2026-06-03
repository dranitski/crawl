# Crawl auto-player — project notes

> **Keep this file current.** Whenever something critical changes — a new build
> step or dependency, a changed run/test command, a new autopilot policy or
> tuning knob, a new perf finding, or a new working agreement with the user —
> update the relevant section here in the same change. This file is the first
> thing a new session reads; stale info here wastes the next session's time.

## Goal
Native **C** auto-player for DCSS (no Lua, no external controller). Launch a game
with seed/species/background and it plays itself in the terminal with normal
rendering. **Current target: take ONE promising seed — `seed 30`, a Minotaur Fighter
with a war axe — and get it to its FIRST RUNE.** A first rune means reaching the
bottom of a Lair sub-branch (Swamp/Snake/Shoals/Spider) and picking up its rune —
e.g. Swamp:4. This demands real survival, gear, tactics, leveling and branch
navigation, not just reaching the Lair.

> ## ⚠️ THE ONLY GOAL: GET **SEED 30** TO THE RUNES. ⚠️
> **Nothing else matters.** We do **NOT** care about seeds 1–5 (or any other seed) —
> do **NOT** keep them "byte-identical," do **NOT** use them as a regression check, do
> **NOT** optimize for them. There is exactly one success metric: **seed 30 picks up a
> rune** (then more runes). Every change is judged solely by whether it moves seed 30
> closer to a rune. Logic must work **EVERYWHERE** (all branches/levels) — gear,
> weapons, shopping, jewellery, scoring, survival are general gameplay; do **NOT** add
> branch/Lair guards just to avoid forking a "lucky" path. The only legitimate
> branch checks are genuine gameplay (e.g. rune-rush belongs in a rune sub-branch;
> seek-lair/Temple are Dungeon navigation). Forks are FINE — build a genuinely STRONG
> seed-30 character and tune from whatever path results.

**Working agreement (2026-06-03):** build a STRATEGY LAYER — a growing library of
SPECIFIC, composable per-situation matchers/modes (per monster, HP/ability state,
dungeon place) on top of the general policies (explore/shop/descend/retreat/rest).
Focus on **seed 30 only**; do **not** re-roll/cherry-pick seeds. Commit often. Keep
this file current. No dirty tricks/hacks — only read published state and issue
ordinary commands / player-action APIs; no keystroke injection; no wands for the
fighter; eliminate all stucks. Invent new logic freely. Logic changes fork the
deterministic seed's RNG path — that's EXPECTED and FINE; tune for the situations hit;
for clean A/B of one change from a fixed state use the `CRAWL_AP_SAVE_AT` checkpoint.

Branch: `auto-player` (from tag `0.34.1`).

## Build
- One-time deps: `sudo apt install flex` (only missing tool); ncurses/sqlite/zlib/
  bison/pyyaml already present. Bundled Lua via:
  `git submodule update --init crawl-ref/source/contrib/lua`.
- Build (console): `cd crawl-ref/source && make -j"$(nproc)"`.
- First-ever launch builds the sqlite game DBs (slow ~7s). Pre-build once:
  `./crawl --builddb` (writes `saves/db` + `saves/des`).
- **Incremental builds are FAST (~4s wall, measured) for an `autopilot.cc`-only edit**
  (compile autopilot.o + build.h/version.o + link). KEEP IT THAT WAY: do NOT move
  autopilot config/state into widely-included headers (`state.h`, `options.h`,
  `command-type.h`) or add new `command_type` values — that triggers a near-full
  rebuild. Editing `main.cc`, `initfile.cc`, `player-stats.cc`, or `autopilot.h`
  costs ~19s (measured, big/widely-included TUs); only touch them for the stable
  hooks, not for tuning.
- **Iteration speed (measured, headless fast mode):** a full run from turn 0 to death
  is **~14s wall** (seed 30 currently dies at Swamp:1, ~turn 7100). So the
  edit→build→run loop is ≈ 4s + 14s ≈ **under 20s**; deeper runs scale up (~500
  game-turns/s).

## Run (real play, with rendering)
```
./crawl -name foo -species Mi -background Fi -extra-opt-first "weapon=war axe" \
        -autopilot -seed 30
```
- `-autopilot` starts under autopilot. **Ctrl-A** toggles autopilot on/off so the
  user can take over or watch.
- Weapon names must match the background's menu options. MiFi axe = **`war axe`**
  (NOT "hand axe"). A wrong name silently falls back to the weapon menu and hangs.
- Pacing: env `CRAWL_AUTOPILOT_DELAY` = ms between actions (default 50; 0 = max
  speed). Also sets the engine's travel/explore step delay.

## Test, telemetry & analysis tooling
- **We iterate on `seed 30` only.** `/tmp/seed30.py <seed> <timeout_s> <tail_n>` —
  one run, prints the last N per-turn rows (place/xl/hp/dpr/policy/monsters) + the
  death/trapped record. The day-to-day instrument for "what killed it and why".
- **`util/autopilot-runes.py [timeout_s] [seeds_csv]`** — multi-seed harness; pass
  `30` as the seeds_csv to run only seed 30. Reports per seed: deepest place
  (branch-aware), max XL, runes held, outcome (RUNE!/died/trapped/alive), killer.
- **Checkpoint "time machine" (clean A/B from a fixed state):** `CRAWL_AP_SAVE_AT=<place>`
  saves+exits on first arrival; relaunch `-name s30 -dir <ckpt>` (NO -seed) resumes the
  autopilot from there. `/tmp/mkckpt.sh` builds a Swamp:1 checkpoint at /tmp/ckpt-s30;
  `/tmp/reload.sh` reloads it + traces. The only reliable way to compare ONE logic change
  without the deterministic seed's RNG fork. **Keep telemetry ON in every run for it to
  match** (see below).
- `util/autopilot-analyze.py [n] [timeout] [workers]` — death forensics over seeds
  1..n: classifies deaths into tags (burst/attrition/surrounded/underleveled/
  wasted-resources/poison), depth/killer/XL-vs-depth, non-died breakdown.
  `AP_DUMP=<path>` writes per-seed JSON. Use for population-level diagnosis.
- `util/autopilot-test.py [seed] [timeout_s]` — one run; depth + turns/s.
- `util/autopilot-bench.py [n] [timeout]` — legacy depth-only benchmark.
- **Structured telemetry (the key instrument): `CRAWL_AUTOPILOT_TELEMETRY=<path>`**
  → JSONL, one object per line. **CAVEAT (verified): telemetry emission is NOT RNG-pure —
  toggling it on/off FORKS the run** (same seed reached the Swamp with telemetry on, died
  D:7 xl5 with it off). Keep it ON consistently for reproducible runs / checkpoint A/B.
  - `{"k":"t",...}` per-turn snapshot: turn, place, branch, lvl, xl, runes, hp/mhp,
    mp, ac/ev/sh, str/int/dex, poison, status flags, danger survey (nh/adj/near/
    threat/mons list), the policy that fired + command int, escape-resource counts.
  - `{"k":"death",...}` authoritative death record (cause via scorefile_entry,
    final stats, HP window for burst-vs-attrition, monsters-in-view, resources).
  - `{"k":"trapped",...}` watchdog give-up (reason, place, zot_turns).
  - Parse the structured data — NOT the noisy morgue file.
- Harnesses use headless fast mode + the prebuilt DB and feed **no** keystrokes;
  the autopilot drives purely via APIs. `CRAWL_AUTOPILOT_LOG=/path` = lighter
  place-change + decision-trace log (legacy).

## Winning-morgue reference (how strong players actually play)
- **Tool: `tools/morgues/fetch-morgues.py`** — downloads DCSS 0.34 tournament winning
  morgues (stdlib only). The curated URL list `tools/morgues/0-34-winning-morgues.txt`
  (one per Mi background) and any fetched `morgue-*.txt` are **gitignored — do NOT commit
  them**. Fetch one directly with `curl <url> -o /tmp/x.txt`; to discover more:
  `python3 tools/morgues/fetch-morgues.py --runes 3 -o /tmp/morgues`.
- **Read the morgue NOTES timeline** (`grep -E "^ *[0-9]+ \| "`) for milestone XL/turn:
  when they entered the Lair, found sub-branch entrances, and **got each rune**.
- **KEY LESSON from the MiFi 15-rune winner (Mneme):** first rune at **XL16** (Shoals:4).
  They found sub-branch entrances at XL13 but did **NOT** dive — they cleared the FULL
  Lair + portal vaults (Sewer/Ossuary/Gauntlet/Necropolis) + deeper Dungeon to ~XL15-16
  FIRST, then dove. **Our bot dives the Swamp at XL11 — ~5 XL too early.** So: level up
  (full Lair + portals) before any sub-branch dive; do portal vaults for XP/gear.

## Performance (profiled with perf — needs `sudo sysctl kernel.perf_event_paranoid=1`)
The autopilot's own logic is only ~9% of CPU (pathfinding ~3%). Two big wins:
1. **Startup DB rebuild was the killer.** A fresh `-dir` makes crawl rebuild its
   whole sqlite DB by parsing every `.des` through Lua: **~7s** (`dgn_load_des_file`
   ≈ 67% of a short run). The DB lives at `<dir>/saves/db` + `<dir>/saves/des`.
   Reusing a prebuilt copy → **~0.3s startup**. The harnesses symlink the repo's
   `saves/db` + `saves/des` into each run dir. A real user's DB persists, so only
   their first-ever launch pays this.
2. **Headless fast mode.** Env `CRAWL_AUTOPILOT_FAST=1` makes `-autopilot` call
   `enter_headless_mode()` at startup (no rendering, no terminal needed) — for
   speed/testing only; normal play renders as usual. Rendering is NOT the real
   bottleneck; the earlier "render is slow" was pty backpressure in the harness.
3. **Skip per-step view draw + faster save compression (2026-06-03, ~22% faster run).**
   In headless fast mode the autopilot sets travel/explore/rest delays to **-1** so the
   run loop's `run_dont_draw` SKIPS `viewwindow` during autotravel/rest (most turns) --
   re-profiling confirms NO view/show/render functions remain in the hot path, so
   "rendering clutters CPU in fast mode" is fixed. `package.cc` save/level compression
   is `Z_BEST_SPEED` (1) not default (6). A full 0->Swamp:1 run: **~13.7s -> ~10.7s**,
   behaviour-IDENTICAL. **Normal watchable play is untouched** (delay>=0 → renders); run
   it with rendering + a step delay via `CRAWL_AUTOPILOT_DELAY=<ms>` and NO
   `CRAWL_AUTOPILOT_FAST`.
- After all that, the run is engine-bound and SPREAD (post-no-draw profile): travel
  pathfinding `path_flood`+`is_travelsafe` ~9%, LOS `cell_see_cell`/vision ~7%,
  pathfinding's per-cell map/trap checks ~6%. No single hog → a true 2x needs engine
  internals (out of scope). **Build:** already `-O2` + auto-selected `-fuse-ld=gold`;
  the link (~2.4s) halves with **mold** and the Makefile now prefers it — `apt install
  mold`. Optional: a faster malloc for the allocation-heavy engine — `apt install
  libtcmalloc-minimal4` then run with `LD_PRELOAD=/usr/lib/x86_64-linux-gnu/libtcmalloc_minimal.so.4`.
  `ccache` helps full rebuilds but NOT the autopilot.cc-edit loop (that file changes).
- Profile: `perf record -F1999 -o /tmp/c.perf -- env CRAWL_AUTOPILOT_FAST=1 ./crawl … -autopilot`
  then `perf report -i /tmp/c.perf --stdio --no-children` (self-time) / `-g caller`.

## Architecture
`autopilot.cc` / `autopilot.h` is a self-contained brain. `autopilot_next_command()`
runs a fixed **priority of policies**; each returns a `command_type`, `CMD_NO_CMD`
to pass to the next, or `CMD_NEXT_CMD` if it performed a direct API action. Order:
1. **survival** — cure lethal poison (poison_survival ≤ mhp/3) → known heal/curing
   (<40%) → Trog's Hand regen → known teleport (<30%) → last-ditch quaff-ID a potion.
2. **unstick (watchdog)** — only when stuck/doomed (below): reroute off-level via
   stairs/explore, else terminate the run cleanly.
3. **retreat / disengage** — flee a *serious* threat (≥2 adjacent / ranged / nasty)
   at <`AP_DISENGAGE_PCT`% (45), or any threat <30% — but only when escape is viable
   (have teleport, or threat not yet adjacent, since same-speed monsters follow
   through stairs); else fight. Flees *up* to a cleared level to rest and retry.
4. **position** — when ≥2 hostiles within 2 tiles and we're in the open (and not
   surrounded/critical), back into a corridor/corner (lower open-neighbour count,
   never toward the pack) so fewer monsters hit us at once.
5. **buff** — at ≥60% HP vs a pack (≥`AP_BUFF_PACK` within 2) or tough/nasty adjacent:
   Trog's Berserk (free) → Berserk/Might/Haste potion.
6. **combat** — attack the best reachable hostile: ranged/casters first
   (`AP_FOCUS_RANGED`), then threat, then proximity; greedy step + no diagonal squeeze.
   *Exception:* never CHASES a swamp dragon / spriggan druid (kiting AC-ignoring casters)
   unless already adjacent — so the bot routes past them instead of into their gas/trees.
   Also above combat: **avoid_hydra** (skip a ≥6-head hydra via stairs) and **rune_rush**
   (in a sub-branch, B-line to a seen down stair → race toward the rune, not grind the entry).
7. **gear** — when safe: upgrade body armour (highest known AC) and weapon (best
   1-handed axe, keeps a shield), then fill empty aux slots. Compares known
   enchantments only.
8. **god** — join Trog/Okawaru on a reached altar, else a one-time Temple detour
   (enter, join, leave via the branch exit). Then abilities are used in survival/buff.
9. **rest** — rest mid-level only when hurt (<50%); top off to full only on a stair
   right before descending (resting after every scratch wasted ~45% of turns).
10. **explore** — `travel_pathfind` floodfill frontier; autotravel when safe, single-
    step when a hostile is in view; autopickup fires each step (incl. the rune).
11. **descend / navigate toward the rune** — Dungeon → Lair entrance → a Lair
    sub-branch (Swamp/Snake/Shoals/Spider, entered once XL ≥ `AP_BRANCH_XL`=11) →
    its bottom, where explore+autopickup grabs the rune. Stone stairs only (no
    level-skipping hatches). *(Cross-level routing back to a passed sub-branch
    entrance still TODO — needs reliable interlevel travel.)*

**Anti-stuck watchdog** (in `_decide`, guarantees no run ever loops/hangs):
- `stuck` = confined to ~4 tiles AND no XP for `AP_STUCK_TURNS` (500), OR a
  busy-spin (≥120 decisions with no game turn elapsed — catches silently-refused
  commands the turn-delta can't see).
- `doomed` = `bezotted()` (Zot clock, engine-authoritative "too slow"), or >8×
  stuck_turns on one level, or ≥400 spin → `_unstick` once more then **terminate**
  (`game_ended(leave)` in headless; disengage in interactive — never quits a real
   player's game).
- Hangs eliminated: yesno/`confirm_prompt` auto-answer under autopilot (prompts.cc),
  never start synchronous autotravel with a hostile in view, avoid diagonal squeeze.

**Tunable env knobs (read once):** `AP_DISENGAGE_PCT`(45), `AP_BUFF_PACK`(2),
`AP_FOCUS_RANGED`(1), `AP_STUCK_TURNS`(500), `AP_BRANCH_XL`(10), `AP_DIVE_XL`(=branch_xl;
raise to DEFER the sub-branch dive until that XL or the Lair is cleared),
`AP_PREFER_OKAWARU`(0), `AP_TEMPLE_DEPTH`(1), `AP_NO_RUNE_RUSH`(unset=rush on; set to
disable the sub-branch descend-to-the-rune mode). Designed for sweeps.

**God facts (verified):** piety_breakpoint={30,50,75,100,120,160}; powers gate on
piety_rank>=rank. Trog's Hand=rank2=piety≥50 (fighter dies ~49, one short → was
dead code); Brothers=rank4=piety≥100. Okawaru Heroism=rank1=piety≥30 (reachable).
A/B on seeds 1-5: **Trog (default) reaches D:9 > Okawaru D:7**; Heroism wired+guarded
so both gods coexist. Joining ASAP at the Temple matters (no early overflow altars
on these seeds; gating the Temple deeper regressed D:9→D:7). Orc entrance is D:9-12
(not an early/easier detour).

Hooks (stable, keep minimal):
- `main.cc` `_get_next_cmd()` calls the autopilot when active and idle; Ctrl-A toggle.
- `initfile.cc` adds the `-autopilot` flag (`CLO_AUTOPILOT`, appended **last**) and the
  `CRAWL_AUTOPILOT_FAST` headless trigger.
- `player-stats.cc` `attribute_increase()` auto-picks Strength under autopilot.
- `end.cc` `end_game()` calls `autopilot_record_death(se)` (telemetry).
- `prompt.cc` `yesno`/`confirm_prompt` auto-answer to proceed under autopilot.
- `Makefile.obj` lists `autopilot.o`.

**Principles:** no game-code hacking — only read published state and issue ordinary
commands / player-action APIs (`drink`, `read`, `start_travel`, `try_equip_item`).
No keystroke injection. Runtime settings for unattended play: `show_more_prompt=false`,
`bad_item_prompt=false`, `disables[DIS_CONFIRMATIONS]`, travel/rest delays,
expanded autopickup (armour/weapons/jewellery/runes).

## Status (2026-06-03 NIGHT-5) — BREAKTHROUGH: seed 30 D:7 → **LAIR:2** (portal XP + lure + berserk-vs-unique)
- **seed 30 now reaches LAIR:2 at xl10** (was a hard D:7/xl8 wall). Three composing changes did it,
  all default-ON general gameplay (no path guards):
  1. **`_mode_stair_lure`** — don't open-charge a dangerous pack on a fresh level; bail up the
     CLEARED level above BEFORE contact, then descend a DIFFERENT stair (`s_avoid_down`) to land
     away from it. Cleanly dodges the D:7 two-headed ogre + hornet that bursted it (full HP → dead
     in 4 turns). Fires for a NASTY group, or a far (≥4-tile) TOUGH group. Off: `AP_NO_LURE`.
  2. **Portal vaults (`_policy_portal`, DEFAULT ON)** — detour into a known XP/loot portal
     (Sewer/Ossuary/Bailey/Gauntlet/IceCave/Volcano/Necropolis) when safe, clear it with normal
     explore/combat/autopickup, leave via the exit (`s_portals_done` stops re-entry). seed 30's
     **D:4 Ossuary** levels it xl5→7 and lifts piety 34→48. Off: `AP_NO_PORTAL`.
  3. **Berserk vs a UNIQUE or SMITER at TOUGH tier** — the damage model under-rates AC-ignoring
     smiters/uniques (it rated **Menkaure**, the tough smiting mummy unique the Ossuary fork
     spawns at D:6, a "comfortable win" → conserved berserk → died). Forcing berserk for
     `mons_is_unique || _ranged_threat` at ≥TOUGH lets it kill Menkaure and carry through.
  - **Net:** D:7/xl8-death → survives D:7 (lure peels the wight nest via D:7↔D:6 stair bails),
    clears D:8, enters Lair:1, reaches **Lair:2 xl10**. **Dies to a cane toad enchanted with
    INNER FLAME** (explodes for fire on death — killing it adjacent as a no-ranged MiFi blows us
    up). That + general Lair packs/poison is the NEW wall (close to the NIGHT-3 Swamp:2 best).
- **PIETY (user asked why only 34 at D:7 on the OLD path):** joined Trog LATE (turn 2383, xl5, D:4
  Temple) → no god/piety for D:1–D:4; then ~+1 per ~30–100 turns (small per-kill gain + passive
  decay), crept 15→36 then decayed 36→34 on the kill-less descent. Berserk(≥30) yes, Trog's
  Hand(≥50) no. The Ossuary detour now lifts it to ~48 (nearly Trog's Hand) — another portal win.
- **Next wall = Lair:2, and it is FORK-SENSITIVE (every Lair-touching change reshuffles the Lair
  death).** seed 30 clears the Lair:2 wolf-pack + a will-o-the-wisp (berserked, survived foxfire),
  rests, then dies fighting a LONE **cane toad**: the toad stings for 26+poison and the bot can't
  KILL it (8 adjacent "attacks", toad survives) — root cause is **low real DPR** (default
  auto-training never rushes Axes to min-delay + the damage model OVER-rates our DPR by ignoring
  to-hit misses, so it conserves berserk on a fight it can't actually win). The crit unid-scroll
  gamble was broadened to fire vs a LONE lethal monster in the Lair zone (was ≥2-adjacent only).
- **Lair:2 levers TRIED this session, ALL forked seed 30 SHALLOWER or were inert (don't re-add
  blindly):** (a) **focused skill training** (`AP_SKILLS`, Axes+Fighting focused — correct for a
  MiFi, gives more HP) re-forks from turn 0 onto the D:7 wight nest (D:7/xl9 < Lair:2) → left OPT-IN
  default-off; (b) **rest-to-full in the Lair** before fights → forked to a Lair:1 herd death AND
  resting in the open assembles herds; (c) **don't-conserve-berserk vs TOUGH in the Lair** → forked
  to a Lair:1 fire-cloud death; (d) **deep-water/submerged combat skip** → INERT (the toad isn't in
  water; it's a to-hit/DPR problem, not submersion); (e) inner-flame melee skip → bad trade (a
  26-dmg toad stings more while kited than one explosion). **Lesson: at xl10 the Lair is a
  fork minefield; the real fix is POWER (Axes-to-min-delay DPR, more XP) + stair-radius exploration,
  not single tactical matchers that just relocate the Lair death.** New env knobs: `AP_SKILLS`,
  `AP_NO_LURE`, `AP_NO_PORTAL`.
- **Lair:2 INNER-FLAME mechanic identified + handled (correct, depth-neutral).** BOTH Lair:2 deaths
  (a cane toad AND a komodo dragon) were "exploding ... ignited by their inner flame" -- a Lair:2
  **will-o-the-wisp casts Inner Flame** on monsters and the bot kept killing them point-blank,
  blowing ITSELF up (no rF). Fix: combat now SKIPS meleeing any `ENCH_INNER_FLAME` monster (disengage
  so it lapses / dies away from us) -- death changed from the self-blast to plain melee, confirming
  the fix. Also added an **observation-based bleed-berserk** (Lair-gated): if we lose >=10% max HP in
  one turn while a TOUGH+ monster is adjacent, rage NOW regardless of the model (covers the model
  over-rating our DPR vs evasive monsters we keep missing). Both are correct + depth-neutral: seed 30
  still dies at Lair:2 because it's **underpowered at xl10** for komodo dragons / Lair packs (winning
  morgues are xl14-16 there). The remaining blocker is unchanged: POWER (the xl10-11 plateau) +
  stair-radius exploration. The rune (Swamp:4) is ~2+ levels past a Lair the bot can't yet survive.
- **DEFER-LAIR tried (`AP_LAIR_XL`, opt-in, default OFF) — confirms the xl plateau is the true root.**
  Per the morgue lesson (clear deeper Dungeon to ~xl15 BEFORE the Lair), added machinery to record the
  Lair entrance (`s_lair_pos`) and keep grinding the deeper Dungeon (corridors, where a MiFi fights
  best), then translevel-travel back and enter once xl >= AP_LAIR_XL. NOTE: `_policy_seek_lair` (above
  explore) was the policy actually entering the Lair at xl10 -- it now defers on XL too. **Result with
  AP_LAIR_XL=13: the bot grinds to D:9 but dies there at xl10 to a meliai, having NOT leveled (D:8 took
  ~1100 turns for ONE level), and D:9-Dungeon is OFF the rune path -- a regression.** This proves the
  bot **cannot out-level ANY content** (Dungeon or Lair) at this power: the deeper Dungeon is no safer
  XP farm than the Lair. The xl plateau is the deepest root cause; it's a **DPR problem** (skill
  investment / decisive kills), which forks the deterministic path from turn 0 (see AP_SKILLS). Left
  opt-in (default branch_xl=10 -> enters Lair at xl10 as before, reaching Lair:2). The s_lair_pos
  translevel-return is kept (harmless robustness). New env knob: `AP_LAIR_XL`.
- *(superseded — was: STAIR-LURE only; wight nest the wall; portal opt-in/regresses. The
  berserk-vs-unique fix flipped the portal from a D:6 Menkaure regression to a Lair:2 win.)*

## Status (2026-06-03 NIGHT-5b, superseded below within same night) — STAIR-LURE: don't open-charge; bail + reroute
- **User-requested tactic (verified working):** seed 30 was descending D:6→D:7 at full HP
  straight onto a **two-headed ogre (NASTY) + hornet** in the open and the greedy combat
  policy walked INTO the ogre — both hit it, bursted 72→dead in 4 turns (hornet poison sealed
  it). New **`_mode_stair_lure`** (above combat/buff/position, below retreat/rune_rush): vs a
  genuine overmatch (a NASTY monster with backup, OR ≥2 TOUGH monsters still ≥4 tiles off) when
  we're healthy AND the level above is CLEARED (`_safe_to_ascend`), do NOT charge — bail up the
  arrival stair BEFORE contact (nothing adjacent → no follower), then descend a **DIFFERENT**
  stair (`s_avoid_down` + `_nearest_down_avoiding`) to land away from the pack. Trog's Hand if
  unlocked (was inert at D:7 — piety only 34). Off-switch `AP_NO_LURE`.
  - **RESULT: cleanly dodges the ogre+hornet.** seed 30 now bails on arrival (t3787), reroutes,
    and plays most of D:7 at FULL HP (kills a lone hornet/iguana/black bear), instead of the
    instant burst death. **Depth unchanged (still dies D:7)** — see the wight-nest wall below.
- **PIETY answer (user asked why only 34 at D:7):** joined Trog LATE (turn 2383, xl5, at the D:4
  Temple) — zero piety/god for the first ~2400 turns (D:1–D:4). After joining, piety climbs only
  ~+1 per ~30–100 turns (Trog per-kill piety is small AND Trog decays piety passively); it crept
  15→36, then **decayed 36→34** on the kill-less descent to D:7. So Berserk (≥30) was available
  but **Trog's Hand (≥50) was not** — the regen the lure wants is gated out until piety climbs.
  Faster piety = more decisive kills = the same leveling problem.
- **NEW WALL = a ~10-monster WIGHT + kobold-brigand nest at D:7, xl8.** After rerouting, the bot
  explores into a far corner where the nest sits between it and EVERY up-stair, so there is no
  clean bail (lure correctly finds no safe up-stair → falls through to fight) and it's surrounded
  and ground down (wights drain max-HP 70→57). This is the classic "explored AWAY from the exit →
  surrounded" failure — the real fix is the **stair-radius exploration** (clear in radii anchored
  on stairs so we're never far from an escape; documented HIGH-PRIORITY, partially done) and/or
  more power (xl8 is ~3 XL light for D:7). **TRIED + INERT/reverted this session:** broadening the
  lure to TOUGH packs that are CLOSE (fires mid-fight at low HP — too late, forked worse); a combat
  "don't-chase-far-tough-pack" guard (combat→explore, but explore walks the same way into the nest
  — net byte-identical). Both confirm the nest blocks the only unexplored frontier; tactics can't
  route around it from where the bot stands.
- **PORTAL VAULTS implemented but OPT-IN (`AP_PORTAL`, default OFF) — regresses seed 30 for now.**
  Morgue winners clear Sewer/Ossuary/etc. for XP+loot; seed 30 has an **Ossuary on D:4** it walked
  past. New `_policy_portal` (between explore and descend): detour into a known XP portal entrance
  (Sewer/Ossuary/Bailey/Gauntlet/IceCave/Volcano/Necropolis) when safe+healthy, clear it with the
  normal explore/combat/autopickup, then leave via the exit; `s_portals_done` stops re-entry.
  **It works** (enters the Ossuary, levels xl5→7, lifts piety 34→48 = nearly Trog's Hand). BUT on
  seed 30 it nets WORSE: ~1660 turns inside for ~2 XL it'd get anyway, it does NOT route to the
  loot chamber (resources stay heal=cure=tele=0), and the RNG fork lands a **Menkaure** (smiting
  unique) death at **D:6** — shallower than the D:7 reached without it. To make it net-positive:
  (a) route to + grab the loot chamber (the real prize), (b) anti-smiter tactics for Menkaure. Left
  off by default; flip `AP_PORTAL=1` to resume tuning it. New env knobs: `AP_NO_LURE`, `AP_PORTAL`.

## Status (2026-06-03 NIGHT-4) — GAMEPLAY-COVERAGE pass (user: "everywhere, no silly guards, only seed 30")
- **User redirective (BOLDED at top): the ONLY goal is seed 30 → runes; seeds 1-5 & byte-
  identity are IRRELEVANT; logic must work EVERYWHERE (no path-preserving branch guards).**
  Implemented the 9 basic-gameplay systems as correct, default-on capabilities:
  1. **Equipment scoring (WORN-AC)** — `_armour_score` uses `base_ac_from` (skill-amplified
     worn AC) + enchant + KNOWN resists, EVERYWHERE. Fixes the base-AC blindspot (now wears
     plate over scale mail); resist weighting is finally safe. `_weapon_value` adds brand
     bonuses (heavy/speed/elec/…; distortion penalised). Gear/shop only (RNG-pure model intact).
  2. **Jewellery** — `_jewellery_score` (rings/amulets, KNOWN sub_types) + equip into FREE
     slots everywhere (prompt-free). The zero-AC-cost home for rPois. seed 30 wears the
     amulet of reflection now.
  3. **Aux UPGRADE** (not just fill) per slot via worn-AC.
  4. **Branch scoring** — `_subbranch_difficulty` ranks rune sub-branches (Shoals<Snake<Swamp
     <Spider; poison branches penalised w/o rPois); `_policy_descend` records + dives the
     EASIEST known entrance, not the first seen.
  5. **Shopping** — per-level `_policy_shop` buys ALL useful items (consumables/gear/jewellery
     via `_shop_value`); `_policy_shop_return` interlevel-returns to a remembered shop when
     affordable (oscillation-safe: clears target on arrival; off-switch via no env needed).
  6. **Berserk EVERYWHERE** — conserve a comfortable unbuffed win; ALWAYS berserk a NASTY
     threat (model under-rates them); berserk any non-comfortable fight. Trog's Hand first.
  7. **God abilities** — re-cast guards (Heroism/Finesse/Trog's Hand) stop piety leaks.
  8. **Consumables** — survival escapes (known teleport everywhere; unid-scroll gamble in the
     Lair zone, kept OUT of the Dungeon's immolation trap) + proactive POT_RESISTANCE/might/
     haste vs elemental/pack threats.
  9. **Full exploration** — stair-radius sweep (real R=12, stateful/resumable) with a
     permissive-flood fallback so it fully clears water-fragmented levels.
- **CRITICAL FINDINGS this pass:** (a) On a DETERMINISTIC seed, "everywhere + no guards"
  RESHUFFLES the RNG path — the gear overhaul forked seed 30 from the old (lucky, fragile)
  Swamp:2 to a **D:7 wall** (two-headed ogre / hornet swarm / 9-monster wight+kobold pack;
  xl8 underpowered). The user accepted this ("re-tune from scratch"). (b) **stair-sweep in the
  DUNGEON over-explores → Trog piety DECAYS below 30 → Berserk disabled all run** (root of a
  D:7 death); reverted the sweep to non-Dungeon (corridor explore preserves piety). (c) Several
  guards are GENUINE gameplay, NOT byte-identity: reach_choke off in Dungeon corridors (it
  danced around a winnable gnoll), berserk handled by combat in the Dungeon, rune-rush in
  sub-branches. (d) The damage model UNDER-rates nasty monsters (rated a two-headed ogre a
  "comfortable win") → trust the engine threat level for berserk.
- **seed 30 currently dies at D:7 (xl8)** — the gear-overhaul fork's wall; reaching the rune
  needs surviving the reshuffled path (a hard grind; determinism makes each fix re-fork). Many
  new systems are INERT for seed 30 (no spare potions/rings, one sub-branch, dies pre-Lair) but
  EXIST + fire when applicable. New env knobs: `AP_NO_JEWEL`, `AP_NOSWEEP`, `AP_SWEEP_R`(12).

## Status (2026-06-03 NIGHT-3) — seed 30 reaches SWAMP:2 (deepest ever, 2 levels from the rune)
- **RUNE-RUSH (`e78e317d7a`) broke the Swamp:1 plateau → Swamp:2.** Swamp:1 has 3 reachable
  down stairs (conn real_down=3) but the bot looped explore<->combat there and never
  descended. `_mode_rune_rush` (sub-branch only; above explore/combat, below survival/
  retreat/avoid_hydra): explore only until a down stair is SEEN, then B-line to it and
  descend, racing toward the rune (Swamp bottom); on the rune level it yields so explore+
  autopickup grab the rune. Validated by Swamp:1 checkpoint A/B (rush OFF dies Swamp:1; rush
  ON → Swamp:2). Off-switch AP_NO_RUNE_RUSH.
- **Swamp CASTER-AVOIDANCE matchers (`da40375b50`, `0b54d6c525`):** `_policy_combat` no longer
  CHASES a **swamp dragon** (kites + AC-ignoring poison GAS — gassed us to death) or a
  **spriggan druid** (fast + angry-trees) unless it is already adjacent; explore/rune-rush
  routes PAST it. Dragon/druid appear Swamp:2+, so Swamp:1 + Dungeon stay byte-identical (no
  fork): seeds 1/5 unchanged (D:6/D:4).
- **NEW WALL = Swamp:2 multi-nasty gate at xl11.** Dodging the dragon then the druid, seed 30
  outlives both but dies to cumulative chip (a swamp worm finishes it) before it descends to
  Swamp:3. Swamp:2 stacks dragon + druid + worms + bunyips; AC18/xl11 can't outlast them all.
- **RNG-FORKING FRAGILITY (key methodological finding this session):** the rune-rush's path
  THROUGH Swamp:1 is a fragile local optimum. ANY change that fires on Swamp:1 (berserk-vs-
  nasty-in-LOS, rPois armour, avoid_hydra down-only, combat-skip for hydras) forks it into an
  EARLIER death (Swamp:1 bunyip / cloud-of-flame). Only changes that provably DON'T touch the
  Swamp:1 path help — hence the dragon/druid skips are gated to monsters that only appear on
  Swamp:2+. The CHECKPOINT (CRAWL_AP_SAVE_AT=Swamp:2, copy-the-dir-before-each-reload since
  the save is consumed on load; reload needs `-autopilot`) is the only noise-free A/B tool.
- **REJECTED this session (don't retry):** rPois artefact swap even in the deep Swamp (AC
  18->7 via base-AC-scoring blindspot → killed by physical alligator/worms BEFORE poison
  immunity mattered; rPois must come from a ring/amulet); berserk-vs-nasty-in-LOS (helped at
  the Swamp:2 checkpoint but FORKED Swamp:1 → regressed); extending the survival matchers to
  the Lair PROPER (forked the lucky Lair path → Lair:2/3 cane-toad death < Swamp:2); defer-
  dive (AP_DIVE_XL>10 → Lair:3 xl11, shallower).
- **THE remaining blocker is unchanged + now sharply localized: xl11 underpower at Swamp:2.**
  The bot PLATEAUS at xl11 (never levels in the Lair/Swamp — dodges/loses fights, no XP) and
  a rune needs ~xl16. Reaching the rune (Swamp:4) needs the LEVELING breakthrough (decisive
  kills / a safe XP source), which remains the documented hard, multi-session problem.

## Status (2026-06-03 NIGHT-2) — seed 30 survives Swamp:1 LONGER (t8445 vs 7205); xl11 PLATEAU is the wall
- **Committed `570d3c265e`: sub-branch survival matchers** (all gated to a Lair sub-branch
  so the deterministic D:1→Lair→Swamp path stays BYTE-IDENTICAL — seeds 1/5 unchanged at
  D:6/D:4; verified vs a fresh baseline build). Net: seed 30 survives **Swamp:1 to ~t8445
  vs ~t7205 baseline** (~+1240 turns), still dies there to a Swamp pack (bunyip + goliath
  frogs) bursting it. The matchers:
  - **Berserk conserve** (sub-branch): don't berserk a fight already won comfortably
    unbuffed (`die_rounds > 2×clear_rounds`) — save it + dodge the post-rage exhaustion for
    the next harder monster. Trog's Hand first. (sure_kill gate kept.)
  - **Scroll escape** (broadened): when hurt, no known teleport, and the damage model says
    we're losing (or poison will kill us, no cure) → gamble an unid scroll. Dropped the old
    `≥2-adjacent` gate (a lone cane toad is as lethal as a pack).
  - **Avoid-hydra**: never melee a ≥6-head hydra (heads regrow without fire); skip the level
    past it via stairs while not yet adjacent.
  - **Defer-dive machinery** (`s_subbranch` + cross-level `start_translevel_travel` return)
    added but DEFAULT OFF (`AP_DIVE_XL`=branch_xl → dive immediately).
- **THE SHARPEST DIAGNOSIS YET of the underpower wall: seed 30 PLATEAUS at xl11.** It reaches
  Swamp:1 at xl11 (t6777) and is STILL xl11 at death (t8445) — ~1700 turns, ZERO levels.
  It is NOT killing decisively enough to level (interrupted/inconclusive fights, constant
  Swamp monster pressure keeps it <60% HP so `buff` can't berserk, frequent disengages). A
  rune needs ~xl16 (winning-MiFi morgue); the bot literally stops leveling at 11.
- **DEFER-DIVE IS WORSE NOW, and proves the plateau:** `AP_DIVE_XL`=12/14/16 ALL send it to
  **Lair:3, maxXL=11, dead to cane-toad poison @t7083** — shallower + earlier than diving to
  Swamp:1. Staying in the Lair does NOT level it (same xl11 plateau), so deferring just
  relocates the death. ⇒ dive immediately (default) is correct until leveling is fixed.
- **rPois-leather TRAP (reverted, documented in `_armour_score`):** seed 30 owns an rPois+rC
  artefact leather "Hoiqol" (found D:3) but body-armour scoring uses BASE AC (`armour_prop
  PARM_AC`: leather 3 vs scale mail 6), which HIDES scale mail's Armour-skill-amplified ~10
  worn-AC edge. An rPois +8 bonus wrongly downgraded it → **AC 18→7** on the Swamp dive →
  demolished by ordinary swamp worms. LESSON: never trade body-armour AC for a resist; get
  rPois from a RING/amulet (no AC cost). A real gear scorer must use WORN (skill-adjusted)
  AC, not base AC.
- **Run-perf: NO low-hanging fruit (user asked; confirmed).** tcmalloc LD_PRELOAD ≈ +2%
  (noise); a full release build (`NOASSERTS AUTO_OPT NOWIZARD`, -march=native) ≈ +2% (noise)
  AND RNG-identical (still t7205) — so not worth it; asserts kept for dev safety. ccache is
  useless for our loop (we always edit autopilot.cc → always a cache miss). The run is
  engine-bound (pathfind 4.8%, is_travelsafe 4.6%, LOS 3.1% — no single hog) and already
  ~2× faster than the user's cited 20s (now ~10.7s) from the prior no-draw+zlib+DB-reuse
  wins. Build is now mold-linked (`115e6729`/`e7145fcd`) → compile-bound (~3.9s autopilot.o,
  link ~instant); a 2× build needs PCH (not done). **Next real lever for the rune is the
  xl11 PLATEAU (leveling/decisive kills), not tactics or perf.**

## Status (2026-06-03 NIGHT) — seed 30 REACHES THE SWAMP (a rune branch!) at xl11; time machine works
- **BIGGEST RESULT YET: seed 30 enters the Swamp** (Lair rune sub-branch; the first rune is
  at Swamp:4) and clears most of **Swamp:1** at xl11 before dying to a bunyip burst. Path:
  fully clears+explores Lair:2 (orb spider, rime drake, an **eight-headed hydra** — all
  berserk-killed), descends, dives the Swamp, fights swamp worms / bog bodies fine.
- **The unlock was a blink-frog matcher (`8e743b1f39`):** peeling/choke-seeking is FUTILE vs
  teleporters (they blink to us regardless), so peel_herd/reach_choke stand down for a
  `_blinker_swarm()` (>=half blink frogs) and combat+berserk cleaves them in place. This got
  it through the Lair:2 blink-frog swarm that had been the wall.
- **NEW blocker: Swamp:1 bunyip burst at xl11.** The bot clears Swamp:1 but a fast bunyip
  bursts it (74->dead in 2 turns) while EXHAUSTED from berserking trivial swamp-worm fights.
  Root: over-berserking weak fights leaves berserk on cooldown for real burst threats + xl11
  is underleveled for the Swamp. **conserve-berserk is a DEAD END via the damage model:** the
  `clear_rounds<2` gate regressed Swamp:1->D:6 (mis-classed Edmund+gnolls as trivial); a
  second try gating on `_total_incoming_dpr()<10` (non-Dungeon only) was checkpoint-VALIDATED
  to fix the Swamp:1 bunyip (bot conserved berserk, berserked the bunyip, survived → pushed to
  a goliath frog) BUT regressed the FULL run (Lair:2 xl10, komodo dragon: gate skipped a
  needed berserk vs a tough long-fight melee monster). **LESSON: neither clear_rounds NOR
  incoming-DPR reliably classifies "needs berserk" — damage-model berserk-gating is out.** A
  real conserve-berserk needs per-MONSTER-TYPE calibration (e.g. an explicit "trivial" list:
  swamp worm, etc.), tuned via the checkpoint. Other Swamp needs: more power (Lair:3-6 leveling
  — needs cross-level routing back to the Lair:2 Swamp entrance), anti-bunyip/goliath-burst.
- **TIME MACHINE NOW WORKS (`b60bedd7a2`), verified end-to-end.** `CRAWL_AP_SAVE_AT=<place>`
  saves+exits on first arrival (dropped the no-hostile guard that never fired on deep levels);
  relaunch `-name s30 -dir <ckpt>` (no -seed) RESUMES the autopilot from that save. Enables
  CLEAN A/B of a matcher from an identical state (no pre-checkpoint RNG-fork) — used above to
  validate the Swamp:1 conserve-berserk benefit in isolation. **CRITICAL: keep telemetry ON
  consistently** — `CRAWL_AUTOPILOT_TELEMETRY` emission is NOT RNG-pure and forks the run
  vs telemetry-off (the checkpoint only matched the live run with telemetry on). Helpers:
  /tmp/mkckpt.sh (make Swamp:1 ckpt at /tmp/ckpt-s30), /tmp/reload.sh (reload+trace).

## Status (2026-06-03 latest) — seed 30 clears+EXPLORES Lair:2 at xl11; dies to Lair packs
- **EXPLORATION STALL FIXED (`e7a733372f`).** seed 30 now explores the FULL Lair:2 (was
  stranded on 444/2101 tiles), reaches the previously-unreachable upper area, and **levels
  xl10 -> xl11**. The fix: `_frontier_step` — a permissive flood from the player (traverse
  anything not KNOWN solid/deep-water/lava; shallow/traps/doors OK) that steps toward the
  nearest UNSEEN tile, used as an explore fallback. The actual integration gap was that
  `_policy_explore` only fell back when RMODE_EXPLORE returned *origin*; really it returns a
  frontier tile that `_travel_to` then REFUSES to route to (it shies from the shallow-water/
  trap path), so the fallback now also fires when the engine's target is unreachable. The
  engine's autoexplore gives up on water-fragmented levels; this drives past it.
- **NEW death (post-exploration): Lair packs at xl11** — orb spider (orb of destruction)
  and blink-frog packs. Anti-ranged matcher added (`a8066c4d5d`): retreat no longer flees on
  FOOT from a ranged attacker (futile — projectiles follow); it rushes/kills instead (orb
  spiders are low-HP), but still takes an adjacent stair if one is right there. seed 30 is
  deterministic + RNG-forks on each logic change, so single matchers reshuffle the Lair:2
  death rather than visibly advancing depth — **use the `CRAWL_AP_SAVE_AT` checkpoint at a
  fixed Lair:2-xl11 state for clean A/B of the remaining Lair-pack matchers (blink-frog
  swarm, orb spider, etc.).** Root remaining gap is still raw power for the deeper Lair +
  a sub-branch (rune needs ~xl14-18); leveling via full exploration now helps close it.
- Diagnostics added this session (all committed): legal-BFS + dryreach/kpass in the trapped
  record (squeeze/known-map reachability), `AP_MAPDUMP` (known+real ASCII maps), `AP_NOSWEEP`.

## Status (2026-06-03 late) — seed 30 SURVIVES Lair:2 herd; was blocked by an EXPLORATION gap
- **seed 30 now survives the Lair:2 herd it always died to** (was the hard cap). Two
  committed composable matchers did it:
  1. **No fleeing UP into an uncleared level** (`_safe_to_ascend` + `s_cleared_levels`,
     gating peel_herd / stairdance / retreat). seed 30's recurring Lair:2 death was
     peel/stairdance dancing UP into an uncleared Lair:1, MERGING the two levels' packs
     into a 9-monster yak+wolf+mamba surround. Now it holds and fights in place.
  2. **`_mode_reach_choke`** (below peel_herd, above position; non-Dungeon): a fast herd
     (wolves) closes before `position`'s within-2 trigger reacts, so the bot was
     enveloped in the open. This fires on a herd closing within ~6 tiles and backs to
     the lowest-exposure tile away from the herd centroid (wall corner / corridor mouth).
- **NEW BLOCKER (precisely characterized, NOT yet fixed): EXPLORATION.** After winning
  the wolf pack, seed 30 explores only **444 of 2101 LEGALLY-reachable Lair:2 tiles**,
  knows **0 of 2 walk-reachable down-stairs**, idles, and traps ("no-route"). Proven via
  a new **legal (squeeze-respecting) BFS in the trapped telemetry** (`legal_reach/
  legal_down/legal_up` beside squeeze-permissive `bfs_*`): legal_down=2, legal_up=3 are
  walk-reachable — so it is NOT seed-3-style squeeze isolation; the engine's autoexplore
  (RMODE_EXPLORE) just **gives up at a deep-water-fragmented level** (deep_water=112) and
  the autopilot's known-map navigation (explore/descend/unstick) is then blind. A naive
  frontier-push that only floods KNOWN-passable tiles hits the same wall (tried, reverted).
  The real fix needs to traverse toward unseen areas past water — **best done with MAP
  VISUALIZATION** (use the `CRAWL_AP_SAVE_AT` checkpoint to save the stuck Lair:2 state and
  inspect the layout); reasoning alone couldn't resolve why the known region has no unseen
  frontier while legal_reach escapes it.
- **Dead ends ruled out this session (don't retry):** (a) **buy-escape** — seed 30 already
  CARRIES an unID teleport + blink; the D:2 shop's only escape is a 3-stack of fear @84g
  (unaffordable; per-stack price), and scroll-of-identify needs a Lua/inventory menu the
  native bot can't drive. (b) **`_policy_read_id`** (read unID scrolls when safe to ID the
  escapes) — REVERTED: reading a sole-copy escape to ID it CONSUMES it, leaving none for
  the real emergency. (c) **berserk-gate on `_eval_fight.winnable`** — REVERTED: it judged
  winnability WITHOUT berserk's boost and suppressed the berserk that actually WINS those
  fights (regressed seed 30 Lair:2 → D:7). The existing crit-gamble (read an unID scroll
  when surrounded+crit) remains the only deployable escape.
- Commits this session: `98f214cc03` (no-merge-flee), `ffb5ca9b2a` (reach_choke + legal-BFS
  diagnostic).

## Status (2026-06-03) — STRATEGY-LAYER rearchitecture; seed 30 → Lair:2
- **NEW ARCHITECTURE (user-directed): a strategy/MODE layer + a damage model, on
  top of the tactical policies.** Tuning ONE promising seed (**seed 30**) to a rune
  via SPECIFIC, composable matchers (a growing knowledge base), not general tweaks.
  - **Damage model** (`_eval_fight` etc., RNG-PURE — verified ON==OFF via
    CRAWL_AP_NOMODEL): our cleave DPR vs incoming DPR; smite/pain/agony tracked as
    AC/EV-ignoring. MUST stay RNG-free (it runs every decision) — use the *_scaled
    AC/EV accessors (you.armour_class()/evasion() random-round!), get_monster_data
    (NOT mons_attack_spec, which rolls AT_RANDOM). Logged per-turn (odpr/idpr/unav/
    kr/pk/win/opn).
  - **Matchers built:** `_mode_peel_herd` (open Lair herds → peel at the nearest
    stair of EITHER direction; down-peel splits the herd AND progresses; runs above
    `position`, Dungeon-gated so it never disturbs the tuned Dungeon); stair-radius
    exploration `_policy_stair_sweep` (explore each non-Dungeon level in escape-
    anchored parts, radius AP_SWEEP_R=35, stateful+resumable).
  - **seed 30 progression via successive matchers: Lair:1 (yak) → Lair:2** (deepest
    ever). Now dies at **Lair:2** when peeling UP into an UNCLEARED Lair:1 MERGES the
    two levels' packs into a 9-monster surround + black-mamba poison. Next: peel
    must not merge uncleared levels (prefer down/fresh, or hold at a choke); better
    poison handling; more power.
  - **God: default Trog** (knob AP_PREFER_OKAWARU). The user prefers Okawaru, but it
    REGRESSES (seed30 Lair:1→D:7, seed2 D:9→D:8) because the bot underuses Heroism
    vs Trog's free Berserk — needs Okawaru-ability-use work before defaulting to it.
  - **COMPOSABILITY confirmed:** these changes keep fixed seeds 1/2/4/5 byte-
    identical to baseline (matchers are non-Dungeon-gated / the model is RNG-pure).
  - **LESSON:** always confirm a build actually COMPILED before trusting a "no
    change" result (a god-rule commit shipped non-compiling code, so its validation
    silently ran the old binary).
- **No run ever hangs/loops** — every run ends in death/trapped/rune within seconds.
- **The D:8–9 Dungeon wall is BROKEN.** TRUE STAIRDANCING (`_policy_stairdance`:
  vs a pack of ≥3 within 2 tiles at Dungeon D:6+, dance on an up-stair — ascend to
  peel only the adjacent followers onto the cleared level above, kill+rest, descend
  to re-engage a thinned pack) got **seed 30 into Lair:1** — the FIRST Lair entry
  across the whole 48-seed population (was 0 for ~25 prior levers + an expert
  workflow). This is the lever that crosses the deep-Dungeon gauntlet.
- **Next wall = the Lair yak herd.** seed 30 died at Lair:1 to a yak, surrounded
  (adj 6) — caught in the open by the herd before reaching a stair. Tuning the
  stairdance trigger wider (within-4) REGRESSED (over-fires → lost the Lair entry);
  within-2 is the sweet spot. Surviving the Lair needs: be near a stair when the
  herd hits (explore-near-stairs), more XL (xl10 is low for the Lair), or avoidance.
- **Fixed seeds 1–5 die EARLIER to CASTERS** (Jeremiah/orc-priest SMITING,
  orc-wizard magic) at D:5–9 — a different death mode than packs, so stairdancing
  doesn't help them; they need anti-caster tactics (rush/kill fast, break LOS, MR).
- **Two PROVEN blockers to "first rune in ≥5 fixed seeds 1–5":**
  1. **seed 3 is mathematically unwinnable** — trapped-forensics: its D:1 has 3
     down-stairs and NO water/lava/runed-door barrier, but the legal explore reaches
     787 tiles (0 stairs) while a squeeze-permissive BFS reaches 1078 incl. all 3 —
     i.e. the stairs are isolated behind an illegal diagonal-squeeze gap. The
     character cannot leave D:1. So ≥5 of seeds 1–5 reaching a rune is impossible;
     at most 4/5. (Needs a seed swap or a "≥4" target — a user decision.)
  2. **Hard D:9 ceiling from underpoweredness.** Best is seed2 **D:9/xl10 w/ Trog**.
     A rune needs ~XL14–18 (full Lair + a sub-branch). Exhaustively tested ~20 levers
     + a 5-agent expert-workflow's full ranked proposal set + an encounter-lookahead
     (burst-predictor) — ALL neutral or REGRESSED (Okawaru D:7<D:9; early-join
     backfired; Orc entrance is D:9–12 not early; enchant inert; burst-predictor
     D:9→D:7). Verified root cause = raw power (xl10/+0 gear), NOT tactics; no
     greedy-policy lever bridges it. Breaking it would need a non-greedy planner
     (a real damage-model encounter evaluator) — large, multi-session, uncertain.
- **Fixed seeds 1–5 best achieved:** seed2 D:9/xl10 (Trog), seed1 D:8, seed5 D:6,
  seed4 D:5, seed3 unwinnable. Baseline was D:1–D:6 with frequent hangs.
- **Systems built this session** (all in `autopilot.cc`): structured telemetry +
  analyzers; consumable emergency/buff ladder; gear upgrades (body armour + 1-h
  axe); **Trog worship via a one-time Temple detour** + Berserk/Trog's Hand;
  corridor positioning (back into a choke vs packs); flee only when escape is
  viable (don't oscillate vs adjacent same-speed monsters); descend via stone
  stairs only (no level-skipping hatches); cure lethal poison; bulletproof
  anti-stuck watchdog.
- **Recurring death causes now**: Lair-tier packs (yaks, gnoll-bouda packs),
  poison (killer bees), unique smiters (Jeremiah), and dying before reaching the
  Temple/Trog (seeds 4/5 around D:3–5).
- **Leveling-curve diagnostics (this session, `/tmp/levelcurve.py`)**: the bot DOES
  clear (~700 turns/level, ~1 XL/level) — underleveling is NOT an XP leak. Sharper
  death mechanisms: (a) **shaft drops** land it underleveled in a deadly spot
  (seed 2 fell D:7→D:9 at xl8, dead in 31 turns; seed 5 D:3→D:5 at xl4); (b) seeds
  1 & 5 die **god-less** at D:6 because their Temple is deeper than they reach (no
  early overflow altar → not fixable); (c) it is underleveled at EVERY depth
  (xl≈depth vs a human's depth+3-4) — raw-power root cause re-confirmed.
- **Tested + REVERTED this session** (all neutral/regressive on the 48-seed
  aggregate — don't retry): stairdance depth-gate D:6→D:5 (lost the seed-30 Lair
  entry); break-LOS anti-caster (smiters ignore LOS); `_policy_recover_depth`
  (climb to the skipped level after a shaft — EXACTLY neutral, because the floor one
  above holds the same monster tier, so it just relocates the death: seed 2 climbed
  D:9→D:8 and died to an orc warrior there).
- **Next levers toward a rune** (untried): reliable interlevel navigation (return to
  passed sub-branch entrances; branch-switch to easiest next level), surviving the
  Lair → sub-branch dive (explore-near-stairs in open Lair terrain). Validate ANY
  change on the 48-seed aggregate — the fixed 5 are deterministic + noisy.

## Roadmap / ideas (from the user — implement incrementally, commit each)
**Build these as SPECIFIC, composable rules (the strategy-layer / matcher
approach), not broad general policies that fight each other (see "Strategy layer"
above). A "preparation/loadout" rule-set the bot must satisfy whenever safe:**
- **Best gear from KNOWN dungeon items**: not just what's in the pack — track items
  SEEN anywhere in the known dungeon, travel back to grab a clear upgrade, and equip
  best-in-slot. Body armour (big AC; MiFi wears heavy), weapon upgrade (stay in
  Axes), and ALL aux slots filled. *(gear policy only fills empty aux slots today.)*
- **Rings/amulets**: equip proper jewellery (e.g. rings of slaying/protection/Str,
  rPois/rF amulet) — currently not handled at all.
- **God (SPECIFIC rule — note: CHANGES current behaviour, which defaults to Trog):**
  prefer **Okawaru over Trog** when BOTH are available; otherwise join whichever is
  seen FIRST. EXCEPTION: at the **Ecumenical Temple, explore the FULL temple before
  deciding** (so all altars are known, then apply the Okawaru>Trog preference).
  **NO god switching** once joined. Then USE the god's abilities (Okawaru Heroism/
  Finesse; Trog Berserk/Brothers/Hand). *(today: cfg prefer_okawaru defaults false →
  Trog; joins first wanted altar in the temple without full exploration.)*
- **Shopping**: buy ALL useful affordable things (consumables, gear upgrades);
  decide per level; travel back to a shop when worth it. *(hook exists:
  shopping.cc:autopilot_buy; policy is conservative.)*
- **Skills**: invest skills correctly for a MiFi war-axe (Axes → mindelay, Fighting,
  Armour, some Dodging) instead of leaving default auto-training. *(not handled.)*
- **Stair-radius exploration (HIGH PRIORITY — user-specified algorithm).** Explore
  each new level in PARTS anchored on its stairs, so monsters are always faced near
  an escape: go to stair 1, explore a RADIUS around it (killing/peeling as needed),
  then stair 2 + its radius, then stair 3 + radius, and only THEN normal-explore the
  rest. i.e. next-level order = stair1→radius→stair2→radius→stair3→radius→explore.
  Must be STATEFUL and resumable: a radius sweep can be interrupted by a fight /
  retreat / pack-lure / peel, and must correctly RESUME where it left off (track
  which stair + how much of its radius is done). This makes the bot clear & peel
  around each escape incrementally instead of wandering into the open (exactly how
  seed 30 died at Lair:1 — explored away from the exit and got surrounded far from
  it). Pairs with `_mode_peel_herd` (peel a herd at the nearest stair).
- **Stairdancing / peel**: take stairs to split monster packs (fight a few at a
  time). *(done in Dungeon corridors; `_mode_peel_herd` extends it to open herds.)*
- **Branch switcher / easiest-next-level**: prefer switching branch for 1–2 levels
  rather than always going deeper — pick the easiest reachable next level.
Tooling / technical (so we iterate fast and debug well):
- **Blazingly fast runs** — keep optimizing so we can run often (telemetry toggle;
  trim per-turn cost; headless fast mode already on).
- **Rich, toggleable investigation tooling** — decision logs, inventory dumps, the
  known-dungeon item list, the available shopping list, the exact visible map at
  death / before each combat (to catch bad tactical moves), a dungeon + character
  overview. All structured (NOT the noisy morgue), all on/off per run.
- **Checkpoint "time machine" — DONE + verified (`CRAWL_AP_SAVE_AT`, see Test tooling).**
  Saves+exits on first arrival at a target place; relaunch (no -seed) resumes the
  autopilot from the identical state, so one logic change can be A/B'd without the
  deterministic seed's RNG fork. Used to validate the Swamp:1 conserve-berserk effect
  in isolation. (The passive damage MODEL is RNG-free — verified CRAWL_AP_NOMODEL
  on==off — but any DECISION change forks the RNG; that's expected, we tune for the
  situations we hit. NOTE: the telemetry EMISSION is NOT RNG-free — keep it on always.)

Validate every change on **seed 30** with `/tmp/seed30.py`; for one matcher in
isolation, A/B it from a `CRAWL_AP_SAVE_AT` checkpoint (telemetry on in both runs).
