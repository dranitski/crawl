# Skill-investment projection + auto-switcher — design

**Date:** 2026-06-04
**Status:** approved, ready for implementation plan
**Builds on:** the autopilot debug harness (2026-06-04-autopilot-debug-harness-design.md) —
reuses `autopilot_dump_state()` / `latest.txt`.

## Purpose

Two linked pieces:

1. **Skill-benefit projection inspector (always-on, read-only).** For the *current* character,
   show exactly what concrete stat benefit a fixed XP investment `N` would buy in each allowed
   skill — so a human can read the real numbers and choose weights. Surfaced as a section in the
   existing debug dump (`latest.txt`).
2. **Auto-switcher (ON by default; `AP_NO_AUTO_SKILLS` disables).** Put 100 % of training into ONE skill at a time; every
   `AP_SKILL_RECONSIDER_TURNS` (default 200) game turns, re-project all allowed skills, score
   each via tunable weights, and switch training to the highest-scoring skill.

The projection math is shared by both: one core computes the per-skill stat deltas; the inspector
formats them, the switcher scores them.

## Background / constraints (verified against the live code)

- **Projection is a temporary skill override.** `player::skill(sk, scale, real, temp)`
  (player.cc) derives the level from `you.skill_points[sk]` (re-deriving via
  `calc_skill_level_change`). So "what if +N skill-points into `sk`" = temporarily set
  `you.skill_points[sk] += N` **and** `you.skills[sk]` to the projected integer level, recompute
  the derived stat through the *real* game function, then restore both. No formula duplication.
- **Derived-stat getters are non-mutating** → safe to call under the override:
  `armour_class() const`, `evasion()`, `player_displayed_shield_class()` (calls
  `player_shield_class(random=false)` → deterministic), `get_real_hp(trans, drained)` (returns a
  value, does not write `you.hp_max`; use `get_real_hp(true, false)`).
- **Offense math is already monster-free and deterministic** in autopilot.cc:
  `_our_swing_damage()` (403) and `_our_swings_per_round()` (418) read `you.skill(weapon_sk)` and
  `you.skill(SK_FIGHTING)`; raw DPR = swing × spr. The accuracy term is the monster-free `to_land`
  part of `_our_hit_chance()` (434): `15 + dex/2 + skill(FIGHTING) + skill(weapon) + plus + PWPN_HIT`.
  No yardstick monster is needed for a benefit *display*.
- **N (constant).** `skill_exp_needed(lev, sk, sp) = _get_skill_cost_for(lev) × species_apt_factor(sk, sp)`
  (skills.cc:2545). N = the level-1→2 skill-point cost, computed once from a fixed reference
  (`skill_exp_needed(2, SK_FIGHTING, you.species) − skill_exp_needed(1, …)`), and added uniformly
  to each candidate. A fixed point-chunk means already-high skills show a smaller level gain for
  the same investment — diminishing returns fall out naturally. Tunable via `AP_SKILL_PROJECT_XP`
  (overrides the computed N).
- **Training switch API.** `you.auto_training = false`; set every `you.train[sk] =
  TRAINING_DISABLED` except the chosen skill = `TRAINING_ENABLED`; `reset_training()`. With a
  single enabled skill it receives 100 % of XP. No RNG consumed.
- **Suite-determinism note (USER DECISION: switcher ON by default).** Changing `you.train[]`
  re-forks the deterministic per-seed trajectory. The auto-switcher is **ON by default** — it is
  intended live behaviour, not a debug toggle — so `run_tests.py` will NOT reproduce the old
  9/12; the trajectories re-fork (some cases may flip either way). This is accepted: the goal is a
  better *live* bot, and the frozen checkpoints were collected under an older binary anyway. We
  record the post-change pass-rate as the **new baseline**, not a regression.
  - **`AP_NO_AUTO_SKILLS`** disables the switcher (engine default auto-training) for a clean A/B
    against the with-switcher path.
  - The **inspector** is read-only and runs only inside `autopilot_dump_state()` (debug key-press,
    hand-play only) — it never affects any run, default or test.

## Out of scope

- The switcher becomes the default training controller, superseding the engine's auto-training
  and the old opt-in `AP_SKILLS` static focus (which is left in place but takes effect only when
  the switcher is disabled via `AP_NO_AUTO_SKILLS`).
- No new weapon/armour/jewellery *equip* logic (that's `_policy_gear`, untouched).
- No magic/utility skills — the allowed set is melee-survival skills only (below).
- The weights ship as **placeholders**; tuning them to good values is the human's job after
  reading the inspector, and is explicitly a follow-up, not part of this spec's success criteria.

## Allowed skill set

Computed each reconsider (and each dump):

- `SK_FIGHTING` — always.
- `SK_DODGING` — always.
- `SK_ARMOUR` — always.
- **weapon skill** = `item_attack_skill(*you.weapon())` if a weapon is wielded, else
  `SK_UNARMED_COMBAT`.
- `SK_SHIELDS` — only if a shield is equipped (`you.shield() != nullptr`).

Skills that are useless for the species (`is_useless_skill`) are dropped.

## Component 1 — projection core

```
struct skill_benefit {
    skill_type sk;
    double cur_level, proj_level;   // you.skill(sk,10,true)/10 before/after
    double dpr_cur,  dpr_proj;      // raw pre-AC DPR
    int    acc_cur,  acc_proj;      // to_land accuracy points
    int    hp_cur,   hp_proj;       // get_real_hp(true,false)
    int    ac_cur,   ac_proj;
    int    ev_cur,   ev_proj;
    int    sh_cur,   sh_proj;
};
// Project +N skill-points into ONE skill; recompute the full stat vector; restore.
static skill_benefit _project_skill(skill_type sk, unsigned int N);
// All allowed skills.
static vector<skill_benefit> _project_all_skills();
```

`_project_skill` saves `you.skill_points[sk]` and `you.skills[sk]`, sets the projected values,
recomputes the six stats from the real getters + the autopilot DPR helpers, restores, and returns
both the baseline and projected numbers (every stat — a skill only moves some, the table shows the
ones that changed). Baseline stats are read once with no override.

## Component 2 — inspector (dump section)

Append to `autopilot_dump_state()` (latest.txt + a compact JSONL field). Always shown; uses the
default/placeholder weights to also display the score and mark the would-be winner, so the human
sees the decision even when the switcher is disabled (`AP_NO_AUTO_SKILLS`). **Two distinct markers:**

- **`NOW`** — the skill currently receiving training (the single 100 %-focused skill under manual
  training; if `you.auto_training` is still on, the skill with the highest `you.train[]` weight).
  This makes the live focus visible at a glance.
- **`*` … `<- would train`** — the highest-scoring skill the auto-switcher would pick on the next
  reconsider (with the active weights). When the switcher is enabled and settled, `NOW` and `*`
  coincide; a divergence means a switch is pending at the next 200-turn boundary.

```
-- SKILL BENEFIT PROJECTION (+<N> skp ≈ L1→L2; weights dpr/hp/ac/ev/sh/acc = ...) --
                         (training: 100% one skill at a time; NOW = current focus)
skill         lvl→proj    DPR          HP       AC     EV     SH    acc      score
Axes  NOW     8.3→9.1     12.4→13.8    -        -      -      -     61→63    18.2
Fighting  *   6.0→7.2     12.4→12.9    61→66    -      -      -     61→64    19.4   <- would train
Armour        4.1→5.4     -            -        18→20  -      -     -         6.0
Dodging       3.2→4.6     -            -        -      11→13  -     -         6.0
Shields       2.0→3.5     -            -        -      -      5→7   -         4.0   (shield equipped)
```

`-` where the stat is unchanged from baseline. The header echoes N and the active weights so the
human can correlate numbers → weights. (In the example, `NOW`≠`*` → the switcher would move focus
from Axes to Fighting at the next reconsider.)

## Component 3 — auto-switcher (ON by default; disable with `AP_NO_AUTO_SKILLS`)

Runs once per game turn near the top of `_decide()` (beside the existing skill block), but only
*reconsiders* when due:

- Reconsider when `you.num_turns - last_reconsider >= AP_SKILL_RECONSIDER_TURNS` (default 200),
  OR the allowed set changed (weapon/shield swap), OR on the first decision after load.
- On reconsider: `_project_all_skills()` → score each → pick max → if different from the current
  trained skill, switch training (`auto_training=false`, disable all, enable the winner,
  `reset_training()`). Record `last_reconsider = you.num_turns`.
- **Score** = `w_dpr·ΔDPR + w_acc·Δacc + w_hp·ΔHP + w_ac·ΔAC + w_ev·ΔEV + w_sh·ΔSH`
  where each Δ = proj − cur. Weights from env, placeholder defaults (clearly marked untuned):
  `AP_SKW_DPR=10`, `AP_SKW_HP=1`, `AP_SKW_AC=3`, `AP_SKW_EV=3`, `AP_SKW_SH=2`, `AP_SKW_ACC=1`.
- No persistence needed: training state lives in the save; on reload the first decision
  reconsiders and re-asserts the choice deterministically from current skills.

## Error handling / safety

- Projection always restores `you.skill_points[sk]` and `you.skills[sk]` (RAII-style save/restore;
  restore even on an early return). Guard with `you.on_current_level`; no-op pre-game.
- `is_useless_skill` skills skipped (avoids `you.skill()` returning 0 / div-by-zero in ratios).
- All getters used are const / non-mutating; `player_shield_class` called with `random=false`;
  the autopilot DPR helpers are already documented RNG-free. ⇒ the inspector cannot perturb state
  or RNG.
- Auto-switcher writes only `you.train[]` + `you.auto_training` and calls `reset_training()` (no
  RNG); behavioural fork is intended (default-on; `AP_NO_AUTO_SKILLS` reverts to engine training).

## Testing

- **Inspector:** hand-play (tmux/manual), press Ctrl-V/Ctrl-D, confirm the new section renders for
  all allowed skills with sane numbers; verify the projection restores (skills unchanged after the
  dump — print `you.skill_points` before/after in a one-off check).
- **New baseline (switcher ON by default):** run `run_tests.py` with the switcher on; record the
  resulting pass-rate as the new baseline (NOT compared against the old 9/12 — the switcher
  intentionally re-forks trajectories). Also run with `AP_NO_AUTO_SKILLS` for an A/B reference and
  report both numbers so the behavioural effect is measured, not assumed.
- **Switcher behaviour:** confirm training concentrates on a single skill at 100 %, switches at the
  `AP_SKILL_RECONSIDER_TURNS` boundary, and the dump's `NOW` marker matches the actual
  `you.train[]` focus while `*` matches the highest score.
- **Inspector isolation:** the dump path isn't hit headless, so the inspector cannot affect any
  run; verify by construction (it's only called from the debug keys).

## File touch list

- `crawl-ref/source/autopilot.cc` — `_project_skill` / `_project_all_skills`; weight + N helpers;
  the dump section in `autopilot_dump_state()`; the default-on reconsider/switch block in
  `_decide()` (disabled by `AP_NO_AUTO_SKILLS`).
- `CLAUDE.md` — document the projection dump section, the default-on switcher (`AP_NO_AUTO_SKILLS`), and the
  `AP_SKW_*` / `AP_SKILL_RECONSIDER_TURNS` / `AP_SKILL_PROJECT_XP` knobs.
- No new keybinding (reuses the existing dump).
