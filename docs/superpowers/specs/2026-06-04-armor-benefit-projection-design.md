# Armor-benefit projection + auto-fetch/equip — design

**Date:** 2026-06-04
**Status:** implemented, then revised (v2 below); live-tested seeds 1/3/7/11/17/… (summon verified).
**Builds on:** the skill-investment projection (2026-06-04-skill-investment-projection-design.md) —
reuses `_archetype()`, the `dieR`/`killR` survivability translation, and the cached debug-dump
section pattern. Also reuses the debug harness `autopilot_dump_state()` / `latest.txt`.

## v2 revision (supersedes the cross-level fetch + identified-only candidate set)

After the first cut, two changes (user-directed):

1. **Item-teleport instead of travel.** The cross-level fetch (`start_translevel_travel` +
   `_resolve_floor_pos`) is removed. `_policy_equip_armor` now **summons** the winning piece straight
   into inventory via `_ap_summon_item` — a deliberate game-logic HACK that fabricates the item from
   the stash-tracker's identified copy through `move_item_to_inv` (the acquirement primitive, zero
   turn cost), then equips it. No walking. After equipping all winners it **drops every unequipped
   armour spare** (`drop_item` → `ISFLAG_DROPPED`, so autopickup/greedy-explore don't re-grab),
   keeping the pack to equipped gear only; anything needed later is re-summoned. Known limitation: the
   physical original on an unvisited level remains → a benign world duplicate (table dedup hides it).
   This is the only intentional state mutation in the autopilot; documented in CLAUDE.md.
2. **Unidentified pieces shown (info-only).** The candidate set now also lists floor pieces whose
   enchant/ego is unknown, scored by base type at +0/no-ego — but they are **never auto-summoned**
   (hidden stats would let them perpetually re-win and thrash + duplicate); they're acquired normally
   on explore, which IDs them. Only **identified** candidates are actionable winners. Each occupied
   slot also gets a `[worn]` baseline row. Stale-winner re-summon is prevented by an "already-worn"
   guard + a cache refresh after every equip/drop. `AP_ARM_MIN_GAIN` is dropped (summon is instant;
   any positive-gain identified winner is taken).

The sections below describe the original v1 design; where they say "travel to fetch" / "identified
only", read the v2 rules above.

## Purpose

Three linked pieces, modelled on the skill system:

1. **Armor-benefit projection inspector (always-on, read-only).** For every armour slot, enumerate
   the realistic candidate pieces *the bot already knows exist anywhere in the dungeon*, project
   what equipping each would do to our defences (AC/EV/SH/HP → `dieR`/`killR` vs the depth
   archetype, plus resists), pick a per-slot winner, and render it as `-- ARMOR BENEFIT PROJECTION`
   in the debug dump. Mirrors the `-- SKILL BENEFIT PROJECTION` table.
2. **Auto-fetch + equip (ON by default; `AP_NO_ARMOR_PROJ` disables the *acting*, keeps the table).**
   When safe, walk to the winning piece (even on another level) and equip it.
3. **Cache both projections.** The armor table is recomputed only on real triggers (below) and
   cached between; the dump prints the cached string. The **skill** table is moved to the same
   cached model (today it re-projects every allowed skill on every dump).

The projection math is shared with skills where possible: `_archetype()` is the same yardstick;
`dieR`/`killR` come from the same survivability translation.

## Background / constraints (verified against the live code)

- **Projection method = analytical delta, NO equipment mutation** (chosen over real temp-equip /
  pointer-swap). Equipping for real (`equip_item`/`unequip_item`) fires messages + brand effects and
  risks state corruption; pointer-swapping the worn slot depends on fragile AC/EV cache hooks.
  Instead we compute the projected stat from formula deltas, exactly the way the existing
  `_armour_score` (autopilot.cc:2450) already does for AC:
  - **AC (centi-AC, ×100):** `projAC = curAC − base_ac_from(worn, 100) + base_ac_from(cand, 100)
    + 100·cand.plus + brandAC`. `player::base_ac_from(it,100)` (player.cc) returns the **base**,
    Armour-skill-scaled worn AC and **excludes** the `+N` enchant — verified — so the flat
    `100·plus` term adds enchantment, and `brandAC` covers AC-granting egos (e.g. steam/etc.).
    `curAC = you.armour_class_scaled(100)`.
  - **EV:** body armour is the only slot that moves EV (via encumbrance). Project by recomputing the
    body-armour penalty from the candidate's `PARM_EVASION`/encumbrance using the existing penalty
    helpers (`unadjusted_body_armour_penalty` / `adjusted_body_armour_penalty`, player.cc) against
    the candidate's ER, and applying the delta to `you.evasion_scaled(100)`. Aux/offhand slots →
    no EV change.
  - **SH:** only the offhand slot moves SH. Project `player_shield_class(100, false)` delta from the
    candidate shield's base SH + `100·plus` (Shields-skill scaling already lives in the getter; for
    the projection we reuse the same base-SH formula `_policy_*`/`_player_block_chance` rely on).
  - **HP:** unchanged by armour → `hp_cur == hp_proj` always (kept in the struct for table symmetry).
  - **Resists:** read via the same helpers `_armour_score` uses — `get_armour_res_fire/cold/elec(it,id)`,
    `get_armour_res_poison(it,id)`. Compared against what the *currently-worn* piece in that slot
    already grants, to credit only **net-new** resist.
- **`dieR`/`killR`** come from the skill system's `_read_skill_stats`-style translation vs
  `_archetype()`: `dieR = HP / archetype_incoming_dpr(projAC, projEV, projSH)`,
  `killR = archetype.hp / our_dpr`. Since armour never changes our melee DPR, **`killR` is identical
  cur vs proj** for a MiFi and shows `-`; the armor score is effectively the survival term + resist
  credit. This is expected and documented in the table header.
- **Known-item enumeration:** `ST_ItemIterator` (stash.h:292, `extern StashTracker StashTrack`) walks
  every stashed item on every visited level and exposes `.shop()` (non-null ⇒ in a shop). We also
  scan `you.inv` and the currently-worn pieces. Travel to a floor item uses
  `start_translevel_travel(const level_pos&)` / `start_travel(const coord_def&)` (travel.h).

## Candidate set

For each armour **slot** in {body, helmet/hat, cloak, gloves, boots, offhand}:

1. **Gather** every `OBJ_ARMOUR` item that is: **identified**, `can_equip_item(it)` true, and maps
   (`get_armour_slot`) to this slot. Sources: `ST_ItemIterator` (skip any with `.shop()` set),
   `you.inv`, and the currently-worn piece (always included as the baseline).
2. **Dedup** within the slot by key, keeping the highest `plus` per key:
   - **Artefact** (randart/unrandart) → unique key per item (every artefact listed).
   - **Branded** (ego ≠ `SPARM_NORMAL`, non-artefact) → key = `(sub_type, ego)`.
   - **Plain** (no ego, non-artefact) → key = `sub_type`.
   This yields the user's rule: one "robe +2" beats the pile of +0/+1 robes, while an ego robe or an
   artefact robe is its own entry.
3. The slot's **baseline** for deltas is the currently-worn piece (or "nothing" → 0 AC/SH).

## Scoring

`score = AP_ARM_SURVIVE · (dieR_proj − dieR_cur) + AP_ARM_RESIST · net_new_resist_points`

- `dieR_*` as above (the survival term; killR term is ~0 for armour so omitted from the score).
- `net_new_resist_points` = sum over {rF, rC, rElec, rPois} of `max(0, cand_pips − worn_pips)` in that
  slot, so a fire-brand robe that grants rF we don't already have scores a credit; swapping a piece
  that already gave rF for an equal one credits 0.
- Weights env-tunable: `AP_ARM_SURVIVE` (default 1.0), `AP_ARM_RESIST` (default 0.5 "rounds" per pip).
- **Winner per slot** = highest score; ties broken by higher `dieR_proj` then higher raw AC.

## Output (dump section, cached)

Appended right after the skill table in `autopilot_dump_state()`:

```
-- ARMOR BENEFIT PROJECTION (yardstick: orc warrior [HP28 AC0 EV10]; w_survive/w_resist=1/0.5) --
body armour   (worn: ring mail +0)
 - plate armour +0       AC 7->12  EV 9->6   dieR 3.1->3.8  score +0.70  <- would equip
 - robe of fire res +1   AC 7->8   EV 9->9   dieR 3.1->3.2  rF+  score +0.45
offhand   (worn: buckler +0)
 - kite shield +1        SH 5->9   dieR 3.1->3.9  score +0.80  <- would equip
gloves
 - (none known)
...
```

- One block per slot, in a fixed order. Worn piece named in the slot header.
- Each candidate line shows only the columns that move for that slot (AC/EV for body; SH for offhand;
  AC for the rest) plus resist flags and the score; the per-slot winner is marked `<- would equip`.
- A slot with no known candidates prints `(none known)`.

## Triggers + caching

A module-static cache holds: the rendered table `string`, the winner `item_def` identity per slot
(slot, level_pos or inv index, item signature — enough to navigate + equip), and the compute stamp.

Recompute when **any** of:
- **Branch change** — `level_id::current().branch` differs from the last compute.
- **Newly-seen identified armour** — a cheap per-turn signature over known identified armour
  (count + XOR/sum of per-item identity hashes from `ST_ItemIterator` + `you.inv`); recompute when it
  changes. This is the "new piece comes into view" trigger.
- **Turn cadence** — every `AP_ARM_RECONSIDER_TURNS` (default 200) game turns, as a safety net.

The dump prints the cached string every step (no recompute on dump). Recompute is invoked from the
same once-per-turn point in `_decide()` that hosts `_maybe_switch_skill()`.

**Skill table also cached:** `_maybe_switch_skill()` already runs on a cadence/weapon-hash trigger;
extend it to also render + store the skill table string. `_append_skill_projection()` becomes a
print of the cached string (first call populates the cache if empty). No behavioural change to
training, only to when the string is built.

## Auto-fetch + equip — `_policy_equip_armor`

Replaces the **body-armour and aux-slot loops** of `_policy_gear` (autopilot.cc:2526). The weapon
loop and jewellery loop of `_policy_gear` stay. Inserted at the same point in the `_decide()` order
that `_policy_gear` occupies today.

Behaviour (skipped entirely if `AP_NO_ARMOR_PROJ`):
- Gate: only when **safe** (`!_nearest_hostile()`), per the chosen "whenever safe" policy — may fire
  mid-explore; explore resumes afterward.
- For each slot, take the cached winner. If winner is the worn piece → skip.
- Only act if the winner's **score gain ≥ `AP_ARM_MIN_GAIN`** (default small positive, e.g. 0.10) —
  prevents chasing a trivial upgrade across the dungeon.
- If the winner is in `you.inv` → `try_equip_item(*winner)` (the existing prompt-free swap path) →
  `CMD_NEXT_CMD`.
- Else the winner is a floor stash → `start_translevel_travel(winner_level_pos)` (or `start_travel`
  if same level) → `CMD_NEXT_CMD` (act-then-return, like the other travel policies). On arrival the
  item is autopicked up and the next `_policy_equip_armor` pass equips it from inventory.
- Process at most one slot per call (one equip/travel action per turn), highest-gain slot first.

## Env knobs

- `AP_NO_ARMOR_PROJ` — disable the auto-fetch/equip; the projection table still renders.
- `AP_ARM_SURVIVE` (1.0) / `AP_ARM_RESIST` (0.5) — score weights.
- `AP_ARM_MIN_GAIN` (0.10) — minimum winner score-gain to trigger a fetch/equip.
- `AP_ARM_RECONSIDER_TURNS` (200) — safety-net recompute cadence.

## Files touched

- **`crawl-ref/source/autopilot.cc`** — new candidate-enumeration + scoring + render + cache; new
  `_policy_equip_armor`; refactor `_policy_gear` (drop body/aux loops); cache the skill table;
  hook recompute next to `_maybe_switch_skill()`; call render in `autopilot_dump_state()`.
- No header / `command_type` / build-graph changes (keeps the ~4s incremental build).

## Out of scope (YAGNI)

- Jewellery (rings/amulets) — stays on the existing `_policy_gear` free-slot logic.
- Weapons — unchanged.
- Unidentified armour — not evaluated (identified-only, per decision).
- Spell-failure / caster encumbrance trade-offs — irrelevant to a MiFi; not modelled.
