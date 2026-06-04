# Skill-investment projection + auto-switcher — design

**Date:** 2026-06-04
**Status:** approved, ready for implementation plan
**Builds on:** the autopilot debug harness (2026-06-04-autopilot-debug-harness-design.md) —
reuses `autopilot_dump_state()` / `latest.txt`.

## Purpose

Two linked pieces:

1. **Skill-benefit projection inspector (always-on, read-only).** For the *current* character,
   show exactly what a fixed XP investment `N` would buy in each allowed skill — both the raw stat
   change (DPR/acc/HP/AC/EV/SH) and a **survivability translation** (rounds to kill / rounds to die
   vs a depth-appropriate enemy). Surfaced as a section in the existing debug dump (`latest.txt`)
   so a human can read real numbers and pick weights.
2. **Auto-switcher (ON by default; `AP_NO_AUTO_SKILLS` disables).** Put 100 % of training into ONE
   skill at a time; every `AP_SKILL_RECONSIDER_TURNS` (default 200) game turns, re-project all
   allowed skills, score each, and switch training to the highest-scoring skill.

The projection math is shared: one core computes each skill's projected stats + survivability;
the inspector formats them, the switcher scores them.

## Background / constraints (verified against the live code)

- **Use the REAL engine math, directly.** The engine exposes deterministic (RNG-free) variants of
  every quantity we need, so we do **not** reimplement formulas (earlier autopilot helpers like
  `_our_swing_damage` were hand-rolled only for the every-turn combat model's RNG-purity; the
  projection has no such constraint and should call the engine):
  - **Player damage:** `damage_rating(you.weapon(), &r)` (describe.cc:1432) — the engine's exact
    expected damage, built from `stat_modify_damage()`, `apply_weapon_skill(…, random=false)`,
    `apply_fighting_skill(…, random=false)` (fight.cc:1695–1718), plus slaying/ench. Reads
    `you.skill(...)` internally → responds to the skill override.
  - **Attack speed:** `you.melee_attack_delay().expected()` (player-act.cc:247; `random_var::expected()`
    is a pure weighted mean, random-var.cc) — includes the min-delay skill cap, brand, **and the
    shield delay-penalty** (so Shields' speed effect is captured for free).
  - **Defences:** `armour_class() const`, `evasion()`, `player_displayed_shield_class()`
    (`player_shield_class(random=false)`), `get_real_hp(true, false)` — all non-mutating.
  - **Accuracy pool (`acc`):** the player branch of `attack::calc_pre_roll_to_hit` —
    `15 + dex/2 + skill(FIGHTING) + skill(weapon) + weapon.plus + PWPN_HIT + slaying`. It lives
    inside the `attack` class (needs a target to call), so we use the autopilot's existing inline
    copy of that exact expression (a verified byte-for-byte copy, not an invention).
- **Projection = temporary skill override.** `player::skill(sk, …)` (player.cc) derives the level
  from `you.skill_points[sk]`. So "+N skill-points into `sk`" = temporarily set
  `you.skill_points[sk] += N` **and** `you.skills[sk]` to the projected integer level, call the real
  getter, restore both. No formula duplication.
- **`die_rounds` is an autopilot metric, not engine.** `die_rounds = you.hp / incoming_DPR`
  (autopilot.cc:643); `clear_rounds = target_HP / our_DPR` (642). `incoming_DPR` is the autopilot's
  `_total_incoming_dpr` (`_incoming_melee_dpr` + `_incoming_magic_dpr`, 489/536). We reuse the
  melee path against the curated archetype's **class data**.
- **N (constant).** `skill_exp_needed(lev, sk, sp) = _get_skill_cost_for(lev) × species_apt_factor(sk, sp)`
  (skills.cc:2545). N = the level-1→2 skill-point cost, computed once from a fixed reference
  (`skill_exp_needed(2, SK_FIGHTING, you.species) − skill_exp_needed(1, …)`), added uniformly. A
  fixed point-chunk means already-high skills show a smaller level gain — diminishing returns fall
  out naturally. Override via `AP_SKILL_PROJECT_XP`.
- **Training switch API.** `you.auto_training = false`; every `you.train[sk] = TRAINING_DISABLED`
  except the chosen skill = `TRAINING_ENABLED`; `reset_training()`. One enabled skill ⇒ 100 % of
  XP. No RNG consumed.
- **Suite-determinism note (USER DECISION: switcher ON by default).** Changing `you.train[]`
  re-forks the deterministic per-seed trajectory. The switcher is **ON by default** (intended live
  behaviour), so `run_tests.py` will NOT reproduce the old 9/12 — trajectories re-fork. Accepted:
  the goal is a better *live* bot. Record the post-change pass-rate as the **new baseline**.
  `AP_NO_AUTO_SKILLS` disables it (engine default auto-training) for a clean A/B. The **inspector**
  is read-only and only runs inside `autopilot_dump_state()` (debug key-press, hand-play) — it
  never affects any run.

## Out of scope

- The switcher supersedes the engine's auto-training and the old opt-in `AP_SKILLS` static focus
  (left in place, takes effect only under `AP_NO_AUTO_SKILLS`).
- No new weapon/armour/jewellery *equip* logic (`_policy_gear`, untouched).
- No magic/utility skills — the allowed set is the melee-survival skills below.
- Weights ship as **placeholders**; final tuning is the human's job after reading the inspector.

## Allowed skill set

Computed each reconsider (and each dump):

- `SK_FIGHTING`, `SK_DODGING`, `SK_ARMOUR` — always.
- **weapon skill** = `item_attack_skill(*you.weapon())`, else `SK_UNARMED_COMBAT`.
- `SK_SHIELDS` — only if a shield is equipped (`you.shield() != nullptr`).
- `is_useless_skill` skills dropped.

## Curated archetype yardstick

A small hand-curated table maps the current depth to ONE representative **non-unique melee**
monster (the user's choice — melee-only, used even mid-fight, deterministic):

```
absdepth band → monster_type   (illustrative; tuned in code)
D:1–3   → MONS_ORC
D:4–6   → MONS_ORC_WARRIOR
D:7–9   → MONS_OGRE
D:10–12 → MONS_TWO_HEADED_OGRE
Lair    → MONS_BLACK_BEAR
… (fallback: nearest band)
```

Why melee-only is principled, not a shortcut: AC/EV/SH are physical mitigation; the dangerous
caster output (smite/pain/poison) is the AC/EV-**ignoring** "unavoidable" bucket
(`_incoming_magic_dpr.unavoidable`), so defensive skills' payoff there is ≈0 regardless of training.
A melee yardstick measures exactly the dimension these skills operate in.

The archetype's stats come from **class data** (no live monster, no RNG): `get_monster_data(mt)`
→ `attack[]` (per-attack damage) + `AC` + `ev` + `speed`; HD via `mons_class_hit_dice(mt)`; its
average HP from the class hit-dice. A `_archetype_incoming_dpr()` adapts `_incoming_melee_dpr`'s
math to these class fields (to-hit via `mon_to_hit_base(HD, fighter)` vs our EV, damage via
`_post_ac` vs our AC, × `speed/10`) **and multiplies by `(1 − block_chance)`** so Shields' block
shows up in `dieR` — `block_chance` from the engine's deterministic shield estimator (fight.cc,
`player_shield_class`/`shield_bonus` vs the archetype's `15 + to_hit/2` bypass). Our own
kill-side DPR (`killR = archetype_HP / our_DPR`) uses `damage_rating` × `10/melee_attack_delay().expected()`
post the archetype's AC — and since `melee_attack_delay` includes the shield delay-penalty,
training Shields lowers `killR` too.

## Component 1 — projection core

```
struct skill_benefit {
    skill_type sk;
    double cur_level, proj_level;        // you.skill(sk,10,true)/10
    // raw stats (engine getters), baseline → projected:
    double dpr_cur, dpr_proj;            // damage_rating × 10/attack_delay().expected()
    int    acc_cur, acc_proj;            // to-hit pool
    int    hp_cur,  hp_proj;             // get_real_hp(true,false)
    int    ac_cur,  ac_proj, ev_cur, ev_proj, sh_cur, sh_proj;
    // survivability vs the curated archetype, baseline → projected:
    double die_cur, die_proj;            // your_HP / archetype_incoming_DPR (SH reduces incoming via block)
    double kill_cur, kill_proj;          // archetype_HP / your_DPR (SH speeds swings via reduced delay penalty)
};
static skill_benefit _project_skill(skill_type sk, unsigned int N);
static vector<skill_benefit> _project_all_skills();
```

`_project_skill` saves `you.skill_points[sk]` + `you.skills[sk]`, sets the projected values,
recomputes the raw stats (real engine getters) and the two survivability numbers (vs the archetype),
restores both, and returns baseline + projected. Baselines are read once with no override.

## Component 2 — inspector (dump section)

Appended to `autopilot_dump_state()` (latest.txt + a compact JSONL field). Always shown; computes
the score with the active weights and marks two things:

- **`NOW`** — the skill currently trained (the single 100 %-focus skill; if `you.auto_training` is
  on, the highest-`you.train[]` skill). Makes the live focus visible.
- **`*` … `<- would train`** — the highest-scoring skill the switcher would pick next reconsider.
  `NOW`≠`*` ⇒ a switch is pending at the next boundary.

```
-- SKILL BENEFIT PROJECTION (+<N> skp ≈ L1→L2; w_survive/w_kill = 1/1) --
   yardstick: D:5 orc warrior  [HP 35, AC 4, EV 5, dmg ~9/hit, spd 10]   (training: 100% ONE skill)
skill         lvl→proj   DPR        acc    HP     AC    EV    SH   | dieR        killR       score
Axes  NOW     8.3→9.1    12.4→13.8  61→63  -      -     -     -    | 6.7→6.7     2.3→2.1     0.20
Fighting      6.0→7.2    12.4→12.9  61→64  61→66  -     -     -    | 6.7→7.3     2.3→2.2     0.70
Armour    *   4.1→5.4    -          -      -      18→20 -     -    | 6.7→7.5     -           0.80   <- would train
Dodging       3.2→4.6    -          -      -      -     11→13 -    | 6.7→7.2     -           0.50
Shields       2.0→3.5    -          -      -      -     -     5→7  | 6.7→7.0     2.3→2.2     0.45
```

`-` = unchanged from baseline. The **yardstick line** names the archetype being scored against and
its key stats. `dieR` (rounds you survive it) and `killR` (rounds to kill it) are the comparable
currency. **Shields moves both columns:** dieR via shield-block, killR via the reduced attack-delay
penalty (training Shields speeds your swings). Header echoes N and the active weights.

## Component 3 — auto-switcher (ON by default; `AP_NO_AUTO_SKILLS` disables)

Runs once per game turn near the top of `_decide()`, reconsidering only when due:

- Reconsider when `you.num_turns − last_reconsider ≥ AP_SKILL_RECONSIDER_TURNS` (default 200),
  OR the allowed set changed (weapon/shield swap), OR first decision after load.
- On reconsider: `_project_all_skills()` → score each → pick max → if different from the current
  trained skill, switch training and set `last_reconsider`.
- **Score (two comparable knobs — the survivability work collapses the six raw-stat weights into
  this):**
  ```
  score = AP_SKW_SURVIVE · Δdie_rounds  +  AP_SKW_KILL · (−Δkill_rounds)
  ```
  where Δ = projected − baseline vs the curated archetype. Defaults `AP_SKW_SURVIVE=1.0`,
  `AP_SKW_KILL=1.0` (placeholders). AC/EV/HP and Shields-block auto-weight by their real survival
  contribution (Δdie_rounds); weapon skill feeds Δkill_rounds; Fighting and Shields feed both
  (Fighting: HP + damage; Shields: block + reduced attack-delay penalty).
- No persistence: training lives in the save; first decision after load reconsiders and
  re-asserts deterministically.

## Error handling / safety

- Projection always restores `you.skill_points[sk]` + `you.skills[sk]` (save/restore, even on early
  return). Guard `you.on_current_level`; no-op pre-game; skip `is_useless_skill`.
- All raw-stat getters are const/non-mutating; `player_shield_class` uses `random=false`;
  `attack_delay().expected()` and `damage_rating` are RNG-free ⇒ the inspector cannot perturb state
  or RNG. The archetype model reads class data only (no live monster, no `mons_attack_spec` roll).
- Switcher writes only `you.train[]` + `you.auto_training` + `reset_training()` (no RNG); the
  behavioural fork is intended (default-on; `AP_NO_AUTO_SKILLS` reverts to engine training).
- Divide-by-zero guards: `die_rounds`/`clear_rounds` clamp at a large finite value when the
  denominator (incoming or our DPR) is ~0.

## Testing

- **Inspector:** hand-play (tmux/manual), Ctrl-V/Ctrl-D; confirm the section renders for all allowed
  skills with sane raw + rounds numbers; verify `you.skill_points`/`you.skills` are byte-identical
  before vs after a dump (projection fully restores).
- **Engine-parity spot-check:** the projected baseline DPR/AC/EV/SH/HP/acc equal what the in-game
  character screen / weapon description shows for the current character (they use the same engine
  calls).
- **New baseline (switcher ON):** run `run_tests.py`; record the pass-rate as the new baseline (not
  vs the old 9/12). Also run `AP_NO_AUTO_SKILLS` and report both numbers (effect measured, not
  assumed).
- **Switcher behaviour:** training concentrates on one skill at 100 %, switches at the
  `AP_SKILL_RECONSIDER_TURNS` boundary, and the dump's `NOW` matches actual `you.train[]` focus
  while `*` matches the top score.

## File touch list

- `crawl-ref/source/autopilot.cc` — curated archetype table + `_archetype_incoming_dpr`;
  `_project_skill` / `_project_all_skills` (real engine getters); N + weight helpers; the dump
  section in `autopilot_dump_state()`; the default-on reconsider/switch block in `_decide()`.
- `CLAUDE.md` — document the projection dump section, the default-on switcher, and the knobs
  (`AP_NO_AUTO_SKILLS`, `AP_SKW_SURVIVE`, `AP_SKW_KILL`, `AP_SKILL_RECONSIDER_TURNS`,
  `AP_SKILL_PROJECT_XP`).
- No new keybinding (reuses the existing dump).
