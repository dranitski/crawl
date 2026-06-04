# Spec: stair-nibble routine — work every entrance before full-clearing a level

## Goal

On arriving at a fresh level **L**, before full-clearing it, work it from **every
entrance**. Each down-stair on the parent level **L-1** is paired to a distinct arrival
up-stair on L, so cycling L-1's down-stairs drops the bot at different points on L. At each
arrival point: shout to pull near-stair packs, kill everything that comes, explore a radius
(default 25) around the arrival stair, then ascend and descend the next parent down-stair to
reach the next arrival point. Only after every entrance is worked does normal
explore/descend fully clear L and dive to L+1.

**Why:** safely kill more enemies and lure them to the arrival stair (where an escape is
adjacent and peeling via stairdance is cheap) before committing to open-level exploration —
instead of meeting a pack deep in the open far from any stair.

## Behavioural contract (decided)

- **Radius `R = 25`** around each arrival up-stair (`AP_NIBBLE_R` override).
- At each entrance, stay until **every visible enemy is dead** AND the radius is charted
  before marking that entrance done and advancing to the next stair.
- Runs on **all levels / all branches** including the Dungeon (`AP_NO_NIBBLE` disables it
  for A/B against today's behaviour and to measure the Dungeon Trog-piety cost).
- Entrances = **same-branch stone down-stairs of L-1 only**. Branch-entry stairs, hatches,
  and shafts are excluded (one-way / cross-branch / non-reversible).
- **Healing between entrances** is delegated to the existing `rest` policy: after ascending
  to the cleared, safe parent level it tops HP/MP off before the bot walks to the next
  down-stair. The nibble does not duplicate resting.

## Mechanics that make it work

- DCSS stone stairs are **paired and reversible**: descending L-1's down-stair *i* lands the
  player on L's up-stair *i*; ascending that up-stair returns to L-1's down-stair *i*. So to
  reach a *different* arrival point on L, the bot must ascend, traverse the (already cleared)
  parent level to a *different* down-stair, and descend it.
- The **entrance set is keyed on L-1's down-stairs**, enumerated from `env.map_knowledge`
  while physically standing on L-1 (the GOTO_NEXT phase). No cross-level map reads are
  needed; L-1 is fully cleared/known before any descent (descend is gated on `cleared`).
- The existing `arrival_shout` mode self-arms on **every** `_policy_descend` return, so it
  fires its shout + bounded wait at *each* entrance before the radius explore begins. The
  two compose; `arrival_shout` is unchanged.

## State machine — `_policy_stair_nibble`

One self-contained policy with an explicit phase enum. It owns **navigation only** (which
stair, when to ascend, radius-bounded explore); all fighting/peeling stays with the
combat/stairdance/survival/etc. policies that run above it in `_decide()` every tick.

- **CLEAR_RADIUS** *(on L)* — anchor = the arrival up-stair the bot landed on (recorded at
  descent). Drive radius-frontier exploration within `R` of the anchor, reusing the dormant
  `_policy_stair_sweep` frontier loop: travel to the nearest `_explore_target()` while
  `grid_distance(target, anchor) <= R`. Entrance is **done** when no hostile is in view AND
  no frontier remains within `R`. → ASCEND.
- **ASCEND** *(on L)* — travel to the nearest known up-stair, then `CMD_GO_UPSTAIRS`. Lands
  on L-1 at the paired down-stair. → GOTO_NEXT.
- **GOTO_NEXT** *(on L-1)* — mark the just-used down-stair (its L-1 coord) as a used
  entrance. Enumerate L-1's known, reachable, same-branch stone down-stairs not yet used.
  - None left → routine for L is **complete**: record L in the persisted `nibbled` set,
    clear nibble state, return `CMD_NO_CMD` (fall through — normal explore full-clears L,
    descend dives to L+1, which re-triggers the routine for L+1).
  - One or more left → travel to the nearest unused one, then `CMD_GO_DOWNSTAIRS`. → back on
    L as a new arrival, anchor recorded, phase CLEAR_RADIUS.

### Trigger / entry

Nibble activates on arrival at a level **L not in the `nibbled` set** whose parent L-1 has
**≥ 2 known same-branch stone down-stairs**. A single-entrance level is the degenerate case:
no nibble (normal arrival + stair_first + explore handles it). The arrival up-stair is
recorded as the first anchor at the descent that brought the bot to L.

### Placement in `_decide()`

New `_policy_stair_nibble()` is inserted **just above `_policy_stair_first`** (which it
supersedes while active) and above `_policy_explore` / `_policy_descend`. Everything above it
— survival → confused_hold → retreat → arrival → unique_reset → avoid_hydra → rune_rush →
lair_test → stairdance → stair_lure → peel_herd → break_los → vs_summoner → reach_choke →
position → buff → combat → hunt_unique → equip_gear → shop → god → rest → read_id →
buy_escape → seek_lair — is **unchanged** and still pre-empts every tick.

## Watchdog & backstops

- The nibble sets `you.props["ap_nibble_active"]` on each tick it owns the decision.
- The suicide watchdog is **not modified**. Note that `here != wd_level` already resets the
  per-level entry timer (`wd_entry_turn`) and anchor on every ascend/descend, so the
  intentional L↔L-1 oscillation neither trips the level-cap (`> 8*S` turns on one level) nor
  the confined+XP-starved `stuck` signal. The flip side is that a non-converging nibble loop
  would go **undetected** by the watchdog — hence the budget backstop below.
- **Per-level turn budget** `AP_NIBBLE_BUDGET` (default 600): turns spent in the routine for
  L. On exhaustion the routine is **abandoned** for L — record L in `nibbled`, clear state,
  fall through to normal explore/descend. It **never suicides** (this is a navigation
  convenience, not a stuck condition; a real stuck is still caught by the unchanged
  watchdog once the routine yields).

## Persistence

The `nibbled` level set, the per-level used-entrance coords, the current phase, and the
current anchor mirror into `you.props` via the existing `_persist_ap_state` /
`_restore_ap_state` (same pattern as `s_cleared_levels` / `s_visited_down`), so a reload
mid-nibble resumes the routine correctly.

## Env knobs

- `AP_NO_NIBBLE` — disable the routine entirely (fall back to today's
  arrival → stair_first → explore → descend).
- `AP_NIBBLE_R` — radius around each arrival stair (default 25).
- `AP_NIBBLE_BUDGET` — per-level turn backstop (default 600).

## Out of scope

- No change to combat/peel/stairdance behaviour — those policies run above the nibble and
  are untouched.
- No change to the suicide watchdog logic.
- Hatches, shafts, and branch-entry stairs are never used as nibble entrances.
- Shop/portal/god/rest sequencing is unchanged (they run above the nibble).

## Testing / validation

Hand-driven per CLAUDE.md (no test suite). Launch a seed in manual mode, step with `Ctrl-V`,
watch `latest.txt` for `pol = "nibble"` and the phase in the `_ap_why` line:
- Confirm on a multi-down-stair level the bot clears radius-25 around arrival, ascends,
  walks to the next down-stair on the parent, descends to a new arrival point, and repeats.
- Confirm it does **not** loop forever: `AP_NIBBLE_BUDGET` abandons cleanly and normal
  explore/descend takes over.
- Confirm a single-down-stair parent level skips the nibble (degenerate case).
- A/B the Dungeon Trog-piety cost with `AP_NO_NIBBLE` set vs unset on the same seed.
