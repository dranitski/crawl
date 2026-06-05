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
- **`crawl-ref/source/autopilot.cc`** (~5600 lines) — the self-contained brain: the `_decide()`
  policy chain, an RNG-free fight model (`_eval_fight`/DPR/incoming), the **unified benefit projection**
  (`_recompute_all_domains` over skills+armour+weapon+jewellery → `_render_domain` → `_policy_equip_gear`,
  with the `_ap_take_item` true-move), and the debug dump (`autopilot_dump_state`) / snapshot
  (`autopilot_snapshot`) + telemetry.
- **`crawl-ref/source/autopilot.h`** — public API (`autopilot_next_command`, `autopilot_dump_state`,
  `autopilot_recompute_projections`, `autopilot_snapshot`, `autopilot_record_death`, `autopilot_toggle`,
  `autopilot_pace`).
- **`crawl-ref/source/main.cc`** — `_get_next_cmd()` calls the autopilot when idle; in
  `_keycode_to_command()`: **Ctrl-A** toggle + the debug keys **Ctrl-V / Ctrl-D / Ctrl-T** (these
  intercept before the keymap, so no new `command_type`).
- Small engine hooks: **`end.cc`** (death telemetry), **`initfile.cc`** (`-autopilot` CLI flag),
  **`prompt.cc`** (auto-answer yes/no for unattended play), **`package.cc`** (save-file path for
  snapshots), **`shopping.cc/.h`** + **`player-stats.cc`** (helpers the bot reads),
  **`stash.h`** (made `StashTracker::get_matching_stashes` public — visibility only — so the gear
  projection can run the whole-dungeon "everything seen" query), **`travel.cc`/`delay.cc`** (removed the
  `kbhit()` "Key pressed, stopping <run>" interrupt so a stray key / hand-stepping never aborts a
  multi-turn explore/travel/rest; genuine safety stops kept), **`Makefile`/`Makefile.obj`** (build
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
- **Ctrl-D** — **force-recompute every projection** (`autopilot_recompute_projections(true)`) then re-dump, without taking a turn (so the tables reflect NOW, not the last cached recompute)
- **Ctrl-T** — snapshot the exact situation to `util/ap_tests/.snapshots/seed<seed>_<place>_t<turn>/` (immutable)

Replay a snapshot by hand: `util/ap_tests/play_snapshot.sh [name]` (default: newest).
Set `CRAWL_AP_RUNLOG=<path>` (hand-driven or `-autopilot`) to also get a narrative per-turn
run-log (`<turn> [SYSTEM] text`; see Env knobs).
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

**Key tactics** (priority order): `survival` (cure poison / quaff heal **only with a hostile present** /
Trog's Hand / Berserk / **active fear+fog when surrounded** / teleport) → `confused_hold` (never move
while confused) → `retreat` → **`arrival`** (just descended onto a clear level → **shout once + bounded
wait** to pull near-stair packs to the peelable arrival tile) → **`unique_reset`** (on meeting a hostile
unique e.g. Jeremiah: walk to the up-stair, ascend WITHOUT it following → heal to full above → descend
back and fight it fresh near the stair, isolated from any pack; one reset per unique) → `stair_lure` →
`stairdance` (peel a pack 1-2 at a time up an up-stair) → **`break_los`** (vs a far ranged/caster: step
behind a wall that breaks its LOS, then wait for it to approach into melee) → `vs_summoner`/`reach_choke`/
`position` (funnel to a corridor/corner) → `buff` (Berserk/Finesse/Heroism; **Might/Haste CONSERVED —
spent only on NASTY/high-threat/not-a-comfortable-win, with one Might reserved for a unique** so Jeremiah
gets it; HP-gate drops to 40% vs a unique/smiter) → `combat` (summoner-first,
ranged, then kill-weakest; **rams THROUGH harmless butterflies** to reach the summoner; **waits for a
pure-melee foe to close so we strike first** when no ranged threat, but NOT vs a sleeping/fleeing/
incapacitated foe) → **`hunt_unique`** (pursue a kiting hostile unique — e.g. Jeremiah — by its `mid`
even out of LOS so it gets KILLED not abandoned; never leaves the level while it's alive; ~400-turn
budget) → `equip_gear` (jewel swaps compare a pack ring's add-value vs a worn ring's **removal**-value —
no A↔B ping-pong) → `shop`/`god`/`rest` → **`read_id`**
(when safe, blind-read the smallest **menu-safe** unid scroll to ID the escape kit) → **`stair_nibble`**
(on a fresh multi-entrance level, work EVERY parent down-stair entrance — shout + radius-25 clear +
ascend — before full-clearing; navigation only, combat policies pre-empt; per-level turn budget abandons
cleanly, never suicides) → **`stair_first`**
(chart each reachable downstair before full-explore) → **`explore`** → `descend`.

- **Harmless filter (`_ap_harmless`):** every hostile scan skips firewood **and butterflies**
  (`MONS_BUTTERFLY`); `_combat_step` rams onto a harmless tile (a 1-HP kill) to reach the monster
  behind a butterfly screen (Jeremiah). `break_los` ignores a unique/`BLINK_RANGE` foe (it kites and
  won't enter cover — buff+combat+hunt own it). Mirrors qw `is_harmless`.

- **Explore = the engine's own `CMD_EXPLORE` only** (greedy: visits + grabs item piles, routes
  natively). A level is marked **`cleared`** when autoexplore reports "Done exploring." (a zero-turn
  no-op). Descend is gated on `cleared`, so the bot fully explores before descending. (The old
  custom frontier flood + stair-sweep are off; `AP_SWEEP` re-enables the sweep for A/B.) **Bulletproof
  clear:** if only-UNREACHABLE places remain AND a cloud is on the level, explore WAITS (bounded ~20
  turns, when not standing in the cloud) for the (transient) cloud to dissipate before accepting
  cleared — a lingering poison/fire cloud no longer leaves a level "partially explored". The
  read-to-ID routine **never blind-reads a cloud/menu scroll** (`SCR_POISON`/immolation/enchant/
  identify/etc.), the root cause of the seed-1 D:1 self-poison-cloud partial-explore bug.
- **Unified benefit projection (default ON):** ONE pipeline drives skills + all gear. Over a set of
  **domains** — `Skills`, the 6 armour slots (`Body`/`Offhand`(shield)/`Helmet`/`Gloves`/`Boots`/`Cloak`),
  `Weapon`, and the two jewellery slot-types (`Ring`/`Amulet`) — it runs
  **enumerate → project → score → render → act** (`AP_DOMAINS[]`, `_enumerate_domain`/`_project_cand`/
  `_render_domain`/`_recompute_all_domains`). Shared stat vector `proj_stats` + one scorer `_proj_score`
  = `w_surv·ΔdieR + w_kill·ΔkillR + w_res·net-new-resist` (weights `AP_W_SURVIVE`/`AP_W_KILL`/`AP_W_RESIST`
  = 1/20/0.5; the old `AP_SKW_*`/`AP_ARM_*` names still work as aliases). dieR = HP/archetype-incoming-DPR
  at our defences; killR = archetype-HP/our-DPR; both vs a curated depth archetype.
  - **Projection mechanism per domain:** skills inject +N skill-points (`_project_skill`); armour +
    weapon **content-swap** the worn/wielded `item_def` in place, read the engine getters, restore
    (exact, RNG-free; analytic AC/EV/SH for empty armour slots). A **two-hander** drops the offhand, so
    we analytically zero the shield's SH and add its EV back before computing dieR. **Weapons are
    melee-only** (`OBJ_WEAPONS` ∩ `is_melee_weapon`; ranged + magic staves `OBJ_STAVES` are never
    enumerated). **Jewellery is NOT projected** (ring/amulet effects are baked into `you.stat[]` at
    equip time, invisible to the content-swap) — it is scored by the `_jewellery_score` heuristic.
  - **Candidates** = inventory + the **whole-dungeon stash search** (`StashTrack.get_matching_stashes`,
    the Ctrl-F ".." query — robust where `ST_ItemIterator` dies early), minus shops; deduped (artefacts
    each; else one per `(sub_type,ego/brand)` keeping highest enchant; identified supersedes unid).
    **Unidentified** floor pieces are INFO-ONLY rows (never auto-acted; they'd perpetually re-win on
    hidden stats — grabbed normally on explore, which IDs them).
  - **Acting (`_policy_equip_gear`, when safe):** equip the single highest-gain gear winner across all
    domains — **true-moving** it into the pack if not held (below) — making room first (a 2-hander frees
    the offhand; a full jewel slot sheds its weakest-scoring worn piece, atomically), then drops one
    spare per base type (pack = equipped gear only; re-materialise on demand). Skills "act" by setting
    100% training to the winner. Caches refresh after each act. `AP_NO_ARMOR_PROJ` keeps the tables but
    stops the acting; `AP_NO_AUTO_SKILLS` reverts skills to engine training.
  - **Table:** one shared `-- BENEFIT PROJECTION (yardstick …; w_surv/kill/res = …) [known: N id + M unid] --`
    header, then one aligned, headered block per domain. The **currently-worn/wielded piece(s) are listed
    as `[worn]` rows** (added in `_enumerate_domain`, excluded from winner selection) — NOT named in the
    title — so the baseline is a row alongside the alternatives. The acted winner is marked `<- would train`
    / `would wear` / `would wield`. **Jewel tables** show `AC EV dieR killR score`, each col the ring's
    marginal effect WITHOUT→WITH it (worn rows show what they currently buy). `_stats_with_jewel` bumps
    `you.base_stats` and reads the REAL getters, so EVERY stat effect is captured exactly: a ring of
    **strength** moves BOTH **dieR** (str shrinks the body-armour EV penalty — `adjusted_body_armour_penalty`
    ÷ (str+3) — at x100 EV precision so the sub-integer gain survives) AND **killR** (str → melee DPR); it
    does NOT touch HP. **Dexterity** → EV + dex-weapon DPR; **protection/evasion** → flat AC/EV → dieR;
    **slaying** → +dam/+to-hit → killR. Other rings show `-`. **HYBRID score (`_jewel_value`):** combat
    rings (protection/evasion/strength/dex/slaying) score by the REAL `_proj_score` (dieR+killR, same units
    as armour/weapon); resist/utility rings (rPois/rF/willpower/reflection/regen/…) keep the
    `_jewellery_score` heuristic. The same `_jewel_value` drives the would-wear winner pick AND the
    `_jewel_actionable` / weakest-worn-jewel checks so they always agree. (Shop buy-priority still uses the
    raw heuristic — a separate purchasing concern.)
    The jewel `would wear` mark is gated on `_jewel_actionable` (slot free or out-scores the weakest worn
    jewel) so a ring behind a full higher-scoring slot is never falsely marked.
    Recomputed + CACHED per domain on a real trigger (gear-signature flip / branch change /
    `AP_ARM_RECONSIDER_TURNS`) and after each act; **Ctrl-D force-recomputes** all of it.
- **GAME-LOGIC HACK — true-move materialize (`_ap_take_item`):** the gear system deliberately VIOLATES
  the "ordinary commands only" principle to avoid cross-level walks: it **physically relocates** the
  winning known item into inventory at zero turn cost — `level_excursion` to the item's level (in-memory,
  no player move), `move_item_to_inv` a copy into the pack, then `destroy_item(link,false)` the floor
  original + `update_stash`. It **adds before destroying**, so a full pack aborts without losing the item,
  and aborts (never fabricates) if the tracker entry is stale — **no duplicates, ever** (the old
  fabricate-a-copy hack made a world duplicate; this does not). Dropped spares get `ISFLAG_DROPPED` so
  autopickup + greedy explore skip them. This is the ONLY intentional game-state mutation in the autopilot.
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
  RNG-pure), `CRAWL_AP_MAX_TURNS` (hard cap), `AP_STUCK_TURNS` (watchdog),
  `CRAWL_AP_CHECKPOINT_TURNS` (auto-snapshot cadence, default 200; 0 disables — set 0 for
  unattended sweeps so `.snapshots` isn't filled), `CRAWL_AP_RUNLOG=<path>` (human-readable
  per-turn event log: `<turn> [SYSTEM] text`; systems GAME/DAMAGE/ENEMY/DECISION/EQUIP/SKILL/FEATURE
  (FEATURE = newly-known portals/branches/Temple/altars from map memory) + an end-state dump
  (INVENTORY/WORN/TABLES) on death AND on watchdog/terminate, prefixed DEATH/TERMINATE; off when unset).
- **Benefit projection (shared):** `AP_W_SURVIVE` / `AP_W_KILL` / `AP_W_RESIST` (unified score weights,
  default 1 / 20 / 0.5; old `AP_SKW_SURVIVE`/`AP_SKW_KILL`/`AP_ARM_RESIST` honoured as aliases),
  `AP_ARM_RECONSIDER_TURNS` (200; recompute cadence for ALL domains), `AP_SKILL_PROJECT_XP` (override the
  +N skill-points). `AP_NO_AUTO_SKILLS` reverts skills to engine training; `AP_NO_ARMOR_PROJ` keeps every
  table but stops the acting (equip/wield/wear/drop) across all gear domains.
- **Headless dump:** `AP_DUMP_EVERY=N` writes the full state dump (incl. the unified benefit-projection
  table) to `latest.txt` every N autopilot decisions (the Ctrl-V/D keys never fire under `-autopilot`).
- **Tactic toggles (A/B):** `AP_SWEEP` (re-enable stair-sweep), `AP_NO_STAIRDANCE`, `AP_NO_CHOKE`,
  `AP_NO_LURE`, `AP_NO_PORTAL`, `AP_NO_RUNE_RUSH`, `AP_NO_JEWEL`, `AP_LAIR_XL`, `AP_REST_PCT`, `AP_NO_NIBBLE`.
- **2026-06 fix toggles (all default-ON; set to DISABLE):** `AP_NO_WAIT_APPROACH` (combat wait-for-
  melee-to-close), `AP_NO_LOS_BREAK` (break-LOS vs ranged/caster), `AP_NO_HEAL_GATE` (require a hostile
  before quaffing heal/curing), `AP_NO_BUFF_GATE` (Might/Haste only on real threat), `AP_NO_ACTIVE_ESCAPE`
  (read known fear/fog when surrounded), `AP_NO_READ_ID` (safe blind read-to-ID), `AP_NO_STAIR_FIRST`
  (chart downstairs before full-explore), `AP_NO_SHOUT_ARRIVAL` (shout+wait on arrival), `AP_NO_HUNT`
  (pursue a kiting hostile unique to the death), `AP_NO_UNIQUE_RESET` (stair-reset + heal + Might before
  fighting a unique — the Jeremiah kill tactic). The butterfly/harmless filter, the ram-through, the
  jewel removal-value comparison, the Might reserve, and the never-blind-read-a-cloud/menu-scroll guard
  are always on (strictly correct).
- **Stair-nibble:** `AP_NO_NIBBLE` (disable the per-entrance routine), `AP_NIBBLE_R` (radius
  around each arrival stair, default 25), `AP_NIBBLE_BUDGET` (per-level turn backstop before
  abandoning the routine, default 600).
- **Diagnostics (→ telemetry):** `AP_SPIN_DIAG`, `AP_COMBAT_DIAG`, `AP_DESCEND_DIAG`, `AP_MAPDUMP`,
  `AP_ALTARDUMP`, `CRAWL_AP_NOMODEL` (verify the fight model is RNG-free), `CRAWL_AUTOPILOT_LOG`.
- **Equip projection (→ run-log, `CRAWL_AP_RUNLOG`):** `AP_EQUIP_DIAG` logs every gear-domain
  candidate's `dieR/killR/score` (+ armour resist pips, + jewel add/worn value, + berserk flag) each
  recompute — the tool that root-caused the ring-swap (add-vs-worn baseline) + weapon-berserk churns.
