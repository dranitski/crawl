# Crawl auto-player — project notes

> **Keep this file current and LEAN.** First thing a new session reads. Update it in the
> same change whenever the goal, a build/run command, the key files, or a core autopilot
> tactic changes. No status logs / narrative history — just what the next session needs to act.

## Goal (current) — COPILOT, not solo runner
The autopilot is a **copilot for a human playing a real session**. It automates the boring/easy
~90% (explore, descend, loot, rest, **bearable** fights) and **hands the keyboard back to the
player** the moment a situation is dangerous or ambiguous. **Reaching the rune / autonomous
full-clear is NO LONGER a goal** — assisting the human and automating the tedium is.

Workflow: player launches a seed in manual mode, presses **`Ctrl-A`** to engage the copilot,
watches the **browser dashboard** alongside the game, and takes over whenever the copilot pauses
on a hard situation (then `Ctrl-A` to resume). Full design + build-out: `docs/superpowers/specs/
2026-06-08-copilot-pivot-design.md`.

**We do NOT run the test suite or collect cases** — `util/ap_tests/run_tests.py`,
`collect_cases.py`, `build_checkpoints.py`, `cases.json`, `.checkpoints/` are **legacy** (kept, not
used). Tune by hand against live play, not the frozen suite.

## Copilot model (control loop + handoff)
> Target behaviour being built per the spec above; danger classifier / handoff / dashboard /
> `state.json` are the new work, the projection + fight-model + tactics below already exist.

- **Engage/resume:** `Ctrl-A` engages the copilot (runs continuously). On a **handoff trigger** it
  auto-disengages (`s_active=false`), prints `⏸ Copilot paused: <reason>`, writes `state.json`, and
  returns control. Player resolves by hand, then `Ctrl-A` to resume. **Resume is manual only** — the
  copilot never re-engages itself.
- **Danger classifier (`_ap_danger()`)** — the central gate, checked before any autonomous action;
  returns a `<reason>` or none. Each trigger a toggle knob (default ON):
  - hostile **unique** in LOS (`AP_HANDOFF_UNIQUE`)
  - **dangerous caster** in LOS (`AP_HANDOFF_CASTER`, FEATURE-9) — a hostile whose type is in qw's
    curated `hand_monsters` set (orc sorcerer, occultist (qw "wizard"), ogre mage, deep elf sorcerer/
    demonologist, liches, sphinx, vault sentinel, satyr, fenstrider witch, vampire knight, merfolk
    siren/avatar, golden eye, great orb of eyes, + the named mages Grinder/Rupert/Xtahua/Aizul/Erolcha/
    Louise/Kirke/the Enchantress). Their lethality (smite/torment/drain/paralyse/banish/hex) is
    INVISIBLE to the melee DPR fight model — it can call the fight a comfortable WIN while the foe
    torments us to death — so a curated type list (`_is_hand_caster`) is the only robust signal →
    handoff `dangerous caster: <name>`. The unique members are ALSO caught by `AP_HANDOFF_UNIQUE`;
    kept here so the trigger still fires when that knob is off. Read-only in `_ap_danger_all`.
  - **HP ≤ 40%** of max (`AP_HANDOFF_HP_PCT`, default 40)
  - **tough pack** — aggregate incoming-threat score ≥ cutoff (`AP_HANDOFF_THREAT`). **FEATURE-13
    XL-SCALED CUTOFF (qw finding 10, monsters.lua high_threat_level):** the cutoff is the
    `AP_HANDOFF_THREAT` base (default `hp_max·0.5` DPR) × an XL multiplier `clamp(1.0..2.0, (10−min(5,
    2·(10−XL)))/5)` = **1.0 while XL≤7** (early caution = the old flat cutoff, byte-identical) **rising
    to 2.0 by XL≥10** (a developed char tolerates ~2× the incoming before a winnable-but-heavy pack
    false-hands-off). The `!winnable` clause is unchanged, so an unwinnable pack still hands off at any
    XL. Reason annotated `… cutoff N`.
  - **nasty / out-of-depth** single foe the fight model rates a likely loss (`AP_HANDOFF_NASTY`).
    **SCARY AMPLIFICATION (FEATURE-9):** a curated scary-monster table (qw `scary_monsters`, ported to
    engine types: ice beast, fire crab, wolf spider, ice statue, freezing wraith, skeletal warrior,
    fire/ice dragon, hydra, entropy weaver, shock serpent, spark wasp, sun demon) AMPLIFIES this
    evaluation while `you.experience_level < xl_threshold` and we lack the named elemental resist
    (`_ap_scary_amp`, mirroring qw's resist-discount + out-of-depth bump + berserk/haste/slow duration
    scalers, using the engine `player_res_*`/`player_willpower` getters). The amp shrinks the effective
    die margin so an out-of-depth / under-resisted foe the raw DPR model calls *winnable* can still
    flip to a handoff (reason annotated `nasty foe: <name> (rF gap)` / `(out-of-depth)`). amp==1
    (not on the list / out-levelled / resisted) reproduces the old `!winnable` test exactly — it
    amplifies, never fabricates: a comfortable win stays a win.
  - **status affliction** — mesmerised / confused / paralysed / petrifying / heavy-poison / heavy-corrosion
    (`AP_HANDOFF_STATUS`). **FEATURE-10 PRECISE THRESHOLDS (qw plan_cure_bad_poison/plan_cancellation):**
    the old coarse "heavy poison" stack heuristic is replaced by the engine PROJECTION — poison hands off
    when `poison_survival()` (post-poison HP projection) `<= you.hp − AP_POISON_MARGIN` (default 60, qw's
    flat margin), i.e. queued poison projects to drain >60 HP / be near-lethal, NOT a stack count; light
    survivable poison no longer hands off. Corrosion hands off at qw's depths — `corrosion_amount() >= 16`,
    or `>= 12 & HP < 70%` (`corrosion_amount()` folds ambient Dis/slime corrosion). Petrifying stays
    immediate. `poison_survival`/`poison_margin`/`corrosion` surfaced in `state.json` `status_flags`.
    **EXCEPTION (FEATURE-4, `AP_CONFUSED_REST`, default ON):** if the ONLY dangerous status is
    **confusion** and there is **no hostile in LOS**, the copilot does NOT hand off — it
    waits/long-rests the confusion out in place (`confused_hold`) and resumes autonomously once it
    wears off. Confusion WITH any hostile in LOS (or alongside another affliction) still hands off.
    Wired through `_ap_danger_all`, so the resume re-eval / dashboard agree (confused-but-safe ⇒ status
    NOT in `still_blocking`, `safe=true`). Set `AP_CONFUSED_REST=0` to restore the old confused→handoff.
  - **stuck / no-progress** (`AP_HANDOFF_STUCK`) — **replaces the suicide watchdog**: hand off, don't suicide.
  - **would self-use a consumable / escape / buff** (`AP_HANDOFF_CONSUMABLE`, FEATURE-3) — the copilot
    **NEVER autonomously** quaffs ANY potion (heal/curing/might/haste/berserk/resistance/unid gamble),
    reads/zaps any escape (teleport / fear / fog / blink / unid scroll), or invokes a buff/escape ability
    (Trog Berserk / Hand / Brothers, Okawaru Heroism / Finesse). Every old `survival`/`buff`/`retreat`
    self-use site now ESCALATES to a handoff naming the item (`would quaff <item> — handing off`).
    **EXCEPTION (FEATURE-5):** the safe identify-the-kit routine (`read_id`) is a deliberate *single
    ID-read* / *spend-a-scroll-of-identify*, NOT an escape/emergency self-use, so it **runs under this
    knob ON** (no longer stands down) — revealing the kit is identification, not fleeing a fight. It still
    NEVER blind-quaffs a potion (a scroll of identify is the only route to a known potion). Set
    `AP_HANDOFF_CONSUMABLE=0` to restore the legacy autonomous self-use.
  - **fell through shaft / portal / trap** (`AP_HANDOFF_FELL`, FEATURE-3) — an unexpected level change
    the copilot did **not** initiate via a deliberate `>`/`<` stair command (depth/branch delta is the
    reliable signal) → hand off (`fell through shaft/portal — handing off`). Re-anchors on each (re)engage
    so a level the human changed while paused never false-fires.
  - **invisible enemy sensed** (`AP_HANDOFF_INVIS`, FEATURE-3) — a hostile we cannot see but the engine
    has sensed nearby (`!visible_to` + the cell's `MAP_INVISIBLE_MONSTER` flag, the same signal
    `i_feel_safe`/`can_rest_here` use) → hand off. Read-only + RNG-free, so it lives in `_ap_danger_all`
    and the resume re-eval / dashboard `still_blocking` pick it up automatically. **FEATURE-14: the
    handoff payload also carries `handoff.invis` intel** — the nearest sensed-invis cell's direction +
    distance + a "likely Sigmund" guess (XL<10 on early D), so the player knows which way to swing.
- **Bearable fights stay automated:** the tactical toolkit (`retreat`/`position`/`reach_choke`/
  `break_los`/`buff`/`combat`/`stair_lure`) wins fights the model expects to win. The
  **win-at-all-costs / rune-progress** tactics (`rune_rush`, `hunt_unique`-to-death incl. cross-level
  pursuit, `unique_reset`, aggressive Might/Haste on a unique) are **demoted (FEATURE-6)**: they do
  **NOT fire autonomously under default config** — their conditions are danger → handoff. Code kept,
  gated behind explicit re-enable knobs that **DEFAULT OFF** (the inverse of the `AP_HANDOFF_*`
  default-ON convention): `AP_HUNT` / `AP_UNIQUE_RESET` / `AP_RUNE_RUSH` (set to a true-ish value to
  re-enable for legacy/unattended `-autopilot`). The gate (`_legacy_tactic_on()`) is **independent of
  the handoff toggles** — even with `AP_HANDOFF_UNIQUE=0` a demoted tactic stays off unless its own
  re-enable knob is set.
- **NOT handoffs** (kept autonomous): choice points (altars / shops / god gifts / abilities / portal
  & branch entrances) and yes/no & menu prompts (auto-answerer keeps running).
- **STAIR-LURE KILL LOOP (R3)** — the deliberate pack-splitting cycle, built on the R2 monster
  memory. When a deliberate ascend leaves remembered survivors below near the stair
  (`_lure_cycle_on_ascend`, hooked centrally at the level-change detector), a **lure cycle** opens:
  kill the followers, top off, **re-descend the SAME stair** (`_mode_lure_cycle`, sits between rest
  and read_id; the s_avoid_down lure-flee mark is skipped for the cycle stair), lure the next 1-2 up,
  repeat — until the remembered count near the below-stair is 0 ("pack cleared", stair un-avoided), a
  round cap (8) trips, or the remembered top-3 incoming says even a stair fight loses (cycle ends,
  stair stays avoided). Two STANCES soften the tough-pack trigger so the loop runs autonomously
  (unique/caster/nasty/HP/status triggers all still apply): **stair-fight stance** (ON an up-stair,
  cleared level above, HP≥60%, no sustained-ranged foe in view — casters/priests/archers/launchers
  keep the handoff; a mere throwable-carrier does not) and **peel-fight stance** (cycle live, on the
  upper level within 3 of the cycle stair, ≤3 followers, HP≥45% — stairdance/stair_lure/peel_herd
  stand down so combat kills the followers instead of re-fleeing). The buff policy never buffs (or
  escalates a buff-want) vs an all-ASLEEP pack and stands its potion wants down in both stances.
  A fast pack that follows wholesale (wolves/hounds — nothing left below) ends the cycle and the
  upper fight hands off normally. `AP_NO_LURE_CYCLE` disables it all; `AP_STANCE_DIAG` logs the
  stance predicates per decision. state.json `memory.lure_cycle` = `{active, below, rounds,
  remaining}`.

## Dashboard (browser, opened alongside the game)
- **Data (FEATURE-2 + R5 LIVE):** autopilot writes one structured **`state.json`** into
  `CRAWL_AP_DEBUG_DIR` **on each handoff**, **on `Ctrl-D`**, **AND (R5) continuously while the
  copilot RUNS** — at most once per wall-second and only when the game turn advanced (cached
  projections, ~10-30ms, state.json only — latest.txt/decisions.jsonl stay handoff/key-driven;
  `AP_NO_LIVE_STATE` disables, `AP_LIVE_SEC` overrides the interval) — written ATOMICALLY
  (tmp+rename) by `_ap_write_handoff_state()`, driven from `autopilot_dump_state()` (the single
  state.json call site → covers Ctrl-D for free; handoff routes through it via the
  `s_pending_handoff_reason` + `s_pending_handoff_trigger` globals). Top-level keys, one per panel:
  **`meta`** (place/turn/seed/hp/mhp/hp_pct) · **`handoff`** (active, reason, trigger=which
  `AP_HANDOFF_*` fired — carried as a STRUCTURED code from the trigger site (`ap_danger::code` /
  `s_pending_handoff_trigger`), NOT re-parsed from the prose (QA-7); `_handoff_trigger()` string-match
  is a fallback only, status_flags
  obj, threats_summary) · **`resume`** (FEATURE-8, DONE) — a fresh "safe to resume?" read on EVERY
  dump (handoff AND Ctrl-D): `{safe(bool), still_blocking([reason strings]), evaluated_at_turn}`,
  computed read-only by `_ap_danger_all()` (re-evaluates every enabled `AP_HANDOFF_*` trigger with NO
  side effects; the single-reason gate `_ap_danger` is a thin wrapper over it so they never disagree).
  **STUCK / CONSUMABLE / FELL exception (QA-1 + FEATURE-3):** the `AP_HANDOFF_STUCK` (watchdog state),
  `AP_HANDOFF_CONSUMABLE` (transient policy intent) and `AP_HANDOFF_FELL` (the fall already happened)
  triggers can't be re-derived read-only by `_ap_danger_all`, so at such a handoff the carried trigger
  code is INJECTED into `still_blocking` → `safe=false` at the pause (a later clean Ctrl-D re-eval,
  carrying no trigger, flips it green once the player has resolved it). `AP_HANDOFF_INVIS` IS in
  `_ap_danger_all`, so it re-evaluates normally.
  `safe==false` + `still_blocking` lists every trigger still firing (at a handoff it contains the
  trigger that fired); after the player clears the threat and presses Ctrl-D a clean re-eval yields
  `safe==true,still_blocking==[]`. Drives the dashboard panel-1 GREEN/RED sub-banner · **`projection`** (array of the 10 benefit-projection domains, each
  {domain,kind,metric,columns,rows:[{name,loc,dieR,killR,score,mark,worn,ided}]} — serialized from
  `s_dom_json[]`, filled by `_render_domain` in the SAME pass as the text table so numbers/marks
  match. **FEATURE-6: `metric` (was `yardstick`) = `"spawn-weighted vs <branch:depth> (N spawns)"`** — the
  dieR/killR are now spawn-weighted expectations over the whole level, NOT a single archetype) · **`monsters`** (FEATURE-4, DONE) — per-hostile fight projection ordered most-dangerous-first, built by `_ap_monsters_json()` from the EXISTING RNG-free fight model over every non-harmless hostile in LOS; each row `{name,dist,hd,our_dpr,incoming_dpr,turns_to_kill,turns_to_die(int|"inf"),verdict("win"/"risky"/"lose" from the SAME clear×1.5<die margin `_eval_fight`/`_ap_danger` use — a unique capped at "risky" so it never reads a comfortable win, matching AP_HANDOFF_UNIQUE),unique,ranged,flags(FEATURE-9: includes `hand_caster` when the type ∈ the caster set),scary_reason(FEATURE-9: `"rF gap"`/`"out-of-depth"`/… when the foe is an out-of-depth/under-resisted `scary_monsters` member, else `""`),resist_gap(FEATURE-10: under-resisted element kind `"fire"`/`"cold"`/`"elec"`/`"pois"`/`"acid"` when the foe ∈ qw's per-element `*_resistance_monsters` lists, we under-resist at qw's `want_resistance` thresholds (rF<3/rC<3/rElec<1/rPois<1/rCorr none) AND it can reach/hit us; intel only — NO autonomous resistance quaff, FEATURE-3 stands; else `""`)}`; sibling **`monsters_meta`** (FEATURE-6) — the LOS-AGGREGATE counters "how do I stand vs what is in front of me NOW": `{count, killR(=Σ per-hostile clear_rounds — total turns to clear ALL), dieR(=our_hp / Σ incoming_dpr — turns to die vs the COMBINED incoming), total_incoming_dpr, total_our_dpr, resist_gaps(FEATURE-10: de-duped list of under-resisted elements across LOS → panel-4 "⚠ unresisted <elem> in LOS" header), attackers_here/attackers_best_nearby/attackers_best_dir(FEATURE-12: `_max_attackers_at(you.pos())` vs the min over reachable adjacent tiles + its compass dir — simultaneous-attacker geometry, "attackers here N · best nearby M" panel-4 header)}` (dieR `"inf"` when nothing can hurt us; `monsters[].flags` also carries FEATURE-12 `los_danger`/`stab`); rendered as the dashboard block-4 header · **`spawns`** (FEATURE-5, DONE) — branch spawn table: which monsters can SPAWN at the current `branch:depth`, built by `_ap_spawns_json()` from the engine population tables (`mon-pick.cc spawn_weights_at()` over the per-branch `population[]` arrays), sorted most-likely-first, top-40 capped; each row `{name,rarity(raw 0-1000 base),weight(depth-scaled `rarity_at` normalized to % of level total — the engine `pick()` selection chance),min_depth,max_depth(the band),hd(cheap difficulty hint)}`; sibling **`spawns_meta`** `{truncated,total,cap,weighting,verdict_included:false}` (per-instance verdict omitted — the FEATURE-4 fight model needs a live `monster*`; the live `monsters[]` panel covers LOS foes) ·
  **`memory`** (R2, DONE) — out-of-LOS monster memory: every non-harmless hostile SEEN is
  remembered (mid/type/name/level/last-pos/last-seen-turn/threat flags/modeled incoming DPR) until
  CONFIRMED KILLED (a `mon-death.cc monster_die` hook erases it on any level); built by
  `_ap_memory_json()` → `{enabled, window, here:[{name,ago,dist,hd,incoming_dpr,unique,caster,
  nasty,ranged}] (out-of-sight on the CURRENT level, newest-first, cap 20), elsewhere:[{level,
  count}] (the cross-level "8 left below" ledger)}`. Drives: the unique/caster handoff triggers
  STAY ACTIVE for `AP_MEM_WINDOW` (default 30) turns after the foe leaves LOS while its last-seen
  pos is within 12 tiles (so the copilot/safe-to-resume doesn't relax the moment a nasty foe rounds
  a corner), and the rest policy DEFERS a long rest when a dangerous foe was seen ≤20t ago within
  12 tiles ("rest: deferred"). Persisted in `you.props["ap_mon_mem"]` like the nav-memory;
  `AP_NO_MEM` disables. Dashboard panel 4b "Remembered (out of sight)". ·
  **`history`** (FEATURE-7, DONE) — session handoff-history: an in-memory `vector<handoff_record>`
  (cap 200) appended once per handoff in `_ap_handoff` (`_ap_history_push`), serialized NEWEST-FIRST
  as `[{turn,place,reason,trigger,hp,mhp,hp_pct,top_threat}]` (`top_threat` = most-dangerous LOS
  hostile via `_ap_top_threat`); the single `handoff` key stays the current/last one. PERSISTED
  across save/reload via `you.props["ap_handoff_hist"]` (records joined by RS `\x1e`, fields by US
  `\x1f`) in `_persist_ap_state`/`_restore_ap_state`, exactly like the nav-memory ·
  **`kit`** (FEATURE-9, DONE) — escape-kit / consumables summary built by `_ap_kit_json()`
  scanning `you.inv[]` (same item idioms as the survival/read-id policies — `base_type`/`sub_type`/
  `is_identified()`/`quantity`); ONLY IDENTIFIED items land in the typed buckets, unknowns go to
  `unidentified`: `{heal:{heal_wounds,curing}, escape:{teleport,blink,fog,fear,wand(escape-wand
  charges: WAND_DIGGING/WAND_WARPING via `_is_escape_wand`)}, buff:{haste,might,berserk},
  other_wands:[{name,charges,escape}], unidentified:{potions,scrolls}, summary:{escape_options(=
  teleport+blink+fog+fear+escape-wand charges), heal_options(=heal_wounds+curing), has_teleport,
  has_emergency(=escape_options>0||heal_options>0)}}` · **`decision`** (FEATURE-7) — the copilot's
  current/last decision as STRUCTURED fields (replaces the old verbatim `latest_txt` the dashboard
  used to parse): `{valid, policy(the policy that fired), why(`g_ap_why`, may be ""), command(the
  resolved command name — synthetic dispatch values labelled truthfully), turn}`, serialized straight
  from `g_ap_last`. Panel 1 reads this instead of scraping text. (Shared `_ap_collect_monsters()` →
  `vector<mon_proj>` and `_ap_collect_kit()` → `ap_kit` still feed the `monsters`/`kit` serializers,
  one scan each.) · **`plan`** (FEATURE-14, DONE) — the READ-ONLY strategic next-destination
  recommendation (`_ap_plan_json()`, qw goals.lua goal_normal_next ladder + ready_for_lair) built
  from data we track (cleared-levels set, branch discovery via `branch_entered`/`is_known_branch_id`,
  XL, god/piety): `{next, why, current:{place,cleared}, ready_for_lair:{verdict,reasons[]},
  ladder:[{dest,done,found,known}]}` — degrades gracefully (`found=false`/`known=false`) for branches
  we have not discovered; **advisory only, the copilot never routes on it** · **`escape`** (FEATURE-14,
  DONE) — flee feasibility (`_ap_escape_json()`, qw move-flee.lua enemy_can_flee_attack): can we reach
  the nearest reachable up-stair/branch-exit (engine travel flood) before the FASTEST LOS pursuer
  catches us (distance-gain math `stair_dist·(our_delay−its_delay)/its_delay` vs the gap) —
  `{stairs_reachable, nearest_upstair_dist, fastest_pursuer:{name,faster,move_delay}}` · the `handoff`
  key also carries **`invis`** (FEATURE-14) — last-sensed invisible-hostile `{sensed,dir,dist,
  likely_sigmund}` (qw monsters.lua update_invis_monsters; Sigmund guess = XL<10 on early D), for the
  `AP_HANDOFF_INVIS` pause · **`raw`**
  (config knobs + nav summary only — the decision moved to the top-level `decision` key).
  **FEATURE-14: monsters[] rows also carry a `faster` bool** (move-delay vs ours; `_mon_move_delay`,
  qw monster_move_delay) → panel-4 "faster" chip ("can't outrun").
  **FEATURE-7: the `advice` key + `latest_txt` key are GONE** — the recommended-action synthesis was
  removed (the player reads the data panels and decides), and the dashboard no longer ingests
  `latest.txt`; `latest.txt` the FILE still exists for terminal / Ctrl-V debugging.
- **Serving:** small Node static server under `util/ap_tests/dashboard/` (`bunx http-server` or a
  tiny express script); the static HTML+JS page polls `state.json`. The header has a **⧉ Copy JSON**
  button (FEATURE-7) that copies the entire current `state.json` pretty-printed to the clipboard
  (`navigator.clipboard` + textarea fallback) — for pasting into Claude on a bug report. **No web
  server embedded in C++** (keeps the ~4s incremental `autopilot.cc` build).
- **v1 panels** (independent, each reads its own `state.json` key — all read STRUCTURED keys, no text
  parsing anywhere): (1) **handoff
  reason + state** (+ R5: a client-side live DECISION TICKER — last 8 decisions accumulated
  across polls — under the decision block) (trigger, HP/status/threats, the structured `decision` (policy/command/turn/why);
  **FEATURE-8: while
  paused, a GREEN "✓ SAFE TO RESUME — press Ctrl-A" / RED "⚠ STILL BLOCKING: <reasons>" sub-banner
  under the PAUSED banner, from the `resume` key; hidden while the copilot is running**); (2) **escape
  kit** (DONE — FEATURE-9: reads the `kit` key; a readiness line GREEN if `has_emergency` else RED
  ("N escape options · M heal · teleport: yes/no"), then grouped Heal / Escape / Buff / Wands /
  Unidentified count rows; escape wands flagged); (3) **gear/skill
  projection tables** (FEATURE-6: header shows the spawn-weighted metric `spawn-weighted vs <branch:depth>`,
  no more "yardstick"); (4) **per-monster fight projection** (our DPR / incoming DPR / turns-to-kill
  / verdict per hostile in LOS, with a FEATURE-6 LOS-AGGREGATE header from `monsters_meta`: clear-all
  rounds · die-in rounds vs combined incoming · total incoming/our DPR; FEATURE-9: rows carry a
  `hand_caster` tag, an orange `⚠ <scary_reason>` chip from `scary_reason`, and a FEATURE-10 `⚠ <elem> gap`
  resist-gap chip + a panel header `⚠ unresisted <elem> in LOS` from `monsters_meta.resist_gaps`); (5) **branch spawn table** (DONE — spawnable monsters at this
  `branch:depth` + normalized engine weight bar + band + HD, from DCSS `mon-pick` population
  tables via `spawn_weights_at`); (6) **handoff history** (DONE — FEATURE-7: reverse-chronological
  timeline of every pause this session: # / turn / place / reason / color-coded trigger chip / HP /
  top threat; "no handoffs yet" when empty); (7) **raw autopilot variables** debug panel;
  (8) **strategic plan** (FEATURE-14 — reads the `plan` key: recommended next destination + why,
  a GREEN/ORANGE ready-for-lair line with reasons, and the milestone ladder with ✓ done / ○ pending /
  ? unknown ticks). FEATURE-14 also adds to **panel 1** an escape-feasibility line (from `escape`,
  shown only when a pursuer is present: "✓/⚠ escape: up-stair N tiles · fastest pursuer X · reachable/
  CANNOT outrun") and an invis line (from `handoff.invis`: "👻 invisible foe last sensed: NE, 3 tiles
  (likely Sigmund)"), and to **panel 4** a per-monster `faster` chip.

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
  `autopilot_pace`, **`autopilot_new_game`** (REWORK-1 B1 lifecycle reset), **`autopilot_unattended`**
  (REWORK-1 B2)).
- **`crawl-ref/source/main.cc`** — `_get_next_cmd()` calls the autopilot when idle; in
  `_keycode_to_command()`: **Ctrl-A** engage/resume + the keys **Ctrl-V / Ctrl-D / Ctrl-T** (these
  intercept before the keymap, so no new `command_type`). The danger classifier disengages here.
  **REWORK-1 (B2):** `_can_take_stairs` no longer opens the blocking interactive shop menu under an
  UNATTENDED `-autopilot` run (`autopilot_unattended()`) — it calls `shop_record_visited(you.pos())`
  (mark the shop in the stash tracker, the same side effect `shop()` has on close, WITHOUT the menu) so
  autoexplore stops re-targeting it and the bot moves on; the interactive copilot still gets the menu
  (a shop is a human choice point, not a handoff). The autopilot still buys via `autopilot_buy`.
- **REWORK-1 (B1) new-game lifecycle:** **`crawl-ref/source/startup.cc`** `_post_init()` calls
  **`autopilot_new_game()`** for BOTH a new character and a loaded save, once per game session before the
  first decision. It resets EVERY per-game file-scope `s_*`/`g_ap_*` datum (cleared/avoid/visited/zones/
  subbranch/history/handoff-pendings/standoff/LOS-break/hunt/escape-hatch/shop/projection-cache/HP-history)
  and bumps `s_game_gen` so the function-static gates/caches that can't be reached from outside their
  function (the once-per-process `_restore_ap_state` gate, the `_decide` watchdog/standoff/arrival/turn-cap/
  checkpoint anchors, the `_spawn_population` deepest-depth cache, the recompute + skill-focus caches) re-
  initialise on the new game — so a second game in the same process starts CLEAN and `_restore_ap_state`
  re-runs for loads. Engagement mode is preserved (`s_active = s_unattended`: unattended sweeps keep
  driving, interactive requires a fresh Ctrl-A). A `CRAWL_AP_RUNLOG` "new_game reset: cleared=… …" line
  reports the leftover state being wiped.
- Small engine hooks: **`end.cc`** (death telemetry), **`initfile.cc`** (`-autopilot` CLI flag),
  **`prompt.cc`** (auto-answer yes/no for unattended play), **`package.cc`** (save-file path for
  snapshots), **`shopping.cc/.h`** (helpers the bot reads + **`shop_record_visited`**, B2)
  + **`player-stats.cc`**,
  **`stash.h`** (made `StashTracker::get_matching_stashes` public — visibility only — so the gear
  projection can run the whole-dungeon "everything seen" query), **`travel.cc`/`delay.cc`** (removed the
  `kbhit()` "Key pressed, stopping <run>" interrupt so a stray key / hand-stepping never aborts a
  multi-turn explore/travel/rest; genuine safety stops kept), **`Makefile`/`Makefile.obj`** (build
  `autopilot.o`).
- **`util/ap_tests/play_snapshot.sh`** — replay a snapshot by hand (copies it to a throwaway dir,
  launches crawl WITHOUT `-autopilot`).
- **`util/ap_tests/.debug/`** (gitignored) — live dump: `latest.txt` (current decision, atomic) +
  `decisions.jsonl` (ONE line appended per STATE-DUMP — i.e. per handoff / Ctrl-D / Ctrl-V /
  `AP_DUMP_EVERY` tick — NOT per autopilot decision; under normal copilot play you get one line per
  handoff) + **`state.json`** (the dashboard document, written on handoff/Ctrl-D).
  **`util/ap_tests/.snapshots/`** (gitignored) — immutable snapshot saves.
- **`util/ap_tests/dashboard/`** — the static browser dashboard (HTML+JS) + its Node static server;
  reads `state.json`.
- **`docs/superpowers/specs/`** — `…copilot-pivot` (current direction), `…c-auto-player`,
  `…autopilot-debug-harness`, `…skill-investment-projection`, `…stair-camp-avoid-reroute`.

## Build
`cd crawl-ref/source && make -j"$(nproc)"`. Incremental autopilot.cc-only builds are ~4s; keep it
that way (don't move autopilot state into widely-included headers or add `command_type` values).
One-time: `sudo apt install flex`; bundled Lua via `git submodule update --init contrib/lua`;
prebuild DBs once with `./crawl --builddb`.

## Run — copilot alongside a human game
**Use the root wrapper `./ap`** (no need to `cd` into `crawl-ref/source`); `./ap --help` documents
every subcommand + flag. It resolves its own dir, so it works invoked from anywhere.
```
./ap build                       # incremental build (cd + make -j$(nproc); --clean for full)
./ap run --seed 2                # build + launch a new game (player drives; def Mi/Fi/war axe)
./ap run --seed 3 --no-build     # launch with the existing binary
./ap run --autopilot --seed 2    # headless unattended -autopilot run
./ap dashboard --port 8080       # serve util/ap_tests/dashboard -> http://localhost:8080
./ap snapshots                   # list snapshots (name · place · turn · modified)
./ap restore newest              # restore a snapshot's save INTO crawl-ref/source/saves/,
                                 # then prints the 'ap run --no-build --name <name>' resume cmd
```
`run` flags: `--seed N` (def 2) `--species` (Mi) `--background` (Fi) `--weapon` ("war axe")
`--name` (def s<seed>) `--delay MS` (→`CRAWL_AUTOPILOT_DELAY`) `--autopilot` `--no-build`; anything
after `--` is passed straight to `./crawl`. All flags also read env (`AP_SEED`/`AP_SPECIES`/… ).
Raw equivalent (no wrapper): `cd crawl-ref/source && ./crawl -name s1 -species Mi -background Fi
-extra-opt-first "weapon=war axe" -seed 1`.
keys (in-game):
- **Ctrl-A** — **engage / resume the copilot** (runs until a handoff trigger, then auto-pauses and
  returns control); press again after handling a situation to resume. **FEATURE-2: it is a true
  TOGGLE** — pressing Ctrl-A *while the copilot is driving* STOPS it immediately (manual stop:
  disengage, print `⏸ Copilot stopped (Ctrl-A)`, write `state.json` with `handoff.trigger="manual_stop"`;
  NOT a danger, no suicide). The stop is honoured even mid multi-turn explore/travel/rest (a selective
  stop-key drain in `travel()` ends the run; stray keys are still ignored, never abort a run).
- **ESC** — **FEATURE-2: stop the copilot** while it is driving (same manual-stop path as Ctrl-A,
  `trigger="manual_stop"`, reason `manual stop (ESC)`). Only intercepted while the copilot is driving
  at the top-level prompt — menu/targeting ESC when the copilot is NOT driving behaves normally.
- **Ctrl-D** — **force-recompute every projection** (`autopilot_recompute_projections(true)`) then
  re-dump + rewrite `state.json`, without taking a turn — the **"refresh after I played some turns
  by hand"** key (tables/dashboard reflect NOW, not the last cached recompute); **also reports whether
  it is safe to resume** (re-evaluates the `resume` key, so after clearing a threat by hand the
  dashboard sub-banner flips GREEN when no `AP_HANDOFF_*` trigger is active — FEATURE-8).
- **Ctrl-V** — step the copilot one decision (debug); auto-dumps policy + why + threat + nav-memory to `latest.txt`.
- **Ctrl-T** — snapshot the exact situation to `util/ap_tests/.snapshots/seed<seed>_<place>_t<turn>/` (immutable).

Replay a snapshot by hand: `util/ap_tests/play_snapshot.sh [name]` (default: newest).
Set `CRAWL_AP_RUNLOG=<path>` to also get a narrative per-turn run-log (`<turn> [SYSTEM] text`; see
Env knobs). The dump reflects the decision AS COMPUTED — pre-execution for plain commands, post-hoc
for the `CMD_NEXT_CMD` act-then-return policies (quaff/berserk/travel); snapshot-before-step on a
suspicious turn to make those replayable.

## Autopilot architecture (how to improve it)
`autopilot_next_command()` → `_decide()` runs a fixed **priority of policies**; each returns a
`command_type`, `CMD_NO_CMD` to pass to the next, or `CMD_NEXT_CMD` if it performed a direct API
action. The dispatch order lives in `_decide()` — **to change behaviour, edit/insert a policy there.**
Each policy can call `_ap_why("…")` at its decision point so the reason shows in the dump (combat
target + descend stair instrumented; add more as needed).

**Principles:** read published state + issue ordinary commands / player-action APIs only (no
keystroke injection, no game-code hacks); never fight surrounded (keep a stair/corner to lure to);
eliminate stucks.

> **Copilot gating:** in copilot mode `_ap_danger()` pre-empts this whole chain — a danger trigger
> (unique / HP≤40% / tough pack / nasty foe / status / stuck) hands control to the player instead of
> acting. The chain below runs only for **bearable** situations; the `unique_reset` / `hunt_unique` /
> `rune_rush` policies are **demoted to handoff (FEATURE-6): they early-return unless their re-enable
> knob (`AP_UNIQUE_RESET` / `AP_HUNT` / `AP_RUNE_RUSH`, all DEFAULT OFF) is set**, so under default
> config they never fire — the demoted-tactic rows below describe LEGACY behaviour (re-enabled only).

> **FEATURE-3 (no autonomous consumables):** under default config (`AP_HANDOFF_CONSUMABLE` ON) the
> `survival` / `buff` / `retreat` self-use steps below (every quaff / scroll-read / teleport / Trog ·
> Okawaru buff·escape ability) **do NOT execute** — they ESCALATE to a handoff naming the item; the
> human decides. The descriptions below are the LEGACY action (what fires only with the knob OFF).

**Key tactics** (priority order): `survival` (cure poison / quaff heal **only with a hostile present** /
Trog's Hand / Berserk / **active fear+fog when surrounded** / teleport — **all escalate to handoff under
FEATURE-3, `AP_HANDOFF_CONSUMABLE` ON**) → `confused_hold` (never move
while confused; **FEATURE-4: confused with NO hostile in view → long-rest/wait the confusion out in
place (CMD_REST when hurt else CMD_WAIT) instead of falling through to explore — the engine refuses
confused movement, a 0-turn spin; gated on `AP_CONFUSED_REST`**) → **`beheld`** (mesmerised by a merfolk siren: the engine refuses every move that
increases distance to it, so peel/nav spin on refused away-moves → watchdog suicide. Take FULL control:
attack an adjacent foe in place / step TOWARD the beholder to close & kill it / else WAIT out the song
till it submerges) → `retreat` → **shout once + bounded
wait** to pull near-stair packs to the peelable arrival tile) → **`unique_reset`** *(DEMOTED, legacy
`AP_UNIQUE_RESET=1` only)* (on meeting a hostile unique e.g. Jeremiah: walk to the up-stair, ascend
WITHOUT it following → heal to full above → descend back and fight it fresh near the stair, isolated
from any pack; one reset per unique) → `stair_lure` →
`stairdance` (peel a pack 1-2 at a time up an up-stair) → **`break_los`** (vs a far ranged/caster: step
behind a wall that breaks its LOS, then wait for it to approach into melee. **REWORK-1 (B3): a foe counts
as ranged for break_los AND focus-fire ordering only if its MODELED incoming DPR > 0** (`_ranged_focus`/
`_ranged_incoming`); a "ranged" type whose damage is 0 vs us at range — only buffs/hexes, or fully AC-
absorbed — is no longer pillar-danced away from but simply engaged in melee (seed 2 D:1 wasted 38 break_los
decisions, 11 "then-sees 0/1 ranged", dithering vs a 0-incoming foe; now 0)) → `vs_summoner`/`reach_choke`/
`position` (funnel to a corridor/corner; **FEATURE-12: `reach_choke`/`position` now pick the candidate
tile MINIMIZING `_max_attackers_at` — qw's principled simultaneous-attacker count (move-retreat.lua
`attacking_monster_count_at`): flood each LOS hostile's reach set, greedy-assign one distinct slot each,
body-blocking modelled — tie-break the more enclosed tile, replacing the raw `_open_neighbors` heuristic.
**CLEAVE-HOLD (FEATURE-12, qw finding 6 `want_to_be_surrounded` + the move-tactics cleave guard):** with a
cleaving Axe, `_should_funnel()` returns false — `stairdance`/`stair_lure`/`peel_herd`/`reach_choke`/
`position` STAND DOWN and combat holds & cleaves in the open — when a real pack (≥2 within 6) is present,
EVERY foe is an individual comfortable `win` (none ranged/caster/kiter/unique/do-not-melee), AND the LOS-
aggregate is comfortably safe (turns-to-die vs combined incoming > 2× cleave-aware turns-to-clear). Else
funnel as before — never step away merely for being outnumbered when cleaving. Decision why `cleave-hold
(pack weak)`; off-switch `AP_NO_CLEAVE_HOLD`. `vs_summoner` is NOT gated (a replenishing flood still
funnels); `break_los` is NOT gated (ranged foes aren't cleave targets)) → `buff` (**escalates to handoff under FEATURE-3** —
Berserk/Finesse/Heroism; **FEATURE-13 BERSERK GATE (qw finding 13 / check_berserkable_enemies):**
autonomous Trog Berserk fires only when it MATERIALLY helps AND a foe will meet us in melee —
`_berserk_reachable_foe()` requires a hostile adjacent now or a mobile non-kiter that will close (NEVER
rage at a kiter/stationary/ranged-only/fleeing foe we can't reach — Berserk gives no ranged answer and
leaves us exhausted), and the material check requires a non-comfortable verdict / TOUGH+ threat / bleed
(don't burn rage on a comfortable surround we cleave anyway). Applied at BOTH the survival-surround gate
and the combat gate; **Might/Haste CONSERVED —
spent only on NASTY/high-threat/not-a-comfortable-win**; the **aggressive Might/Haste-on-a-unique spend
is DEMOTED (FEATURE-6)** — the one-Might-reserved-for-a-unique, the unique-only buff trigger, the
zero-reserve spend and the 40%-HP gate vs a unique fire ONLY with a legacy unique tactic re-enabled
(`AP_HUNT`/`AP_UNIQUE_RESET`); by default a unique hands off, so no autonomous unique buff) → `combat`
(**FEATURE-12 LAYERED TARGET PRIORITY (qw attack.lua `make_melee_attack` order):** summoner-first → (1)
`_is_los_danger` foes FIRST (qw monster-class.lua `los_danger`: dream sheep, glass eye, guardian serpent,
hellion, moth of wrath, torpor snail, draconian shifter, entropy weaver — kill the slow/torpor/howl/confuse
auras before plain foes) → (2) STAB opportunity (`find_player_stab_type != STAB_NO_STAB`: sleeping/
distracted/incapacitated = free huge-multiplier kill) → (3) orc priest/wizard/high-priest/sorcerer bumped
over plain orcs (`_is_orc_caster`, the smiter/buffer) → then the existing focus-ranged / kill-weakest
order; **rams THROUGH harmless butterflies** to reach the summoner; **waits for a
pure-melee foe to close so we strike first** when no ranged threat, but NOT vs a sleeping/fleeing/
incapacitated foe) → **`hunt_unique`** *(DEMOTED, legacy `AP_HUNT=1` only)* (pursue a kiting hostile
unique — e.g. Jeremiah — by its `mid` even out of LOS so it gets KILLED not abandoned; never leaves the
level while it's alive; ~400-turn budget) → `equip_gear` (jewel swaps compare a pack ring's add-value vs a worn ring's **removal**-value —
no A↔B ping-pong) → `shop`/`god`/**`rest`** (recover before exploring/descending; issues the engine's
**multi-turn long-rest `CMD_REST`** — the `'5'` rest-until-HP/MP-full run — NOT turn-by-turn waits, so one
rest decision heals many turns; only with no hostile in view + `can_rest_here` + observe-no-op cloud guard;
honours `AP_REST_PCT`. **FEATURE-13 REST-OFF-STATUS (qw finding 9, plans-rest.lua reason_to_rest; knob
`AP_REST_STATUS`, default ON):** when SAFE the rest policy ALSO waits off a pure-downside, self-DECAYING
debuff before exploring/descending — `marked` / temporary `corrosion` (DUR_CORROSION only, so ambient
slime/Dis corrosion never spin-waits) / `fragile` (vitrified) / `weak-willed` / `weakened` / `frozen` /
`barbed` / `attractive` / `silenced` (DUR_SLOW/DUR_EXHAUSTED already covered by post-berserk recovery).
Long-rest when hurt (heals + ticks the debuff) else `CMD_WAIT` ticks it out in place (always elapses a
turn → never spins), reusing the FEATURE-4 confused-rest plumbing. Decision why `rest: clearing <status>`;
surfaced in `state.json` `status_flags.clearing_debuff`) → **`read_id`**
(FEATURE-5, qw-style EAGER identification — runs as soon as safe (no hostile in LOS, can read, no cloud),
just above explore so a freshly-picked-up consumable is IDed before exploration resumes. TWO steps in qw
priority order: **(1) spend a scroll of identify** on the best unknown when one is held — **unid POTIONS
first** (FEATURE-3 forbids blind-quaffing, so a scroll of identify is the ONLY route to a known/usable
potion), then dangerous-to-blind-read scrolls (`_find_identify_target`); driven by the DIRECT player API
(`identify_item` + `dec_inv_item_quantity`), NOT `read()`, since a known identify scroll's read opens an
interactive item-menu that stalls headless play — and the blind-read blacklist STILL never blind-reads
SCR_IDENTIFY. **(2) blind-read the smallest menu-safe unid scroll** (`_find_smallest_unid_scroll` skips
enchant/brand/identify/amnesia/blinking/poison) — a deliberate single ID-read, accepted under FEATURE-3
because it only fires when nothing's in LOS (revealing teleport here is identification, not an escape).
The old quaff-ID-at-full-HP gamble is **GONE** (FEATURE-3). **Runs under `AP_HANDOFF_CONSUMABLE` ON**
(no longer stands down); off-switch `AP_NO_READ_ID`) → **`stair_zones`** (R4 —
clear a fresh level in R-radius ZONES anchored on its stairs: explore only within R of the anchor
stair → walk to the zone RIM and SHOUT (pull lurkers) → WAIT 5 turns for emergers (combat/
stairdance/R3-lure pre-empt and fight them near the escape stair) → next unworked stair; stairs
discovered later re-engage the routine; budget-abandons cleanly; REPLACES the old stair-nibble +
arrival-shout + stair-sweep, whose code and knobs are GONE) → **`stair_first`**
(chart each reachable downstair before full-explore) → **`explore`** → `descend`.

- **Harmless filter (`_ap_harmless`):** every hostile scan skips firewood **and butterflies**
  (`MONS_BUTTERFLY`); `_combat_step` rams onto a harmless tile (a 1-HP kill) to reach the monster
  behind a butterfly screen (Jeremiah). `break_los` ignores a unique/`BLINK_RANGE` foe (it kites and
  won't enter cover — buff+combat+hunt own it). Mirrors qw `is_harmless`.

- **Kiter filter (`_is_kiter`):** blink frog / swamp dragon / spriggan druid out-pace us, so combat
  SKIPS them at range (still cleaves when they end up adjacent) and `_nav_blocked_by_hostile` lets
  explore/descend route PAST them — chasing a blink frog forever (or waiting beside a flickering one)
  was the seed-1 Lair "not-moving" spin. `_mode_stair_lure` also stands down vs a `_blinker_swarm`.
  Kiters appear only in the Lair/Swamp, so the Dungeon path stays byte-identical.

- **Door-diagonal step (`_dir_cmd`):** DCSS refuses a diagonal move INTO/OUT of a door tile (a door
  sits in a wall gap). `_step_toward` used to issue that raw diagonal → silently refused (0 turns) →
  spin watchdog suicide (peel_herd at a Lair:3 up-stair door). `_dir_cmd` reroutes a door-diagonal to
  an orthogonal step. `peel_herd` also picks only a `_nearest_reachable_feat` stair (one engine
  `fill_travel_point_distance` flood) so it never steps toward a walled-off stair.

- **Spawn-weighted whole-level metric (FEATURE-6, `_spawn_population`):** the gear/skill metric is no
  longer scored vs ONE curated archetype monster — dieR/killR are EXPECTED VALUES over the level's
  SPAWN POPULATION. For every monster that can spawn at the current `branch:depth` (the engine
  `mon-pick spawn_weights_at()` table, reused from FEATURE-5) we compute our per-monster dieR_m /
  killR_m with the same RNG-free fight model, multiply by its normalized spawn probability p_m, and
  SUM: `killR = Σ p_m·killR_m`, `dieR = Σ p_m·dieR_m` ("how do I stand vs this whole level"). This
  drives `_proj_score` for ALL domains. **Keying is still MONOTONIC-DEEPEST** (the population is built
  at the deepest depth reached in the branch, cached per `(branch,depth)`), so stairdancing across a
  depth band does not flip the tables — exactly as the old archetype. **PERF CAP:** keep the smallest
  prefix covering ≥95% of the spawn weight (table is sorted most-likely-first) with a hard `SPAWN_MAX=24`
  backstop; the dropped rare tail is renormalized away (`SPAWN_COVER`/`SPAWN_MAX` in `_spawn_population`).
  Per-monster `dieR_m`/`killR_m` are capped MONOTONICALLY via `min(999, …)` (NOT the old
  `inc>eps ? hp/inc : 999` branch, which is discontinuous and, averaged over a population, let a
  near-harmless borderline monster's cliff-crossing inject a phantom identical metric jump that tied
  unrelated skills). **Skill switcher has hysteresis** (`AP_SKILL_MARGIN`, default 1.5): keep the
  current focus until another skill beats it by the margin, so XP concentrates to a breakpoint instead
  of thrashing Axes/Fighting/Dodging (the split-XP low-accuracy death — missed a 16-HP iguana at D:3).
  NB: vs a whole-level expectation a well-developed MiFi that already one-shots most spawns (tiny killR)
  correctly values marginal SURVIVAL — so the favoured skill can shift offense→defence relative to the
  old single-archetype metric; this is the intended new behaviour, not churn (acting stays stable).

- **Explore = the engine's own `CMD_EXPLORE` only** (greedy: visits + grabs item piles, routes
  natively). A level is marked **`cleared`** when autoexplore reports "Done exploring." (a zero-turn
  no-op). Descend is gated on `cleared`, so the bot fully explores before descending. (The old custom frontier flood + stair-sweep are REMOVED.) **Bulletproof
  clear:** if only-UNREACHABLE places remain AND a cloud is on the level, explore WAITS (bounded ~20
  turns, when not standing in the cloud) for the (transient) cloud to dissipate before accepting
  cleared — a lingering poison/fire cloud no longer leaves a level "partially explored". The
  read-to-ID routine **never blind-reads a cloud/menu scroll** (`SCR_POISON`/immolation/enchant/
  identify/etc.), the root cause of the seed-1 D:1 self-poison-cloud partial-explore bug.
  **FEATURE-15 RIGOROUS EXPLORED GATE (qw goals.lua `explored_level`/`have_all_stairs`; knob
  `AP_STRICT_EXPLORED`, default ON):** before accepting "Done exploring." as `cleared`, verify every
  GENERATED stone up- AND down-stair (qw `num_required_stairs`: 3 up + 3 down on a connected-branch
  interior level; 0 up at a branch top, 0 down at a branch bottom; 0 for portal/Abyss/Pan/Tomb/Hells)
  is SEEN in map memory AND TRAVEL-REACHABLE (`_ap_strict_explored`, one engine flood). If a required
  stair is unseen/unreachable, **keep CHARTING** — travel to the nearest reachable stone stair not yet
  walked up to (visiting one reveals its surroundings, which can expose the connection to the missing
  stair) — instead of descending prematurely past a vault-hidden branch/loot. **Bounded
  (`AP_STRICT_BUDGET`, default 300 turns/level):** when no reachable uncharted stair remains OR the
  budget is spent, accept `cleared` anyway and LOG why (`cleared (strict)` vs `cleared (budget-accepted:
  <gap>)`) — never spins/deadlocks. Common case (full autoexplore already saw+reached all 6 stone
  stairs) passes instantly = zero overhead. Surfaced in `state.json` `raw.nav`
  (`strict_explored`/`strict_gap`/`clear_label`).
- **Unified benefit projection (default ON):** ONE pipeline drives skills + all gear. Over a set of
  **domains** — `Skills`, the 6 armour slots (`Body`/`Offhand`(shield)/`Helmet`/`Gloves`/`Boots`/`Cloak`),
  `Weapon`, and the two jewellery slot-types (`Ring`/`Amulet`) — it runs
  **enumerate → project → score → render → act** (`AP_DOMAINS[]`, `_enumerate_domain`/`_project_cand`/
  `_render_domain`/`_recompute_all_domains`). Shared stat vector `proj_stats` + one scorer `_proj_score`
  = `w_surv·ΔdieR + w_kill·ΔkillR + w_res·net-new-resist` (weights `AP_W_SURVIVE`/`AP_W_KILL`/`AP_W_RESIST`
  = 1/20/0.5; the old `AP_SKW_*`/`AP_ARM_*` names still work as aliases). **dieR/killR are SPAWN-WEIGHTED
  whole-level expectations (FEATURE-6):** dieR = `Σ p_m·(HP/incoming-DPR_m)`, killR = `Σ p_m·(HP_m/our-DPR_m)`
  summed over the level's spawnable monsters at our defences (see `_spawn_population` above) — NOT a single
  curated archetype.
  - **Projection mechanism per domain:** skills inject +N skill-points (`_project_skill`); armour +
    weapon **content-swap** the worn/wielded `item_def` in place, read the engine getters, restore
    (exact, RNG-free; analytic AC/EV/SH for empty armour slots). A **two-hander** drops the offhand, so
    we analytically zero the shield's SH and add its EV back before computing dieR. **Weapons are
    melee-only** (`OBJ_WEAPONS` ∩ `is_melee_weapon`; ranged + magic staves `OBJ_STAVES` are never
    enumerated). **Jewellery is NOT projected** (ring/amulet effects are baked into `you.stat[]` at
    equip time, invisible to the content-swap) — it is scored by the `_jewellery_score` heuristic.
  - **WEAPON BRAND SUITABILITY GATES (FEATURE-11, qw `equipment-compare.lua weapon_value` brand block):**
    the content-swap reads the engine DPR getters — which capture base damage / enchant / slaying AND the
    SPEED & HEAVY *delay* multipliers (`weapon_adjust_delay`), so **speed is valued purely by its DPR
    gain (no extra bonus)** — but NOT brand-conditional damage / lifesteal / banish / smite effects
    (`_our_perhit_damage` reads `property(PWPN_DAMAGE)` raw). `_project_cand` therefore post-adjusts the
    weapon score by `_weapon_brand_score(cand) − _weapon_brand_score(worn)` (marginal model, so keeping a
    vampiric axe is not undone by a plain higher-base axe's tiny killR edge), with the
    population-dependent brands weighted by the **share of susceptible spawns** at the current `branch:depth`
    (`_brand_shares` over the FEATURE-6 spawn population via `get_monster_data` holiness/resists — strictly
    better than qw's branch heuristic): **distortion → HARD-EXCLUDED** (`excluded` flag, never the winner
    however high its raw DPR — self-banish/teleport risk); **holy wrath → 5·(undead+demon share)** (≈0 on
    early D); **vampirism → 5·(living share)** (zero vs undead/demon/construct); **draining → 0.75·(1−undead/
    demon/nonliving share)**; **venom → 0.5·(1−poison-immune share)**; **flaming/freezing/electrocution →
    0.75·(1−resistant share)** (their brand damage isn't in the DPR getter); **heavy → both halves captured
    in killR** — the ×3/2 delay via `melee_attack_delay`, the ×9/5 base damage via the projection-only
    `s_proj_base_dmg_mult` in `_project_weapon_stats` (reset to 1.0 so it never leaks to live combat) — so
    no flat bonus; **pain/antimagic → 0** (no Necromancy / no MP for a Trog MiFi); spectral/penetration/
    protection port qw's flat bonuses. Each weapon row carries an `ego_note` chip (`distortion: excluded`,
    `vampiric: x1.00 (living 100%)`, …) surfaced in `state.json` `projection.rows[].ego_note` + the dashboard
    panel-3 weapon rows; `AP_EQUIP_DIAG` logs the note. (`_weapon_brand_score` is the sole brand gate; it
    amplifies/excludes, never fabricates DPR.)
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
  - **Table:** one shared `-- BENEFIT PROJECTION (spawn-weighted vs <branch:depth>, N spawns; w_surv/kill/res = …) [known: N id + M unid] --`
    header (FEATURE-6 — the old single-archetype "yardstick" wording is gone), then one aligned, headered block per domain. The **currently-worn/wielded piece(s) are listed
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
    raw heuristic — a separate purchasing concern.) **REWORK-1 (B4): `_jewellery_score` DISCOUNTS resist
    pips already supplied by worn gear** (`_resist_pip_value`): rF/rC/rPois/rCorr read the engine getter
    (`player_res_*`, backing out the ring's own +1 when it is the worn instance) so the FIRST effective pip
    is full value and duplicates only a small residual (rF/rC 15→5→2, rPois 25→4, rCorr 12→2); willpower
    discounts to 4 when another willpower ring is worn (`_worn_willpower_rings`, gear-only — innate XL/species
    WL ignored). A 2nd ring of protection-from-cold now reads 5 (not 15) while one is worn — worn stays 15.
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
- **Anti-stuck watchdog** (USER RULE, copilot-mode change): a stuck loop (confined+XP-starved for
  `AP_STUCK_TURNS`, or a busy-spin) now **HANDS OFF to the player** (the `AP_HANDOFF_STUCK` trigger)
  instead of suiciding — a stuck character is the player's to rescue, not to kill. Still: a hidden
  reroute masks bugs, so don't reroute — pause and fix the real nav gap in the responsible policy.
  (The old `trapped`-record SUICIDE remains available for unattended/legacy `-autopilot` runs behind
  a knob, OFF by default.) **FEATURE-15 ESCAPE-HATCH (qw plans-stuck.lua; knob `AP_STUCK_HATCH`,
  DEFAULT OFF, unattended/legacy only):** when the watchdog would fire AND the knob is set, try qw's
  self-rescue ladder (`_ap_stuck_hatch`) BEFORE the normal stuck handling — (1) standing on an escape
  hatch → take it; (2) travel to a known reachable escape hatch (up preferred, then down) and take it
  on arrival; (3) a bounded ≤50-step deterministic wander (RNG-free, rotates the 8 compass dirs) to
  break a local pocket — then fall back to normal handling (handoff in copilot / terminate in
  unattended) if the ladder can't act. With the knob unset the ladder is never invoked → the default
  stuck path is **byte-identical**.

## Env knobs
> **R6 KNOB REGISTRY:** every knob below is registered in `AP_KNOBS[]` (autopilot.cc) with its
> default + description; `state.json raw.config` is GENERATED from that table with live values
> (env-set knobs flagged), so the dashboard debug panel is the authoritative, never-stale list.
> Add a new knob in exactly one place. The doc sections below stay as the narrative reference.
- **Debug/run:** `CRAWL_AP_DEBUG_DIR` (dump dir, default `../../util/ap_tests/.debug/`),
  `CRAWL_AP_SNAP_DIR` (snapshots), `CRAWL_AUTOPILOT_DELAY=<ms>` (pace; the ONLY way to set the
  per-decision delay alongside the `./ap --delay` wrapper flag — there is no in-game adjust key;
  surfaced as `state.json` `raw.config.delay_ms`), `CRAWL_AUTOPILOT_FAST=1`
  (no rendering), `CRAWL_AUTOPILOT_TELEMETRY=<path>` (JSONL telemetry; keep ON consistently — not
  RNG-pure), `CRAWL_AP_MAX_TURNS` (hard cap), `AP_STUCK_TURNS` (watchdog),
  `CRAWL_AP_CHECKPOINT_TURNS` (auto-snapshot cadence, default 200; 0 disables — set 0 for
  unattended sweeps so `.snapshots` isn't filled), `CRAWL_AP_IDLE_CAP` (QA-2; default 200 — on an
  UNATTENDED `-autopilot` run, the number of idle main-loop iterations after a handoff with no human
  to resume before the run terminates CLEANLY through the TERMINATE end-state dump instead of spinning
  forever on EOF; 0 disables the guard; inert in interactive Ctrl-A play),
  `CRAWL_AP_RUNLOG=<path>` (human-readable
  per-turn event log: `<turn> [SYSTEM] text`; systems GAME/DAMAGE/ENEMY/DECISION/EQUIP/SKILL/FEATURE/
  ZONE/CLEAR (FEATURE = newly-known portals/branches/Temple/altars from map memory; ZONE = per-stair zone routine; CLEAR = level marked cleared) + an end-state dump
  (INVENTORY/WORN/TABLES + NAV census) on death AND on watchdog/terminate (incl. the QA-2 headless
  handoff-idle self-exit), prefixed DEATH/TERMINATE; off when unset).
- **Benefit projection (shared):** `AP_W_SURVIVE` / `AP_W_KILL` / `AP_W_RESIST` (unified score weights,
  default 1 / 20 / 0.5; old `AP_SKW_SURVIVE`/`AP_SKW_KILL`/`AP_ARM_RESIST` honoured as aliases),
  `AP_ARM_RECONSIDER_TURNS` (200; recompute cadence for ALL domains), `AP_SKILL_PROJECT_XP` (override the
  +N skill-points), `AP_SKILL_MARGIN` (1.5; skill-switch hysteresis — a new skill must beat the current
  focus by this to switch, stops XP-splitting thrash). `AP_NO_AUTO_SKILLS` reverts skills to engine training; `AP_NO_ARMOR_PROJ` keeps every
  table but stops the acting (equip/wield/wear/drop) across all gear domains.
- **Copilot handoff (all default-ON; set to DISABLE that trigger):** `AP_HANDOFF_UNIQUE` (hostile
  unique in LOS), `AP_HANDOFF_CASTER` (FEATURE-9 — hostile in LOS whose type ∈ qw's curated
  `hand_monsters` caster/smite/torment/drain/hex/banish set → handoff `dangerous caster: <name>`;
  catches the spell-killers the melee DPR model can't see), `AP_HANDOFF_HP_PCT` (HP% gate, default 40),
  `AP_HANDOFF_THREAT` (tough-pack aggregate-threat cutoff BASE; FEATURE-13 XL-scales it ×1.0 (XL≤7) →
  ×2.0 (XL≥10) per qw high_threat_level — early caution kept, late false handoffs cut), `AP_HANDOFF_NASTY` (nasty/out-of-depth
  single foe; FEATURE-9 SCARY AMPLIFICATION folds into this — a curated `scary_monsters` foe below its
  XL threshold and under-resisted shrinks the effective die margin, flipping a borderline raw-win to a
  handoff annotated `(rF gap)`/`(out-of-depth)`; there is NO separate scary off-knob, it rides
  `AP_HANDOFF_NASTY`), `AP_HANDOFF_STATUS`
  (mesmerised/confused/paralysed/petrifying/heavy-poison/heavy-corrosion; FEATURE-10: poison/corrosion
  fire on the engine PROJECTION not a stack count — poison when `poison_survival() <= hp − AP_POISON_MARGIN`
  (default 60, qw plan_cure_bad_poison), corrosion at `corrosion_amount()>=16` or `>=12 & HP<70%` (qw
  plan_cancellation); knob `AP_POISON_MARGIN`), `AP_HANDOFF_STUCK` (stuck → hand off, the
  watchdog replacement), `AP_HANDOFF_CONSUMABLE` (FEATURE-3 — never autonomously quaff a potion /
  read·zap a teleport·fear·fog·blink·unid scroll / invoke a buff·escape ability; escalate instead. NOTE
  (FEATURE-5): the `read_id` ID routine is EXEMPT — it runs under this knob ON (deliberate identification,
  not an escape), but still never blind-quaffs a potion; set 0 to restore legacy autonomous self-use),
  `AP_HANDOFF_FELL` (FEATURE-3 —
  unexpected level change not via a deliberate `>`/`<` = shaft/portal/trap fall → hand off),
  `AP_HANDOFF_INVIS` (FEATURE-3 — a sensed-but-invisible hostile nearby → hand off).
  `AP_SUICIDE_ON_STUCK` re-enables the legacy suicide (unattended runs only).
  **R2 monster memory:** `AP_NO_MEM` (disable the out-of-LOS monster memory entirely),
  `AP_MEM_WINDOW` (turns a remembered out-of-sight foe keeps the unique/caster trigger active /
  counts as "near", default 30). **R3 lure loop:** `AP_NO_LURE_CYCLE` (disable the stair-lure kill
  cycle + both stances), `AP_STANCE_DIAG` (log stance predicates).
  **`AP_CONFUSED_REST`** (FEATURE-4, default ON — a CONFUSED-status exception to `AP_HANDOFF_STATUS`:
  confused with NO hostile in LOS ⇒ don't hand off, long-rest/wait the confusion out in place and
  resume; confused with a hostile in LOS, or any other affliction, still hands off. Set 0 to restore
  the old confused→handoff).
  **`AP_REST_STATUS`** (FEATURE-13, default ON — when SAFE the `rest` policy waits off pure-downside,
  self-decaying debuffs (marked / temp corrosion / fragile / weak-willed / weakened / frozen / barbed /
  attractive / silenced) before exploring/descending, why `rest: clearing <status>`; set 0 to skip
  straight to explore while debuffed).
- **Headless dump:** `AP_DUMP_EVERY=N` writes the full state dump (incl. the unified benefit-projection
  table) to `latest.txt` every N autopilot decisions (the Ctrl-V/D keys never fire under `-autopilot`).
- **Demoted win-at-all-costs tactics (FEATURE-6; all DEFAULT OFF — the inverse of `AP_HANDOFF_*`: set
  the knob to a true-ish value to RE-ENABLE the legacy solo-runner tactic; otherwise the condition hands
  off):** `AP_RUNE_RUSH` (Lair-subbranch rune B-line), `AP_HUNT` (pursue a kiting hostile unique to the
  death, incl. cross-level by `mid`), `AP_UNIQUE_RESET` (stair-reset + heal + Might before fighting a
  unique — the Jeremiah kill tactic). The same `AP_HUNT`/`AP_UNIQUE_RESET` also re-enable the aggressive
  Might/Haste-on-a-unique spend in the buff policy (zero-reserve Might, unique-only buff trigger, 40%-HP
  gate vs a unique). Gate is `_legacy_tactic_on()`, independent of the handoff toggles. (Legacy off-name
  aliases `AP_NO_RUNE_RUSH`/`AP_NO_HUNT`/`AP_NO_UNIQUE_RESET` are GONE — these tactics are off by default.)
- **Tactic toggles (A/B):** `AP_NO_STAIRDANCE`, `AP_NO_CHOKE`,
  `AP_NO_LURE`, `AP_NO_PORTAL`, `AP_NO_JEWEL`, `AP_LAIR_XL`, `AP_REST_PCT`,
  `AP_NO_CLEAVE_HOLD` (FEATURE-12: force the funnel/peel policies on even with a cleaving Axe vs a weak
  pack — restores the always-funnel behaviour; otherwise combat holds & cleaves a weak pack in the open).
- **2026-06 fix toggles (all default-ON; set to DISABLE):** `AP_NO_WAIT_APPROACH` (combat wait-for-
  melee-to-close), `AP_NO_LOS_BREAK` (break-LOS vs ranged/caster), `AP_NO_HEAL_GATE` (require a hostile
  before quaffing heal/curing), `AP_NO_BUFF_GATE` (Might/Haste only on real threat), `AP_NO_ACTIVE_ESCAPE`
  (read known fear/fog when surrounded), `AP_NO_READ_ID` (safe blind read-to-ID), `AP_NO_STAIR_FIRST`
  (chart downstairs before full-explore). (The
  `hunt_unique` / `unique_reset` tactics moved to the **Demoted win-at-all-costs tactics** bullet above
  — now DEFAULT OFF, re-enabled by `AP_HUNT` / `AP_UNIQUE_RESET`.) The butterfly/harmless filter, the
  ram-through, the jewel removal-value comparison, the Might reserve, and the never-blind-read-a-cloud/
  menu-scroll guard are always on (strictly correct).
- **Stair-zones (R4):** `AP_NO_ZONES` (disable the stair-zone clear routine), `AP_ZONE_R` (zone
  radius around each stair, default 12), `AP_ZONE_WAIT` (post-shout wait turns, default 5),
  `AP_ZONE_BUDGET` (per-level turn backstop, default 800). (Old `AP_NO_NIBBLE`/`AP_NIBBLE_*`,
  `AP_NO_SHOUT_ARRIVAL`, `AP_SWEEP`/`AP_SWEEP_R` are GONE with their routines.)
- **Strict explored / stuck-hatch (FEATURE-15):** `AP_STRICT_EXPLORED` (default ON — rigorous
  all-stone-stairs-seen-and-reachable gate before accepting `cleared`; set 0 to accept on plain
  "Done exploring." with label `no-strict-gate`), `AP_STRICT_BUDGET` (per-level charting turn
  backstop, default 300; at budget accept `cleared` as `budget-accepted: <gap>`). `AP_STUCK_HATCH`
  (DEFAULT OFF, unattended/legacy only — try the escape-hatch self-rescue ladder before the normal
  stuck handling; with it unset the default stuck path is byte-identical).
- **Diagnostics (→ telemetry):** `AP_SPIN_DIAG`, `AP_COMBAT_DIAG`, `AP_DESCEND_DIAG`, `AP_MAPDUMP`,
  `AP_ALTARDUMP`, `CRAWL_AP_NOMODEL` (verify the fight model is RNG-free), `CRAWL_AUTOPILOT_LOG`.
- **Equip projection (→ run-log, `CRAWL_AP_RUNLOG`):** `AP_EQUIP_DIAG` logs every gear-domain
  candidate's `dieR/killR/score` (+ armour resist pips, + jewel add/worn value, + berserk flag) each
  recompute — the tool that root-caused the ring-swap (add-vs-worn baseline) + weapon-berserk churns.
