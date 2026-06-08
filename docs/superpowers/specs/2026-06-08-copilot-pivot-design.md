# Autopilot → Copilot pivot — design

**Date:** 2026-06-08
**Status:** approved (brainstorm); implementation plan to follow.

## Goal change

The autopilot stops being a *solo runner aiming for the rune* and becomes a **copilot**
for a human who is playing a real game session. It automates the boring/easy ~90%
(explore, descend, loot, rest, bearable fights) and **hands the keyboard back to the
player** on anything dangerous or ambiguous. Reaching the rune / autonomous full-clear
is **no longer a goal**. The legacy test suite stays unmaintained.

Workflow: player launches a seed (manual mode), presses a key to engage the copilot,
watches a browser dashboard alongside the game, and takes over whenever the copilot
pauses on a hard situation.

## 1. Control loop — auto-pause + manual resume

- `Ctrl-A` engages the copilot; it runs continuously, issuing ordinary commands /
  player-action APIs as today.
- On a **handoff trigger** (section 3): the copilot auto-disengages (`s_active=false`),
  prints `⏸ Copilot paused: <reason>` to the message line, writes the handoff
  `state.json` (section 4), and returns the keyboard to the player.
- The player resolves the situation manually, then presses `Ctrl-A` to resume.
- `Ctrl-D` is unchanged = force-recompute every projection + re-dump. This is the
  "refresh after I played some turns by hand" key and also rewrites `state.json` so the
  dashboard reflects NOW. `Ctrl-V` (step once) and `Ctrl-T` (snapshot) unchanged.

Resume is **manual only** — the copilot never re-engages itself.

## 2. What the copilot still does autonomously

Unchanged "boring/easy" automation: autoexplore, stair-charting, descend (gated on
cleared), looting, rest-to-full, the unified gear/skill benefit projection + equip,
shops / god / altars, the safe read-to-ID routine, prompt auto-answering. The tactical
toolkit that wins **bearable** fights stays active: `retreat`, `position`,
`reach_choke`, `break_los`, `buff` (for bearable threats), `combat`, `stair_lure`.

## 3. Danger classifier — the new central gate

A single `_ap_danger()` predicate, evaluated before the copilot commits to an
autonomous action, returns a `<reason>` string or none. When it returns a reason the
control loop performs the handoff (section 1) instead of acting. Each trigger is an
individual toggle knob (default ON):

| Trigger | Condition | Knob |
|---|---|---|
| Hostile unique | any hostile unique in LOS | `AP_HANDOFF_UNIQUE` |
| Low HP | HP ≤ 40% of max (configurable %) | `AP_HANDOFF_HP_PCT` (default 40) |
| Tough pack | aggregate incoming-threat score (fight model) ≥ cutoff | `AP_HANDOFF_THREAT` |
| Nasty / out-of-depth foe | fight model rates a single foe a likely loss | `AP_HANDOFF_NASTY` |
| Status affliction | mesmerised / confused / paralysed / heavy-poison / petrifying | `AP_HANDOFF_STATUS` |
| Stuck / no-progress | the old stuck/busy-spin condition | `AP_HANDOFF_STUCK` |

**The stuck trigger replaces the suicide watchdog.** In copilot mode a stuck loop hands
control to the player rather than killing the character. (The suicide path may stay
available behind a knob for unattended/legacy runs, but is OFF by default now.)

**Demoted tactics.** The win-at-all-costs / rune-progress policies — `rune_rush`,
`hunt_unique` (pursue-to-death), `unique_reset`, cross-level pursuit, aggressive
Might/Haste spending on a unique — existed only to force solo progress. Their trigger
conditions (a hostile unique, a fight the model expects to lose) are now **danger →
handoff**. The code is kept behind toggles, not ripped out, but no longer fires
autonomously.

**Not handoffs** (keep current autonomous behavior): choice points (altars / shops /
god gifts / abilities / portal & branch entrances) and yes/no & menu prompts — the
auto-answerer keeps running.

## 4. HTML dashboard

A browser page the player opens alongside the game.

- **Data source:** the autopilot writes one structured **`state.json`** into the debug
  dir (`CRAWL_AP_DEBUG_DIR`) **on each handoff** and **on Ctrl-D** — not per-turn. It
  extends the existing `autopilot_dump_state` JSON content into a single
  machine-readable document with one top-level key per panel.
- **Serving:** a small Node static server bundled under `util/ap_tests/dashboard/`
  (e.g. `bunx http-server` or a tiny express script). The static HTML+JS page polls
  `state.json` (~5/s) and re-renders when it changes. No web server is embedded in C++
  (keeps the ~4s incremental `autopilot.cc` build).
- **v1 panels** (independent, each reads its own `state.json` key, easy to add more):
  1. **Handoff reason + state** — the trigger that paused us, current HP / status /
     threats, and the policy/decision dump (the existing `latest.txt` content).
  2. **Gear/skill projections** — the unified benefit-projection tables (Skills + the
     six armour slots + Weapon + Ring/Amulet) rendered as readable HTML tables:
     dieR / killR / score, with the `would train` / `would wear` / `would wield` marks.
  3. **Per-monster fight projection** — for each hostile in LOS, run the fight model:
     our DPR vs it, its incoming DPR vs us, turns-to-kill, win/lose verdict.
  4. **Branch spawn table** — monsters that can spawn at the current `branch:depth`
     with their spawn weights/chance. New data source: DCSS `mon-pick` / population
     tables (`mon-pick.cc`, branch population arrays). Optionally cross-referenced with
     panel 3's fight projection per spawnable monster.
  5. **Raw autopilot variables** — a debug panel dumping all internal autopilot state
     (config, nav-memory, caches, projection inputs) for inspection.

## 5. Docs / cleanup

- Rewrite `CLAUDE.md` around the copilot model: new goal, control loop, danger
  classifier, dashboard, new `AP_HANDOFF_*` knobs. Drop rune-rush framing from the goal.
  Keep build / run / keys sections.
- Test suite (`util/ap_tests/run_tests.py`, `collect_cases.py`, `cases.json`,
  `.checkpoints/`) stays legacy/unmaintained.

## Out of scope (v1)

- No auto-resume, no step-confirm mode.
- No SSE/WebSocket push (polling is fine since `state.json` only changes on handoff/Ctrl-D).
- No removal of the demoted tactic code (toggled off, not deleted).
- Choice-point / prompt handoffs (kept autonomous).
