# Autopilot 7-fix design — consumables, scrolls, Jeremiah, stair-first explore, engagement tactics

Date: 2026-06-04. Branch: `auto-player`. Target file: `crawl-ref/source/autopilot.cc`
(plus one engine include). Reference bot for tactics: `../qw` (Lua).

## Goal

Fix seven live-play failures the human driver hit. All changes ship **default-ON** with an
`AP_NO_*` env off-switch each (matching `AP_NO_CHOKE`/`AP_NO_STAIRDANCE`), so they can be A/B'd by
hand. Determinism note: default-ON intentionally shifts deterministic seed baselines — accepted, per
the project's current hand-driven-tuning goal. Every new computation uses **RNG-free** engine reads
(`grid_distance`, `cell_see_cell`, `you.see_cell_no_trans`, `env.grid`, monster fields) so the fight
model stays pure.

The 7 issues:
1. Consumables wasted on non-threats.
2. Scroll identify/use routine is poor.
3. Jeremiah (butterfly-summoning unique) makes the bot wander and die.
4. Custom stair-first autoexplore + shout-and-wait on descend.
5. Let a non-reach melee enemy close so we strike first (don't be hit during approach).
6. Skip turns to let melee (non-ranged/non-caster/non-reach) enemies come, instead of ramming.
7. Vs a ranged/caster farther than a LOS-break tile, move to that tile and wait.

Issues 5 and 6 are the **same** tactic phrased twice (let the foe close the last step so we get the
first blow); they are implemented together.

---

## Group A — Harmless-monster awareness + Jeremiah (issue 3)

**Root cause** (verified): butterflies are `MONS_BUTTERFLY` — 1 HP, no attacks, `M_NO_THREAT`,
`M_NO_EXP_GAIN`, speed 25, **not** engine-firewood (not stationary). The autopilot filters hostiles
only by `!m->is_firewood()`, which is *false* for butterflies, so every hostile scan counts them
(`_nearest_hostile` 311, `_survey` 361, `_policy_combat` 2998, `_eval_fight` 659, `_mode_vs_summoner`
2187, `_policy_position` 2321, `_mode_reach_choke` 2263, stairdance 2649, standoff 5974). Jeremiah
(`MONS_JEREMIAH`, slow, HD8, priest w/ smite+blink, trident) passively summons 2 butterflies/turn
while it can see us (`mon-act.cc:2126`). Combat's summoner-first sort already targets Jeremiah, but
`_combat_step`'s greedy fallback refuses to step onto a tile held by a non-target monster
(`if (o != m) continue;`, 2973-2975), so a butterfly screen between us and Jeremiah freezes the
approach → combat yields → wander → death (morgue: seed 1, D:6, "Mangled by Jeremiah", 5346 turns).

**qw basis:** `Monster:is_harmless() = is_firewood() OR name=="butterfly"`; harmless monsters are
excluded from the enemy list and freely pathed/attacked through (`tab_function` treats a harmless-
occupied tile as walkable; the engine resolves the move into the 1-HP butterfly as a kill).

**Changes:**

A1. New helper near `_ranged_threat` (~338):
```cpp
static bool _ap_harmless(const monster *m)
{   // mirrors qw is_harmless: never a combat target / threat. Butterflies (Jeremiah's
    // stream) are 1-HP, no-attack, M_NO_THREAT but NOT engine-firewood, so name them.
    return !m || m->is_firewood() || m->type == MONS_BUTTERFLY;
}
```
Replace the `!m->is_firewood()` hostile filter with `!_ap_harmless(m)` at all hostile-scan sites
listed above. Off-switch: none needed (harmless filter is strictly correct); but gate the
butterfly clause on `!getenv("AP_NO_HARMLESS")` is unnecessary — keep it always-on (it only ever
*removes* a no-threat monster from consideration). When no butterflies are present `_ap_harmless ==
is_firewood`, so non-butterfly levels are unchanged.

A2. `_combat_step` (2943) ram-through-harmless: change the body-block to
`if (monster *o = monster_at(p)) if (o != m && !_ap_harmless(o)) continue;`. Keep the strict-closer
requirement. Now the greedy fallback may step onto a butterfly tile (the engine kills the 1-HP
butterfly, opening the path to Jeremiah next turn).

A3. `_policy_buff` (2698): quaff **POT_MIGHT** before engaging a hostile unique. Add
`_hostile_unique_near(int r)` (non-harmless hostile within `r` with `mons_is_unique(m->type)`).
Widen the buff trigger to `pack || tough || unique` and ensure the Might/Haste sub-gate (see B/C
below) allows `unique`. For Jeremiah (TOUGH, unique) this quaffs Might (godless) or Berserk (Trog,
which carries the same +1d10) before contact. Satisfies "preferably quaffing potion of might".

A4. `_mode_vs_summoner` stands down vs a butterfly-only screen: with A1 applied to its loop,
butterflies are skipped, so `any_summoned` is never set by them and the policy returns `CMD_NO_CMD`
(no real summon flood) — it no longer steps *away* from Jeremiah; combat (A2) rams through. Real
imp/summon floods still funnel.

Fork-risk: low. Only changes behavior when a butterfly or a hostile unique is actually present.

---

## Group B — Engagement tactics (issues 5, 6, 7)

### B1. Wait-for-approach / first-blow (issues 5 + 6)

**Root cause:** `_combat_step` always `_step_toward`s a non-adjacent melee foe (the "ram"). The only
wait is the HOLD-COVER branch (3078), gated on `group(>=2) && in_cover && md∈[2,3] && !ranged`. So a
**lone** melee foe, or any foe in the open, is always rammed — conceding the first blow. Energy
timing: if we step adjacent on our turn, the monster (now adjacent) acts next and hits us first; if
we **wait**, the monster steps adjacent and *we* act first. So letting a pure-melee foe close the
last step gives us the opening blow (exactly issues 5 & 6).

**qw basis:** attack cascade `plan_melee → plan_melee_wait_for_enemy → plan_move_towards_enemy`.
`player_can_wait_for_melee()` = not-yet-hittable AND `has_path_to_melee_player()` AND
(`reach_range() <= player_reach_range()` OR a closing step exists) AND `distance() > reach_range()`.
**Hard rule:** if ANY ranged enemy is present (and we have a target), never wait — close the gap
(fewer total shots). Wait-count capped at 10 to avoid deadlock.

**Change** — generalize the combat hold in `_policy_combat` (replace the HOLD-COVER block 3037-3101).
Off-switch `AP_NO_WAIT_APPROACH`. Compute once: `any_ranged` = any non-harmless hostile is a
`_ranged_threat`. For the chosen non-adjacent target `m`, **HOLD** (CMD_WAIT) instead of stepping when:
```
!any_ranged && md > 1 && md <= 3 && !_ranged_threat(m)
  && m->reach_range() <= you.reach_range()          // it doesn't out-reach us
  && _step_toward(m->pos()) != CMD_NO_CMD            // a path exists -> it will arrive
  && (in_cover || nonharmless_hostiles <= 1)         // lone foe anywhere; a pack only in cover
```
Otherwise `_combat_step(m)` (close, as today). Adjacent targets are still attacked first (sort puts
them first; `_combat_step` returns the attack), so issue-5's "hit it first" is preserved. Add a
static consecutive-wait cap (~12) reset on any attack/kill/HP-change/no-foe, falling through to
`_combat_step` past the cap so the spin watchdog never trips. `any_ranged` ⇒ never hold (close in).

Rationale for `in_cover || lone`: waiting for a *pack* in the open invites a surround, but
`_policy_position`/`_mode_reach_choke` run above combat and back us into cover first; a lone foe is
safe to wait for anywhere. This preserves the anti-surround intent while delivering issues 5/6.

Fork-risk: med (changes lone-foe combat timing). Off-switch provided.

### B2. LOS-break vs ranged/caster (issue 7)

**Root cause:** no policy computes line-of-sight. Against a far lone caster/archer the bot charges
(`focus_ranged` sort + `_combat_step` walk over open ground); `_policy_retreat` even *rushes* ranged
foes (2880 `if (_ranged_threat(m)) return CMD_NO_CMD;`) and only runs at crit. Repositioning modes
fire only for melee packs (`near>=3`) and minimize open-neighbour count, never test cover.

**qw basis:** the `hiding` tactical step — step to an adjacent tile where `a2.ranged==0 &&
a2.adjacent==0` while currently `a1.longranged>0` (a far ranged enemy sees us). Re-assessed via
`cell_see_cell` from the candidate tile, so the wall must actually break LOS. After hiding, hold
(rest/wait) so the enemy must approach into melee.

**Change** — new `_mode_break_los()` inserted in `_decide` just **above** `_mode_vs_summoner`
(6232), below the stair/herd/rune modes. Off-switch `AP_NO_LOS_BREAK`.
```
- Bail: AP_NO_LOS_BREAK; hp<40%; we wield a ranged weapon (is_range_weapon — never regress a future
  launcher build); _blinker_swarm() (teleporters ignore cover).
- Build R = non-harmless hostiles at grid_distance>=2 that are _ranged_threat AND we see
  (you.see_cell_no_trans(m->pos())). Count adjacent non-harmless hostiles `adj`.
- If R empty: if we recently broke LOS (s_los_break_turn within ~6 turns) AND adj==0 AND no HP drop
  last turn -> CMD_WAIT (hold the corner for the foe to round it); else CMD_NO_CMD.
- If adj>0: CMD_NO_CMD (engaged in melee -> combat/buff own it).
- Else scan the 8 adjacent tiles (reuse the reach_choke passable/habitable/safe/empty filter); for
  each candidate p compute `seen` = #foes in R with cell_see_cell(p, m->pos(), LOS_NO_TRANS), and
  reject p if it becomes adjacent to ANY non-harmless hostile. Keep the p minimizing `seen`
  (tie-break: farther from nearest ranged foe; avoid dead-end corners if cheap).
- If a candidate strictly reduces `seen` (cover exists): step there (set s_los_break_turn), _ap_why.
- Else CMD_NO_CMD (no cover -> fall through to combat charge, today's behavior preserved).
```
`s_los_break_turn` gives a bounded post-break hold so we don't immediately wander off via explore
when the foe drops out of our LOS behind the corner. Abort the hold on HP drop (`s_hp_drop_last_turn`)
so we re-engage if shot.

Fork-risk: low (only fires in the previously-uncovered far-ranged-with-cover case; pure engine reads).

---

## Group C — Consumables & scrolls (issues 1, 2)

### C1. Threat-gated consumables (issue 1)

**Root cause:** consumables gate on coarse HP-fraction + peak engine tier + adjacency only.
`_policy_survival` quaffs HEAL_WOUNDS/CURING at HP<40% with **no monster-present check** (1960-1970).
`_policy_buff` quaffs **MIGHT then HASTE unconditionally** once `do_berserk` on a single adjacent
`MTHRT_TOUGH` foe (a low, commonly-winnable tier) (2811-2816). The only waste-guard
`_only_trivial_near` whitelists exactly one type (`MONS_SWAMP_WORM`).

**qw basis:** gate every consumable on `danger_in_los` (a reachable hostile) **AND** a continuous,
reach-filtered, XL-scaled threat sum (or a specific scary enemy); heal only when `danger_in_los`
(never with no enemy); buffs only when threat ≥ high or the enemy specifically benefits.

**Changes:**
- `threat_survey` (347): add `double threat_sum`. In `_survey`, accumulate per-monster
  `_threat_scalar(m)` (map `MTHRT_TRIVIAL→0, EASY→1, TOUGH→5, NASTY→10`, scaled up when underleveled)
  over **non-harmless, reachable-or-ranged** hostiles only. RNG-free.
- `_policy_survival` heal (1965-1970): require `_nearest_hostile() != nullptr` before quaffing
  HEAL_WOUNDS/CURING in the HP<40% branch (a strict narrowing — at 39% HP with no foe, rest heals for
  free). Confusion/poison cures unchanged. Off-switch `AP_NO_HEAL_GATE`.
- `_policy_buff` Might/Haste (2811-2816): quaff only when
  `s.max_threat >= MTHRT_NASTY || unique_near || s.threat_sum >= HIGH || !comfortable_win` (the
  last via `_eval_fight`: `die_rounds < clear_rounds*2`). Keeps Might for Jeremiah/real emergencies,
  stops spending it on a lone TOUGH foe. Off-switch `AP_NO_BUFF_GATE`. Berserk/Trog logic untouched.

Not implementing a resource reserve (YAGNI; the no-hostile + threat gates address the reported waste,
and a "keep one heal" rule risks under-healing a real fight).

Fork-risk: low-med; off-switches per change.

### C2. Scroll identify + active escapes (issue 2)

**Root cause:** unid scrolls are only ever blind-read mid-emergency (Lair/crit); the Dungeon is
excluded (immolation). No safe read-to-ID routine exists, `SCR_IDENTIFY` is never used, and
`SCR_FEAR/BLINKING/FOG` are never actively read despite `_escape_value` rating fear #1. So carried
escape scrolls stay unidentified and unused.

**qw basis:** a strictly-safe read-ID cascade (`plan_use_identify_scrolls → plan_read_unided_scrolls`)
gated on `not danger_in_los AND position_is_safe AND can_read`; prefer an owned `SCR_IDENTIFY` on the
**smallest** unknown stack; blind reads are safe *because* confined to no-enemy-in-LOS. Emergency
reads stay teleport-centric, with active escapes on a concrete tactical win.

**Changes:**
- New `_policy_read_id()` inserted after `_policy_rest` (6248), before explore. Off-switch
  `AP_NO_READ_ID`. Gate: `!_nearest_hostile()`, safe tile (no dangerous cloud — reuse rest's safety
  check), `!you.confused() && !you.berserk() && !you.is_silenced()` and engine can-read. Then: if a
  known `SCR_IDENTIFY` exists AND any unid consumable exists → `read()` it (engine self-targets the
  smallest/most-valuable stack — pass the smallest unid via a new `_find_smallest_unid_scroll`); else
  blind-`read()` the smallest unid scroll. No Dungeon exclusion needed (no hostile in LOS ⇒
  immolation/fog/silence is harmless). `_ap_why("read-id: ...")`.
- `_find_smallest_unid_scroll()` helper (quantity-aware); leave `_find_unid_scroll` (first-slot)
  unchanged so existing emergency paths are untouched.
- Active known escapes in `_policy_survival` (and `_policy_retreat`): when surrounded
  (`_survey().adjacent>=2`) and losing/crit and not confused, read a known `SCR_FEAR` (then `SCR_FOG`)
  *before* the blind-unid gamble — same crit/losing gate the teleport reads use, so it never fires on
  a winnable fight. `read()` self-targets fear/fog. Off-switch `AP_NO_ACTIVE_ESCAPE`.
- `_shop_value` (3461): add `SCR_IDENTIFY` (≈25) so the bot can acquire ID capacity (shop-only, no
  RNG path impact).

Fork-risk: low (read-id only acts when fully safe; active escapes only at crit/surrounded).

---

## Group D — Stair-first explore + shout-and-wait (issue 4)

**Decisions baked in:** clear stairs first → then full-explore → then descend (descend gate
unchanged); shout once on arrival + bounded wait, abort on HP drop; default-ON with off-switches.

### D1. Stair-first explore (`_policy_stair_first`)

Inserted just **above** `_policy_stair_sweep`/`_policy_explore` (6254). Off-switch
`AP_NO_STAIR_FIRST`.
- Maintain `static set<level_pos> s_visited_down;` (persisted like `s_avoid_down`).
- Bail: `AP_NO_STAIR_FIRST`; `_nearest_hostile()` (combat/stairdance/position own it — this is how
  near-stair packs get peeled, no new combat code); `s_cleared_levels.count(here)` (done → explore).
- Enumerate reachable, not-yet-visited stone downstairs (scan `rectangle_iterator` for
  `_is_stone_down`, reachable via `_step_toward(p)!=CMD_NO_CMD`, not in `s_visited_down`).
- If standing on such a stair → insert it into `s_visited_down` (+persist) → `CMD_NO_CMD` (charted;
  descent still owned by `_policy_descend`, which keeps its full-clear gate, so we do NOT descend yet).
- Else `_travel_to()` the nearest unvisited reachable downstair (single-steps when a hostile is in
  view, so a near-stair pack trips the higher combat/stairdance peel automatically).
- When no unvisited reachable downstair remains → `CMD_NO_CMD` → fall to `_policy_explore` (full
  sweep) → `_policy_descend`.

Net effect: only **reorders** which tiles are visited (downstairs and their surroundings first), so
near-stair packs are met/peeled before the bot wanders the open level. Persist `s_visited_down` in
`_persist_ap_state`/`_restore_ap_state`.

### D2. Shout-and-wait on arrival (`_mode_arrival_shout`)

`yell()` (shout.cc:699, the no-target "shout for attention" path — NOT `CMD_SHOUT`/`issue_orders`
which is a pet-orders prompt) emits `noisy(shout_volume, pos)`, giving every monster that hears it an
alert chance (sets us as foe → it paths to us). Tactic: pull near-stair packs to the just-cleared
arrival up-stair tile and fight them there (peelable), instead of meeting them deep in the open.

- On taking a downstair in `_policy_descend` (4372): set `s_pending_arrival = true; s_descend_from =
  level_id::current();`.
- New `_mode_arrival_shout()` inserted high (just below `_policy_retreat`, 6210). Off-switch
  `AP_NO_SHOUT_ARRIVAL`. Self-gates so it's inert except in the arrival window:
  - Bail unless `s_pending_arrival && level_id::current() != s_descend_from`.
  - If `_nearest_hostile()` → clear state, `CMD_NO_CMD` (area not clear → fight, no shout).
  - If `s_hp_drop_last_turn > 0` → clear state, `CMD_NO_CMD` (abort).
  - If not standing on an up-stair (we moved off) → clear state, `CMD_NO_CMD`.
  - First match: `yell()` once, set `s_arrival_shouted`, reset `s_arrival_waits=0`, `CMD_NEXT_CMD`.
  - Subsequent: while `s_arrival_waits < CAP(~10)` and still no hostile → `++s_arrival_waits`,
    `CMD_WAIT`. Past the cap → clear state, `CMD_NO_CMD` (resume normal cascade).

`CMD_WAIT` (not `CMD_SAFE_WAIT`) elapses a turn and the standoff watchdog reads no-hostile as
progress, so the bounded wait never trips the suicide watchdog.

Fork-risk: med (stair-first reorders the action stream; shout emits noise that wakes the level). Both
behind off-switches; validate by hand (Ctrl-V / snapshot replay) before relying on them.

---

## Dispatch order (additions in CAPS)

```
survival → confused_hold → retreat → ARRIVAL_SHOUT → avoid_hydra → rune_rush → lair_test →
stairdance → stair_lure → peel_herd → BREAK_LOS → vs_summoner → reach_choke → position → buff →
combat → equip_gear → shop → god → rest → READ_ID → buy_escape → seek_lair → STAIR_FIRST →
stair_sweep → explore → shop_return → portal → descend
```

## New helpers
`_ap_harmless(m)`, `_hostile_unique_near(r)`, `_threat_scalar(m)`, `_find_smallest_unid_scroll()`,
plus statics `s_visited_down`, `s_los_break_turn`, `s_pending_arrival`, `s_descend_from`,
`s_arrival_shouted`, `s_arrival_waits`, and `threat_survey::threat_sum`.

## Env knobs (all default-ON behavior; set to disable)
`AP_NO_WAIT_APPROACH`, `AP_NO_LOS_BREAK`, `AP_NO_HEAL_GATE`, `AP_NO_BUFF_GATE`, `AP_NO_READ_ID`,
`AP_NO_ACTIVE_ESCAPE`, `AP_NO_STAIR_FIRST`, `AP_NO_SHOUT_ARRIVAL`. (Documented in CLAUDE.md.)

## Verification
Build (`make -j`), then a hand-driven adversarial review of the diff (correctness, the
ram-through/standoff interaction for Jeremiah, the wait-cap/watchdog interaction, LOS-break
wander-off bound, yell() prompt behavior) before the user replays snapshots. No frozen test suite
(legacy).

---

## Addendum (2026-06-05): implemented + post-review refinements + Jeremiah-kill

All 7 groups landed and build clean. An adversarial review workflow (18 agents) found 10 real
bugs in the first cut; all were fixed:

1. **break_los masked Jeremiah** → break_los now ignores a unique / `SPELL_BLINK_RANGE` foe (it
   kites, won't enter cover) so buff+combat+hunt own it.
2. **Standoff latch during the butterfly grind** → a drop in adjacent-harmless count counts as
   progress (killing a 1-HP butterfly gives no XP/HP signal).
3. **Energy-timing comment** corrected (wait is damage-minimising, not a literal first-blow rule).
4. **`_ranged_threat` missed launcher/thrower monsters** → added `launcher()`/`missiles()` check.
5. **Wait fired vs sleeping/fleeing/incapacitated foes** → added `wont_approach` guard (close to
   strike / stab instead).
6. **break_los oscillation** → honors `s_standoff`, rejects stepping back to the just-vacated tile,
   caps consecutive cover-steps.
7. **`threat_sum` counted all-in-LOS** → gated on reachable-or-ranged (`d<=3 || _ranged_threat`).
8. **buff gate omitted smiter override** → folded into the conservation gate below.
9. **read-id could open a blocking menu / self-poison** → `_unid_scroll_blind_safe` excludes the
   engine's interactive-scroll set incl. `SCR_POISON` (the D:1 self-poison-cloud bug) + acquirement.

### Ring-oscillation fix (user ask)
`_jewel_value(worn)` double-counted a worn ring's stats, making the swap test inconsistent → two
rings ping-ponged forever (1656 swaps → D:8 stuck-suicide). Added `_jewel_worn_value` (the ring's
**removal** value) and used it in the actionability/swap/weakest comparisons → 1 swap, no loop.

### D:1 bulletproof full-explore (user ask)
Root cause: a blind read of a scroll of poison gassed the level, leaving it "partially explored".
Fixed at the root (never blind-read cloud scrolls) + explore now waits out a transient cloud
(bounded) before accepting cleared. Result: D:1 `est=0` (fully explored).

### Kill Jeremiah (user goal — ACHIEVED on seed 1)
Iterated on the user's stair-reset strategy:
- **`_mode_unique_reset`**: on meeting a hostile unique, walk to the up-stair, ascend WITHOUT it
  following (take the stair only when it is ≥2 away), heal to full on the cleared level above, then
  descend back and fight it fresh near the stair, isolated from any pack. One reset per unique
  (`s_reset_done_mid`) — commit afterward; no ascend/descend oscillation.
- **`_mode_hunt_unique`**: pursue a kiting unique by `mid` even out of LOS so it isn't abandoned.
- **Might conservation + reserve**: spend Might/Haste only on NASTY / high-threat / not-a-comfortable
  -win fights, and reserve one Might for a unique — so Jeremiah's fight gets the Might that earlier
  comfortable fights used to waste. Buff HP-gate drops to 40% and survival heals at 50% vs a
  unique/smiter (their AC-ignoring burst outruns 40%-reactive healing).

Result (seed 1, deterministic): fully explores D:1, survives the D:5 orc-priest smite fight, reaches
Jeremiah at D:6, stair-resets + Might + **kills Jeremiah** (`You kill Jeremiah!`). Remaining edge: it
can die to the leftover gnoll pack ~250 turns later (resource-depleted) — next survivability target.

Env off-switches added: `AP_NO_UNIQUE_RESET`, `AP_NO_HUNT` (plus the Group A–D switches). Always-on:
harmless/ram-through, jewel removal-value, Might reserve, never-blind-read-cloud/menu-scroll.
