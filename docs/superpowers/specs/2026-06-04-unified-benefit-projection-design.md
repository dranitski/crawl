# Unified benefit-projection system (skills + armour + weapons + jewellery) — design

**Date:** 2026-06-04
**Status:** draft for review
**Builds on / supersedes parts of:** `2026-06-04-skill-investment-projection-design.md` and
`2026-06-04-armor-benefit-projection-design.md`. Keeps their math (`_archetype()`, dieR/killR,
content-swap projection, item-teleport) but refactors the four gear/skill systems onto ONE pipeline.

## Goals (this change)

1. **Ctrl-D forces a fresh recompute** of every projection (skills + all gear), then dumps. (Today
   Ctrl-D prints the cached tables.)
2. **Less noisy tables:**
   - Skills: drop the `NOW` marker (the table is rendered *after* the switcher runs, so NOW always
     equals the winner) — keep only `<- would train`. Drop the `[HP.. AC.. EV.. spd..] (100% ONE
     skill; NOW=focus)` yardstick/legend line.
   - Armour: drop its own yardstick line (one shared yardstick line at the very top covers all
     tables). Drop the `[worn]` tag — mark the winning row with `<- would wear` instead (same style
     as skills). Fix the columns to an aligned, headered layout.
3. **True-move materialize (no duplicates).** "Summon" must *remove the item from wherever it is in
   the dungeon* and place it in inventory, at **zero turn cost** — never fabricate a copy. Critical
   for rings.
4. **Unify the routine.** The same *drop → check-benefit → render-table → materialize/equip* pipeline
   that drives skills + armour now also drives **weapons, jewellery, and shields** (shield = the
   offhand armour slot, already covered). One shared scorer, renderer, cache, and act-policy; per-
   domain specialisation only where the projection or the action genuinely differs.

## Shared pipeline

Every system is an instance of the same five-stage pipeline over a **domain** (a group of mutually-
exclusive choices rendered as one table with one winner):

```
candidates  ->  project each (stat vector vs archetype)  ->  score  ->  render row + pick winner  ->  act
```

- **Domains:** `Skills`, `Body`, `Offhand` (shield), `Helmet`, `Gloves`, `Boots`, `Cloak`,
  `Weapon`, `Ring`, `Amulet`. (Armour slots + weapon + the two jewellery slot-types.)
- **Stat vector** (shared struct `proj_stats`): `ac, ev, sh, hp, dpr, dieR, killR` + `arm_res` resist
  pips. Computed for the current state and the projected state.
- **dieR / killR** (shared, unchanged): `dieR = HP / archetype_incoming_dpr(ac,ev,sh)`,
  `killR = archetype.hp / our_dpr(ac=arch.ac, ev=arch.ev)`. The defence-parameterised
  `_archetype_incoming_dpr_def` and `_our_dpr_vs` already exist.
- **Score** (shared): `w_survive·(dieR_proj−dieR_cur) + w_kill·(killR_cur−killR_proj)
  + w_resist·net_new_resist`. Defaults `w_survive=1, w_kill=20, w_resist=0.5` (the existing skill /
  armour weights reconciled). Env overrides `AP_W_SURVIVE / AP_W_KILL / AP_W_RESIST`; the existing
  `AP_SKW_*` / `AP_ARM_*` knobs are folded into these (kept as aliases for back-compat).
  - Armour-only domains: ΔkillR ≈ 0 (armour doesn't change melee DPR) → score is survival+resist.
  - Weapon domain: ΔdieR ≈ 0 for one-handers → score is the kill term; a two-hander's shield loss is
    folded in analytically (see Risks).
  - Jewellery domain: scored by the `_jewellery_score` HEURISTIC, not dieR/killR (see below).
- **Projecting a candidate** = produce the projected `proj_stats`. Two mechanisms:
  - **Skill candidate:** inject `N` skill-points into the skill, recompute getters, restore
    (`_project_skill`, unchanged).
  - **Item candidate:** make the candidate the equipped item and recompute getters, restore:
    - *Occupied slot* (body / offhand / weapon / an occupied ring): **content-swap** the worn
      item_def in place, read getters, restore (exact, zero side-effects — the proven armour path).
    - *Empty armour aux slot*: analytic AC delta (existing).
  - **NO temp-equip / NO equipment mutation.** (Earlier drafts considered a temporary equip for empty
    ring slots — rejected.) **Jewellery is NOT projected via dieR/killR**: ring/amulet stat effects
    (str/dex/slaying) are cached in `you.stat[]` at equip time, so the content-swap can't see them and
    the only honest options were analytic-replication or temp-equip. Instead jewellery is scored by
    the existing `_jewellery_score` heuristic (slaying/protection/EV/str/resist) and run through the
    same enumerate→render→materialise→drop pipeline. So jewellery rows show a heuristic score column
    rather than dieR/killR; armour + weapon keep the exact dieR/killR projection.

## Candidate enumeration (shared)

`_all_known_items()` (already added) returns inventory + the whole-dungeon stash search
(`StashTrack.get_matching_stashes`, the Ctrl-F ".." query). Per domain, filter by base type / slot,
then **dedup**:
- Skills: the allowed skill set (unchanged).
- Armour/jewellery: artefacts each; else one per `(sub_type, ego)` keeping highest enchant; identified
  supersedes unidentified-same-subtype. (Existing armour rule, reused for jewellery.)
- Weapons: artefacts each; else one per `(sub_type, brand)` keeping highest enchant.
- **Unidentified** floor pieces are shown INFO-ONLY (assume +0/no-ego/no-brand) and never auto-acted
  on (their hidden stats would perpetually re-win and thrash). Acquired normally on explore.

## Acting (shared, gear domains)

When safe (`!_nearest_hostile()`), once per decision, highest-gain domain first:

1. **Equip the winner** if not already worn/wielded:
   - Already in pack (unequipped) → `try_equip_item` (armour/weapon) or equip into slot.
   - **Jewellery full-swap:** if both relevant slots are full and the winner beats the weaker worn
     piece, `unequip_item(worn, skip_effects=false)` (non-blocking) then equip the winner.
   - Not held → **materialize** it (true move, below) then equip.
2. **Drop one unequipped spare** for that domain (armour/weapon/jewellery) — `drop_item`
   (`ISFLAG_DROPPED` ⇒ not re-grabbed). Pack converges to equipped gear only; re-materialise on
   demand. (Weapons: keep the wielded one; jewellery: keep worn.)

After any equip/drop, the domain's cache is refreshed so a just-equipped winner isn't re-acted-on
from a stale entry (existing guard).

Skill domain "acts" by setting 100% training to the winner (unchanged).

## True-move materialize (`_ap_take_item`) — replaces the fabricating `_ap_summon_item`

Goal: place the winning known item in inventory **and remove the physical original**, zero turn cost,
no duplicate.

```
int _ap_take_item(const item_def &known, const level_pos &where):
    removed = false
    strip = lambda:
        for o in item-stack at where.pos (env.igrid / env.item links):
            if _same_piece(env.item[o], known): destroy_item(env.item[o], true); removed = true; break
        StashTrack.update_stash(where.pos)          # refresh tracker for that tile
    if where.id == level_id::current(): strip()
    else: { level_excursion le; le.go_to(where.id); strip(); }   # in-memory, no turn cost
    if not removed: return -1                        # stale record -> abort (NEVER fabricate)
    gift = known; gift.pos = you.pos(); gift.link = NON_ITEM; identify_item(gift)
    if not move_item_to_inv(gift, quiet): return -1  # zero-turn item_def& overload
    return inv index of the added piece
```

- **No duplicate ever:** we add to inventory *only if* we removed the physical original. If the stash
  record is stale (item gone), we abort and the tracker is refreshed.
- **Cross-level** uses `level_excursion` (the engine's in-memory remote-level mechanism, already used
  by god-companions / shopping / the stash search). No player movement, no turn cost. The excursion
  destructor saves the modified remote level and returns us home.
- Requires the winner's `level_pos` (level + coord). Re-introduce a light resolver from the stash
  search results (we already run the whole-dungeon search; capture each kept candidate's `pos`).
- **New engine API:** none strictly required (all primitives exist + are public). If a clean
  single-tile helper is wanted, add `bool take_floor_item(const level_pos&, const item_def& match,
  item_def& out)` in items.cc — optional; the autopilot-side helper above suffices.

## Table format (shared renderer)

One header line at the very top (the shared yardstick), then one block per domain:

```
-- BENEFIT PROJECTION (yardstick: orc warrior [HP28 AC0 EV13]; w_surv/kill/res = 1/20/0.5) --

SKILLS
  option            AC    EV   SH   HP    DPR    dieR         killR        score
  Fighting 4.5->4.9  -     -    -   53->55 17.0   20.2->21.0   2.9          +1.18  <- would train
  Axes 6.1->6.4      ...
ARMOUR / Body  (worn: +0 chain mail)
  option            AC      EV     SH   dieR         score
  +0 chain mail      9       8      4   32.7          0.00  <- would wear
  +0 scale mail      9->7    8->9   -   32.7->27.7   -5.05
  +0 plate [D:3]     9->13   8->5   -   32.7->39.1   +6.40   (un-IDed rows: "scale mail [D:2, unid]")
WEAPON  (wielded: +0 war axe)
  option            DPR     acc   SH   killR        score
  +0 war axe         17.0    ...        2.9          0.00  <- would wield
  +0 broad axe [D:2] 19.1    ...        2.6          +6.x
JEWELLERY / Ring  (worn: ring of strength +3 / <empty>)
  option            AC   EV   HP   DPR   dieR        killR       score
  ring of str +3     ...
  ring of str +5[D:1]...                                                   +x.x  <- would wear
```

- **Aligned columns + a header row per block.** Each block shows only the columns that move for that
  domain (armour: AC/EV/SH/dieR; weapon: DPR/acc/killR; jewellery: AC/EV/HP/DPR/dieR/killR; skills:
  the full set). `cur->proj` where it changes, `-` where unchanged.
- Winner row marked `<- would train` / `would wear` / `would wield`. **No `NOW`, no `[worn]` tag, no
  per-table yardstick/legend.** The slot/weapon header shows what's currently equipped.
- A `[known: N id + M unid]` diagnostic stays on the top line.
- Cached string per domain; the dump concatenates them (function `autopilot_dump_state`).

## Triggers, caching, Ctrl-D

- Recompute a domain on: branch change, a cheap per-turn change-signature flip (gear: current-level
  stash count + inventory identity hash; skills: weapon/shield hash + cadence), the
  `AP_*_RECONSIDER_TURNS` cadence, and after the domain acts.
- **Ctrl-D (`autopilot_dump_state` path):** force-recompute ALL domains before rendering. Implement a
  `autopilot_recompute_projections(bool force)` that the Ctrl-D handler calls with `force=true`
  (bypasses the change-signature/cadence gates), then dumps. The per-turn `_decide` path calls it with
  `force=false`.

## Files touched

- `crawl-ref/source/autopilot.cc` — the refactor: shared `proj_stats` + scorer + renderer +
  per-domain config; `_ap_take_item` (replaces `_ap_summon_item`); weapon + jewellery domains;
  `_policy_equip_gear` generalises `_policy_equip_armor`; `autopilot_recompute_projections(force)`.
- `crawl-ref/source/main.cc` — Ctrl-D calls `autopilot_recompute_projections(true)` before dump.
- `crawl-ref/source/autopilot.h` — declare `autopilot_recompute_projections`.
- (Optional) `items.cc/.h` — a `take_floor_item` helper if we prefer the move logic in the engine.
- `CLAUDE.md` — update the armour/skill bullets → one "benefit projection" system; note true-move
  (level_excursion) replaces the fabricate-copy hack (duplicates eliminated); weapons/jewellery added.

## Risks / open points

- **NO equipment mutation at all.** All projection is read-only: occupied slots use the proven
  in-place content-swap (read getters, restore), empty armour slots use analytic deltas, and
  jewellery uses the `_jewellery_score` heuristic (no projection). Temp-equip is explicitly rejected.
- **`level_excursion` during autopilot** (the cross-level true-move): confirm it's safe headless and
  that `destroy_item` on a remote floor item persists across the excursion (god-companions/shopping
  rely on remote mutation, so expected). The **abort-if-not-removed** rule (only add to inventory once
  the physical original is gone) guarantees zero duplication even if something is off.
- **Two-handers** (any-weapon scope) drop the shield, but the content-swap of the weapon item alone
  does NOT unequip the shield, so SH/EV loss isn't captured automatically. Handle analytically: when
  the candidate is two-handed and an offhand is worn, project SH≈0 and add the shield's EV penalty
  back (EV improves), then recompute dieR; on ACT, `unequip_item` the offhand (non-blocking) before
  wielding. (If this proves fiddly, fall back to one-handed-only weapons — the proven path.)
- **Weapon skill**: projecting an untrained weapon type uses our (likely 0) skill in it, so off-skill
  weapons score poorly unless clearly better — acceptable; no skill-switch coupling this round.
- **Jewellery rings have two slots:** free slot → additive fill (gain = candidate heuristic); both
  full → swap out the weakest-scoring worn ring (gain = candidate − weakest worn). Amulet is single.
```
