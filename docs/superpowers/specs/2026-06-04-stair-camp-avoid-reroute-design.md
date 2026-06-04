# Stair-camp avoid + reroute — design

**Date:** 2026-06-04
**Target case:** `s6_D-5` (active FAIL). Checkpoint = first-ever entry of D:5.

## Problem

From a clean first entry of D:5, the godless xl7 MiFi cannot clear the level. The
observed death is a *self-inflicted re-descend*, not arrival luck:

1. t3589 — first D:5 landing is clear (one distant beetle). Bot explores into an
   orc pack deeper in.
2. t3765 — bot retreats UP to D:4; the pack pursues and parks on the D:5 stair.
3. t3817 — bot re-descends the **same** stair into the clustered pack, stairdances:
   peels the orcs/wizard up to D:4 and kills them.
4. The **ogre + orc priest** do not get peeled — they stay camped on the D:5 landing.
5. t3824–3866 — bot rests to full on D:4, then **re-descends the same stair a 3rd
   time** straight onto the two campers → ~26 HP arrival burst (orc-priest Smite,
   AC-ignoring, + ogre giant club) before its first action → dead by t3872.

Root cause: the descend policy blindly re-uses the nearest downstair, and nothing
records "this stair lands in a camp." The lethal element is only the *simultaneous
arrival burst* — engaged on foot the fight is winnable (Smite is LOS-gated; a lone
ogre is a 1-v-1 a war-axe MiFi can trade in a corridor).

## Goal

Stop the suicide re-descend; re-enter D:5 via a different stair; let exploration
bring the bot to the ogre+priest on foot (corridor, no free arrival-smite) so the
level still gets **fully cleared**. No change to the test's pass criterion
(`cleared` event for the death level remains the only pass).

## Behavior (approach A — arrival-burst → avoid-down + retreat + reroute)

A single narrow matcher, in the proven zero-regression per-situation style:

- **Detect a camped stair (arrival burst):** on the turn(s) immediately after
  descending, if the bot loses ≥ `AP_BURST_PCT` (default ~30) of max HP within the
  first 1–2 turns on the new level while a hostile is **adjacent to the landing**,
  classify that landing as a stair-camp.
- **Record + retreat:** add the landing's `level_pos` to `s_avoid_down`, and
  immediately ascend (`CMD_GO_UPSTAIRS`) back to the cleared level above to bail the
  burst (the bot arrives standing on the up-stair, so the retreat is one action).
- **Reroute:** the existing `_nearest_down_avoiding` already routes the descend
  policy to the nearest *reachable* downstair not in `s_avoid_down`, so the next
  descent lands elsewhere on D:5.
- **Explore → engage on foot:** from the new landing the bot explores D:5; existing
  combat / reach_choke / position policies fight the ogre+priest when reached.

## Mechanism / integration

- New matcher runs high (survival tier, near retreat/stair_lure) so it pre-empts the
  combat policy's stand-and-trade on a camped landing.
- Track per-turn HP-on-this-level-since-arrival (a small static reset on level
  change) to measure the burst; reuse the existing `s_hp_drop_last_turn` machinery
  where possible.
- `s_avoid_down` is keyed by `level_pos` and already persists via `_persist_ap_state`
  / `_restore_ap_state`, so the avoid survives a reload (every test resumes).

## Fallback (required — anti-dead-end)

If **every** reachable downstair from the level above is in `s_avoid_down`,
`_nearest_down_avoiding` would find nothing → the bot dead-ends → watchdog suicide.
Guard: when avoid-down excludes all reachable downstairs, drop the avoid-set for the
current level (accept the least-bad stair) rather than stalling. Log it.

## Test impact

- `s6_D-5`: expected to flip FAIL → PASS *iff* the corridor fight is winnable from a
  rerouted landing. If empirically unwinnable even from a good position, it becomes a
  documented `wontpass` (smiter-camp residual) — never deleted.
- No scoring-rule change; `run_tests.py` pass criterion untouched.

## Risks

- **Fork-noise (primary):** this suite is deterministic-RNG fork-dominated; any
  behavior change reshuffles which marginal fights are won/lost (CLAUDE.md). Mitigate
  by keeping the matcher as narrow as possible (fires only on a real arrival burst)
  and verifying the FULL suite stays ≥75% with no net regression.
- **Geography unverified:** assumes D:4 has ≥1 other reachable downstair landing away
  from the camp. Verify empirically on the checkpoint during implementation; if false,
  approach A cannot help this case (→ wontpass).
- **Burst threshold tuning:** too low → false camps everywhere (over-reroute, forks
  the suite); too high → misses the camp. Env-gated (`AP_BURST_PCT`) for A/B.

## Verification plan

1. Confirm D:4 alternate-stair geography on the s6_D-5 checkpoint (map probe).
2. Trace s6_D-5 after the change: confirm the bot reroutes, explores, engages the
   ogre+priest on foot, and emits `cleared` for D:5 (or document why not).
3. Run the FULL suite (`run_tests.py`): confirm ≥75% active pass, no net regression
   vs the current 9/12. Per-case diff any flips.
