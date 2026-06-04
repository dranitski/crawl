# Unified Benefit-Projection (skills + armour + weapons + jewellery) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Refactor the autopilot's skill + armour benefit-projection code into ONE shared pipeline (stat-vector → score → render → act), add **weapon** and **jewellery** domains, replace the fabricate-a-copy materialize HACK with a **true-move** (`level_excursion`, zero duplicates), and make **Ctrl-D force-recompute** every projection before dumping.

**Architecture:** A single `proj_stats` stat-vector + one `_proj_score()` + one domain-dispatched enumerate/project/render/act, switching on a `proj_kind` only where projection/columns/action genuinely differ. Skills project via skill-point injection; armour/weapon via in-place content-swap of the worn/wielded `item_def` (read engine getters, restore); jewellery via the existing `_jewellery_score` heuristic (no stat projection — its effects are baked into `you.stat[]` at equip time and the content-swap can't see them). Candidate enumeration is the whole-dungeon stash search (`StashTrack.get_matching_stashes`, the Ctrl-F `..` query) + inventory; the winner is materialized by truly moving the physical floor item into the pack.

**Tech Stack:** C++ (DCSS 0.34.1 engine), single-file change in `crawl-ref/source/autopilot.cc` (+1 line `main.cc`, +1 decl `autopilot.h`, doc in `CLAUDE.md`). Build: `cd crawl-ref/source && make -j"$(nproc)"`. **No unit-test harness** — per `CLAUDE.md` the project tunes by hand against live play; each task's verification is **a clean build + a targeted live-run / `latest.txt` dump inspection** (the project's actual verification method), not pytest.

**Scope decisions (locked by the user):**
- **Full spec-literal unification** (one generic pipeline; skill + armour rewritten onto it), not an additive shim.
- **Weapons:** any melee weapon type and combination, **including two-handers** (analytic shield-loss), **excluding ranged weapons and magic staves** (enumerate `OBJ_WEAPONS` ∩ `is_melee_weapon`; `OBJ_STAVES` is a separate base type and is never enumerated).

---

## Source-of-truth API facts (verified against the 0.34.1 tree — do not re-derive)

- `level_excursion` — `files.h:111`. `level_excursion le; le.go_to(level_id);` switches `env`/the loaded level in-memory; the **destructor restores** the original level (only if it ever changed). No turn cost, no player movement. Canonical remote-access usage: `stash.cc:1665` (`level_excursion le; le.go_to(res->pos.id); …res->pos.pos`).
- `stash_search_result` (`stash.h:118`) has `level_pos pos` (→ `pos.id` is a `level_id`, `pos.pos` is a `coord_def`) and `item_def item`. **The coord is already available in the search results** — current code throws it away (keeps only `pos.id`).
- `StashTracker::get_matching_stashes(const base_pattern&, vector<stash_search_result>&, bool curr_lev=false)` — `stash.h:275`. `StashTracker::update_stash(const coord_def&)` — `stash.h:257`. Global instance is `StashTrack`.
- `destroy_item(int dest, bool never_created=false)` (`items.h:93`, impl `items.cc:636`): `unlink_item(dest)` (removes from `env.igrid` linkage) then `destroy_item(env.item[dest], …)`. `destroy_item(item_def&, bool)` (`items.cc:622`) **only** sets `UNIQ_NOT_EXISTS` for unrandarts when `never_created==true`, else just `item.clear()`. It does **not** call `item_was_destroyed`/xom hooks. → **Use `destroy_item(link_index, /*never_created=*/false)`**: unlinks from the grid AND leaves unrandart status intact (we are moving the artefact into the pack, so it still exists).
- `move_item_to_inv(item_def& item, bool quiet=false)` (`items.h:68`) — overload 1, adds a copy to `you.inv`, **does not** set `you.turn_is_over` (the existing `_ap_summon_item` relies on this as zero-turn). Returns false only if the pack is full.
- Item-stack walk at a coord (manual link idiom, no iterator needed): `for (int o = env.igrid(c); o != NON_ITEM; o = env.item[o].link)`. `env.igrid(coord_def)` accessor confirmed at `items.cc:680`. `NON_ITEM` = `defines.h:70`.
- `identify_item(item_def&)` — `items.h:98`, sets `ISFLAG_IDENTIFIED`, zero-turn.
- `you.weapon()`, `you.shield()`, `you.offhand_item()` — `player.h:739-742`. `you.hands_reqd(const item_def&)` → `HANDS_TWO`/`HANDS_ONE` (`player.h:746`). `is_melee_weapon(const item_def&)` / `is_range_weapon(const item_def&)` — `item-prop.h:159/178`. `OBJ_WEAPONS`/`OBJ_STAVES` distinct (`object-class-type.h`).
- `unequip_item(item_def& item, bool msg=true, bool skip_effects=false)` — `player-equip.h:139`. `try_equip_item(item_def&)` — `item-use.h:56`. `can_equip_item`, `get_armour_slot`, `get_first_slot_item`, `item_is_equipped`, `equip_slot_name(slot,bool)` all used by existing code (unchanged).

## Existing code map (line numbers as of this plan; re-grep before editing — they shift as you edit)

| Symbol | Lines | Role |
|---|---|---|
| `_our_raw_dpr` / `_our_dpr_vs` / `_our_to_hit_pool` / `_our_perhit_damage` | 701/708/440/682 | our offense (reuse unchanged) |
| `_depth_archetype` / `archetype_info` / `_archetype` | 718/735/740 | yardstick (reuse) |
| `_archetype_incoming_dpr_def` / `_archetype_incoming_dpr` | 760/789 | incoming DPR vs our (proj) defences (reuse) |
| `skill_benefit` / `_read_skill_stats` / `_project_skill` | 797/809/840 | **replace** read_skill_stats with `_read_stats`; keep skill-injection |
| `_project_xp_n` / `_allowed_skills` / `_skw` / `_skill_score` | 825/864/885/899 | reuse; `_skill_score`→`_proj_score` |
| `_current_trained_skill` / `_maybe_switch_skill` | 907/924 | switcher (keep; re-home render) |
| `s_skill_table` / `s_armor_table` / `_render_skill_table` / `_append_skill_projection` | 964/965/968/1028 | **replace** with unified renderer + per-domain cache |
| `AP_ARMOUR_SLOTS` / `arm_res` / `_arm_res` | 1050/1054/1055 | reuse |
| `_proj_ac_contrib`/`_proj_shield_raw_sh`/`_proj_shield_ev_pen`/`_proj_body_ev_pen` | 1070-1099 | analytic empty-slot deltas (reuse) |
| `arm_proj` / `_project_armour` | 1109/1117 | **fold** into unified `_project_cand` |
| `arm_cand` / `arm_winner` / `s_arm_winners` | 1177/1189/1195 | **replace** with `proj_cand` / `proj_winner` |
| `known_item` / `_all_known_items` | 1198/1203 | **extend** to carry `level_pos` |
| `_collect_slot_candidates` | 1223 | **generalise** to `_enumerate_domain` |
| `_render_armor_table` / `_armour_known_sig` / `_maybe_recompute_armor` / `_append_armor_projection` | 1265/1367/1384/1404 | **replace** with unified recompute/render |
| `_body_ac`/`_weapon_value`/`_jewellery_score` | 2848/2855/2884 | reuse `_jewellery_score`; `_weapon_value` used for unarmed fallback |
| `_same_piece` / `_ap_summon_item` / `_ap_drop_one_armour_spare` | 2910/2923/2941 | keep `_same_piece`; **delete** `_ap_summon_item`; generalise drop |
| `_policy_equip_armor` / `_policy_gear` | 2957/3006 | **replace** with `_policy_equip_gear` |
| `autopilot_dump_state` | 4929 | call recompute(force) path; concat per-domain caches |
| `_decide` skill/armour call sites | 5231/5237 | route through `autopilot_recompute_projections(false)` |
| `_decide` dispatch (`equip_armor`,`gear`) | 5443-5446 | route to `_policy_equip_gear` |
| `autopilot_next_command` decl block | autopilot.h | add `autopilot_recompute_projections` decl |
| Ctrl-D handler | `main.cc:2821` | force-recompute before dump |

---

## Task 1: Capture floor coordinates end-to-end (prep for true-move)

**Why first:** the true-move needs the item's `level_pos` (level + coord). The search results already carry it; we just stop discarding the coord. Pure plumbing, **no behaviour change** — proves the build stays green and the armour table is byte-identical before we touch logic.

**Files:**
- Modify: `crawl-ref/source/autopilot.cc` (`known_item` ~1198, `_all_known_items` ~1203, `arm_cand` ~1181, `_collect_slot_candidates` ~1251/1256, `arm_winner` ~1189, `_render_armor_table` loc/winner ~1331/1355, `_policy_equip_armor` ~2981).

- [ ] **Step 1: Extend `known_item` to carry a `level_pos`.**

Replace (`autopilot.cc:1198`):
```cpp
// A known gear item, from inventory or the whole-dungeon stash search.
struct known_item { item_def it; level_id lev; bool in_inv; };
```
with:
```cpp
// A known gear item, from inventory or the whole-dungeon stash search.
// `where` is the physical location (level + coord) so the true-move can fetch it;
// for inventory items `where` is just our position (never materialised).
struct known_item { item_def it; level_pos where; bool in_inv; };
```

- [ ] **Step 2: Capture the coord in `_all_known_items`.**

Replace the body (`autopilot.cc:1205-1214`):
```cpp
    for (int i = 0; i < ENDOFPACK; ++i)
        if (you.inv[i].defined())
            out.push_back({ you.inv[i], level_id::current(), true });

    text_pattern matchall(".", true);                 // matches every (non-empty) name
    vector<stash_search_result> res;
    StashTrack.get_matching_stashes(matchall, res);    // all levels, "everything seen"
    for (const stash_search_result &r : res)
        if (r.item.defined() && !r.shop)               // skip shop stock + features
            out.push_back({ r.item, r.pos.id, false });
```
with:
```cpp
    for (int i = 0; i < ENDOFPACK; ++i)
        if (you.inv[i].defined())
            out.push_back({ you.inv[i], level_pos(level_id::current(), you.pos()), true });

    text_pattern matchall(".", true);                 // matches every (non-empty) name
    vector<stash_search_result> res;
    StashTrack.get_matching_stashes(matchall, res);    // all levels, "everything seen"
    for (const stash_search_result &r : res)
        if (r.item.defined() && !r.shop)               // skip shop stock + features
            out.push_back({ r.item, r.pos, false });   // r.pos = level_pos (level + coord)
```

- [ ] **Step 3: Carry the `level_pos` through the candidate + winner structs.**

In `arm_cand` (`autopilot.cc:1181`) replace `level_id  lev;` with `level_pos where;`. In `arm_winner` (`autopilot.cc:1189-1194`) add a `level_pos where;` field after `item_def it;`.

- [ ] **Step 4: Thread it through `_collect_slot_candidates`.**

The lambda signature becomes `auto consider = [&](const item_def &it, level_pos where, bool inv)`; every `c.lev = lev;`/`nc.lev = lev;` becomes `c.where = where;`/`nc.where = where;`; the call site `consider(k.it, k.lev, k.in_inv);` becomes `consider(k.it, k.where, k.in_inv);`.

- [ ] **Step 5: Fix the display location string + winner capture in `_render_armor_table`.**

`const string loc = c.in_inv ? "pack" : c.lev.describe();` → `const string loc = c.in_inv ? "pack" : c.where.id.describe();`.
When pushing the winner (`autopilot.cc:1354-1356`), also set `aw.where = cands[best_i].where;`.

- [ ] **Step 6: Keep `_policy_equip_armor` compiling (still uses `_ap_summon_item`).**

No change needed here yet — Task 2 swaps the call. Confirm `_armour_known_sig`'s stash walk (uses `r.item`, not `r.pos.id`) is untouched.

- [ ] **Step 7: Build.**

Run: `cd crawl-ref/source && make -j"$(nproc)" 2>&1 | tail -20`
Expected: `autopilot.o` recompiles, links clean, no errors/warnings about `known_item`/`arm_cand`.

- [ ] **Step 8: Verify no behaviour change.**

Run a few decisions and inspect the dump table is unchanged in shape:
```
cd crawl-ref/source
CRAWL_AP_MAX_TURNS=400 AP_DUMP_EVERY=200 ./crawl -name t1 -species Mi -background Fi \
  -extra-opt-first "weapon=war axe" -seed 1 -autopilot >/dev/null 2>&1
sed -n '/ARMOR BENEFIT PROJECTION/,/^$/p' ../../util/ap_tests/.debug/latest.txt
```
Expected: the armour table renders as before (location column now shows the branch:depth from `where.id`, identical text to the prior `lev.describe()`).

- [ ] **Step 9: Commit.**
```bash
cd /home/agent/repos/crawl
git add crawl-ref/source/autopilot.cc
git commit -m "Projection: candidates carry level_pos (coord) for the upcoming true-move"
```

---

## Task 2: True-move materialize `_ap_take_item` (replaces the fabricating `_ap_summon_item`)

**Why:** the spec's central correctness requirement — "Summon" must *remove the item from wherever it is* and place it in inventory at zero turn cost, **never fabricate a copy**. Critical for rings (a fabricated ring duplicate would let the table perpetually re-win).

**Files:**
- Modify: `crawl-ref/source/autopilot.cc` (replace `_ap_summon_item` ~2923; update its caller in `_policy_equip_armor` ~2981).

- [ ] **Step 1: Replace `_ap_summon_item` with `_ap_take_item`.**

Replace the whole function (`autopilot.cc:2916-2936`, the comment block + `_ap_summon_item`) with:
```cpp
// GAME-LOGIC HACK (documented in CLAUDE.md -- intentionally violates the "ordinary
// commands only" principle): TRUE-MOVE a KNOWN item into inventory at ZERO turn cost,
// removing the physical original so NO duplicate is ever created. We never WALK to fetch
// gear -- we fetch the projection winner on demand via the engine's in-memory remote-
// level mechanism (level_excursion, the same primitive god-companions / shopping / the
// stash search use). Returns the new inv index, or -1 on failure (stale record / full
// pack) WITHOUT mutating the world (abort is always safe).
static int _ap_take_item(const item_def &known, const level_pos &where)
{
    if (!in_bounds(where.pos))
        return -1;

    // Operate on the item's level. level_excursion(constructed-but-go_to-never-called)
    // is a no-op for the current level; for a remote level it loads it in-memory and the
    // destructor saves it (item removed) + returns us home. No player move, no turn cost.
    item_def gift;
    bool got = false;
    {
        const bool cross = (where.id != level_id::current());
        level_excursion le;
        if (cross)
            le.go_to(where.id);

        int link = NON_ITEM;
        for (int o = env.igrid(where.pos); o != NON_ITEM; o = env.item[o].link)
            if (_same_piece(env.item[o], known)) { link = o; break; }

        if (link == NON_ITEM)
        {
            StashTrack.update_stash(where.pos);     // stale tracker entry -> refresh, abort
            return -1;                              // NEVER fabricate
        }

        // ADD FIRST, then destroy: if the pack is full move_item_to_inv fails and the
        // floor original is left untouched (clean abort, no loss, no duplicate). Only once
        // the copy is safely in the pack do we remove the physical original.
        gift = env.item[link];
        gift.pos  = you.pos();
        gift.link = NON_ITEM;
        gift.flags |= (ISFLAG_NOTED_ID | ISFLAG_NOTED_GET | ISFLAG_SEEN);
        identify_item(gift);
        if (!move_item_to_inv(gift, true))
            return -1;                              // pack full -> abort, world unchanged
        destroy_item(link, false);                  // unlink from grid + clear; no unrand side-effect
        StashTrack.update_stash(where.pos);         // tracker no longer lists it here
        got = true;
    } // excursion dtor (if cross) saves the remote level minus the item + returns us home

    if (!got)
        return -1;
    for (int i = 0; i < ENDOFPACK; ++i)
        if (!item_is_equipped(you.inv[i]) && _same_piece(you.inv[i], known))
            return i;
    return -1;
}
```

- [ ] **Step 2: Update the caller in `_policy_equip_armor`.**

At `autopilot.cc:2980-2981`:
```cpp
            if (idx < 0)
                idx = _ap_summon_item(best->it);                 // HACK: teleport into pack
```
becomes:
```cpp
            if (idx < 0)
                idx = _ap_take_item(best->it, best->where);      // HACK: true-move into pack
```
And update the `_ap_why` string `summoned ? "summoned" : "from pack"` → `summoned ? "true-moved" : "from pack"` (cosmetic; keep the boolean name `summoned` or rename to `materialized` for clarity).

- [ ] **Step 3: Build.**

Run: `cd crawl-ref/source && make -j"$(nproc)" 2>&1 | tail -20`
Expected: clean. (`in_bounds` from `coord.h`, `env.igrid`/`env.item` from `env.h`, all already included.)

- [ ] **Step 4: Deep live test — same-level no-duplicate.**

Find a seed where the bot picks an armour winner off the current level, then confirm the floor tile is emptied (no duplicate). Drive headless and watch the known-armour count fall by exactly one when a winner is taken:
```
cd crawl-ref/source
CRAWL_AP_MAX_TURNS=3000 AP_DUMP_EVERY=50 CRAWL_AUTOPILOT_FAST=1 \
  ./crawl -name t2a -species Mi -background Fi -extra-opt-first "weapon=war axe" \
  -seed 7 -autopilot >/dev/null 2>&1
grep -c 'true-moved' ../../util/ap_tests/.debug/decisions.jsonl   # >=1 means it fired
sed -n '/ARMOR BENEFIT PROJECTION/,/score/p' ../../util/ap_tests/.debug/latest.txt | head -3
```
Expected: at least one `true-moved` (or `equip projected-best …`) event; the `[known armour … : N identified + M unidentified]` count does **not** keep growing with phantom duplicates across recomputes (the hallmark of the old fabricate bug). The winning piece is now in the pack/equipped and **not** still listed on its old floor tile.

- [ ] **Step 5: Deep live test — cross-level true-move.**

Snapshot or pick a seed where the winner sits on a *previously-visited other* level, step until `_policy_equip_gear`/`equip_armor` fires, confirm the bot equips it without travelling (turn count for the equip step is 0) and the old level no longer holds it. Use the by-hand harness:
```
# drive manually, Ctrl-V until the equip fires, then Ctrl-F ".." to confirm the
# source tile is empty on the remote level. (No -autopilot; see CLAUDE.md "Run".)
```
Expected: equip happens in-place, no walk, source tile cleared. **If `level_excursion` misbehaves headless** (it shouldn't — shopping/god-companions use it), the abort-if-not-removed rule guarantees no duplication; capture the failure in telemetry and STOP for review.

- [ ] **Step 6: Commit.**
```bash
cd /home/agent/repos/crawl
git add crawl-ref/source/autopilot.cc
git commit -m "Projection: true-move materialize via level_excursion (no duplicates); retire fabricate hack"
```

---

## Task 3: `autopilot_recompute_projections(force)` orchestrator + Ctrl-D force-recompute

**Why:** spec goal #1 — Ctrl-D must force a fresh recompute of every projection, then dump (today it prints stale caches). Land this early as a thin wrapper around the existing recompute calls; later tasks extend it to the new domains.

**Files:**
- Modify: `crawl-ref/source/autopilot.h` (add decl), `autopilot.cc` (`_maybe_switch_skill`/`_maybe_recompute_armor` call sites + new wrapper), `main.cc` (Ctrl-D handler ~2821).

- [ ] **Step 1: Add the public declaration.**

In `autopilot.h`, next to `autopilot_dump_state` (find the `void autopilot_dump_state();` line), add:
```cpp
// Recompute every projection (skills + all gear domains) and refresh their cached
// tables. force=true bypasses the per-domain change-signature/cadence gates (Ctrl-D);
// force=false honours them (the per-turn _decide path).
void autopilot_recompute_projections(bool force);
```

- [ ] **Step 2: Add a `force` parameter to the two gate functions.**

`_maybe_switch_skill()` → `_maybe_switch_skill(bool force)`: at the cadence gate
```cpp
    if (you.num_turns - last_recon < recon && hash == last_hash)
        return false;
```
becomes
```cpp
    if (!force && you.num_turns - last_recon < recon && hash == last_hash)
        return false;
```
`_maybe_recompute_armor()` → `_maybe_recompute_armor(bool force)`: similarly
```cpp
    if (you.num_turns - last_recon < recon && sig == last_sig && br == last_branch)
        return;
```
becomes
```cpp
    if (!force && you.num_turns - last_recon < recon && sig == last_sig && br == last_branch)
        return;
```

- [ ] **Step 3: Add the orchestrator (place just above `autopilot_dump_state`, ~4928).**
```cpp
// Recompute every projection domain and refresh its cached table. force=true bypasses
// the change-signature/cadence gates (used by Ctrl-D so the dump always reflects NOW).
void autopilot_recompute_projections(bool force)
{
    if (!you.on_current_level)
        return;
    if (_maybe_switch_skill(force))
        s_skill_table = _render_skill_table();
    _maybe_recompute_armor(force);
}
```
(In Task 8 this gains the weapon + jewellery domains; here it wraps exactly the two existing recompute calls.)

- [ ] **Step 4: Route `_decide`'s per-turn calls through it (non-forcing).**

Replace `_decide`'s block (`autopilot.cc:5231-5237`):
```cpp
    if (_maybe_switch_skill())
        s_skill_table = _render_skill_table();

    // ARMOR PROJECTION: ...
    _maybe_recompute_armor();
```
with:
```cpp
    // Recompute every projection on its own change-signature/cadence (non-forcing).
    // _policy_equip_gear (in the dispatch below) acts on the cached winners.
    autopilot_recompute_projections(false);
```

- [ ] **Step 5: Wire Ctrl-D to force-recompute before dumping.**

In `main.cc` (`2821-2823`):
```cpp
    case CONTROL('D'):
        autopilot_dump_state();
        return CMD_NEXT_CMD;
```
becomes:
```cpp
    case CONTROL('D'):
        autopilot_recompute_projections(true);   // fresh recompute, then dump
        autopilot_dump_state();
        return CMD_NEXT_CMD;
```

- [ ] **Step 6: Build.**
Run: `cd crawl-ref/source && make -j"$(nproc)" 2>&1 | tail -20`
Expected: clean (autopilot.o + main.o recompile).

- [ ] **Step 7: Verify Ctrl-D forces a recompute (by-hand).**

Launch without `-autopilot`, move onto a tile next to a newly-seen armour piece, press **Ctrl-D**, and confirm the armour table reflects the just-seen piece *immediately* (before, you'd have to wait for the 200-turn cadence or a step):
```
cd crawl-ref/source
./crawl -name t3 -species Mi -background Fi -extra-opt-first "weapon=war axe" -seed 1
# (in another pane) watch -n0.2 cat ../../util/ap_tests/.debug/latest.txt
```
Expected: each Ctrl-D press updates `latest.txt` with a freshly-computed table (the `[known … : N id]` count updates the instant a new piece is in view, not on a cadence).

- [ ] **Step 8: Commit.**
```bash
cd /home/agent/repos/crawl
git add crawl-ref/source/autopilot.cc crawl-ref/source/autopilot.h crawl-ref/source/main.cc
git commit -m "Projection: autopilot_recompute_projections(force); Ctrl-D force-recomputes before dump"
```

---

## Task 4: Shared stat-vector `proj_stats` + unified scorer `_proj_score` + unified weights

**Why:** the heart of the unification — one stat vector + one score formula for every domain. Skills and armour adopt it with **identical numeric output** (verify before/after).

**Files:**
- Modify: `crawl-ref/source/autopilot.cc` (add `proj_stats`/`_read_stats`/`_w`/`_proj_score` near the math block ~795; refactor `_read_skill_stats`→`_read_stats`, `_skill_score`, `_project_armour` scoring).

- [ ] **Step 1: Add the shared stat vector + reader (replace `_read_skill_stats`, ~809-822).**

Replace `_read_skill_stats` with:
```cpp
// Shared stat vector (current OR projected) vs the depth archetype. dieR = rounds the
// archetype needs to kill us at our defences; killR = rounds we need to kill it.
struct proj_stats
{
    double dpr = 0;        // our raw DPR (display)
    int    acc = 0;        // our to-hit pool (display)
    int    hp = 0, ac = 0, ev = 0, sh = 0;
    double dieR = 0, killR = 0;
};
static proj_stats _read_stats(const archetype_info &a)
{
    proj_stats s;
    s.dpr = _our_raw_dpr();
    s.acc = _our_to_hit_pool();
    s.hp  = get_real_hp(true, false);
    s.ac  = you.armour_class_scaled(100) / 100;
    s.ev  = you.evasion_scaled(100) / 100;
    s.sh  = player_displayed_shield_class();
    const double inc = _archetype_incoming_dpr(a);     // incoming at our LIVE defences
    const double od  = _our_dpr_vs(a.ac, a.ev);
    s.dieR  = inc > 0.01 ? s.hp / inc : 999.0;
    s.killR = od  > 0.01 ? a.hp / od  : 999.0;
    return s;
}
```

- [ ] **Step 2: Add unified weights + the shared scorer (right after `_read_stats`).**
```cpp
// Unified score weights. New names AP_W_*; the old AP_SKW_* / AP_ARM_* names are honoured
// as back-compat aliases (same defaults), so existing tuning knobs keep working.
static double _w(const char *primary, const char *alias, double def)
{
    if (const char *e = getenv(primary)) return atof(e);
    if (alias) if (const char *e = getenv(alias)) return atof(e);
    return def;
}
// Shared score for ANY domain: value of surviving longer + value of killing faster +
// value of net-new resist pips, all in archetype-rounds. Armour moves dieR (kill term ~0);
// weapon moves killR (survive term ~0 for 1-handers); a 2-hander's shield loss moves dieR
// too; skills can move both. net_res = new resist pips a piece grants over what's worn.
static double _proj_score(const proj_stats &cur, const proj_stats &proj, int net_res)
{
    return _w("AP_W_SURVIVE", "AP_SKW_SURVIVE", 1.0)  * (proj.dieR - cur.dieR)
         + _w("AP_W_KILL",    "AP_SKW_KILL",   20.0)  * (cur.killR - proj.killR)
         + _w("AP_W_RESIST",  "AP_ARM_RESIST",  0.5)  * net_res;
}
```

- [ ] **Step 3: Port `_project_skill` to fill `proj_stats` (keep `skill_benefit` for display).**

`skill_benefit` keeps its display fields, but the cur/proj reads now go through `_read_stats`. In `_project_skill` (~846-856) replace the two `_read_skill_stats(a, b.dpr_cur, …)` calls. Define a small adapter that copies a `proj_stats` into the legacy `skill_benefit` fields so the existing renderer still compiles this task (the renderer is replaced in Task 5):
```cpp
    const proj_stats sc = _read_stats(a);
    b.dpr_cur=sc.dpr; b.acc_cur=sc.acc; b.hp_cur=sc.hp; b.ac_cur=sc.ac;
    b.ev_cur=sc.ev; b.sh_cur=sc.sh; b.die_cur=sc.dieR; b.kill_cur=sc.killR;
```
…and after the skill-point injection:
```cpp
    const proj_stats sp = _read_stats(a);
    b.dpr_proj=sp.dpr; b.acc_proj=sp.acc; b.hp_proj=sp.hp; b.ac_proj=sp.ac;
    b.ev_proj=sp.ev; b.sh_proj=sp.sh; b.die_proj=sp.dieR; b.kill_proj=sp.killR;
```

- [ ] **Step 4: Route `_skill_score` through the shared scorer.**

Replace `_skill_score` body (~899-903):
```cpp
static double _skill_score(const skill_benefit &b)
{
    proj_stats cur, proj;
    cur.dieR = b.die_cur;   cur.killR = b.kill_cur;
    proj.dieR = b.die_proj; proj.killR = b.kill_proj;
    return _proj_score(cur, proj, 0);
}
```

- [ ] **Step 5: Route `_project_armour`'s score through the shared scorer.**

In `_project_armour` (~1171-1172) replace:
```cpp
    p.score = _skw("AP_ARM_SURVIVE", 1.0) * (p.dieR_proj - p.dieR_cur)
            + _skw("AP_ARM_RESIST",  0.5) * net;
```
with:
```cpp
    proj_stats cur, proj;
    cur.dieR = p.dieR_cur;   proj.dieR = p.dieR_proj;
    cur.killR = proj.killR = 0;                 // armour does not change our DPR
    p.score = _proj_score(cur, proj, net);
```

- [ ] **Step 6: Build + numeric-equivalence check.**
Run: `cd crawl-ref/source && make -j"$(nproc)" 2>&1 | tail -20` → clean.
Then run the same fixed seed before/after (you committed Task 3 state) and diff the score columns:
```
cd crawl-ref/source
CRAWL_AP_MAX_TURNS=400 AP_DUMP_EVERY=200 ./crawl -name t4 -species Mi -background Fi \
  -extra-opt-first "weapon=war axe" -seed 1 -autopilot >/dev/null 2>&1
sed -n '/SKILL BENEFIT/,/^$/p;/ARMOR BENEFIT/,/^$/p' ../../util/ap_tests/.debug/latest.txt
```
Expected: skill + armour **scores identical** to pre-Task-4 (defaults unchanged: survive 1, kill 20, resist 0.5). This confirms the refactor is behaviour-preserving.

- [ ] **Step 7: Commit.**
```bash
cd /home/agent/repos/crawl
git add crawl-ref/source/autopilot.cc
git commit -m "Projection: shared proj_stats + unified _proj_score + AP_W_* weights (skills/armour ported, output identical)"
```

---

## Task 5: Unified candidate/domain model + unified renderer; port skills & armour onto it

**Why:** spec goals #2 + #4 — one renderer with a shared top yardstick line, aligned headered per-domain blocks, `<- would …` winner markers, no `NOW`/`[worn]`/per-table yardstick; and the single enumerate→project→render→cache pipeline that the new domains plug into.

**Files:**
- Modify: `crawl-ref/source/autopilot.cc` — introduce `proj_kind`, `proj_cand`, `proj_winner`, `proj_domain`; `_enumerate_domain`, `_project_cand`, `_render_domain`; per-domain caches; replace `_render_skill_table`/`_render_armor_table`/`_append_*`/`s_skill_table`/`s_armor_table`/`_collect_slot_candidates`/`arm_cand`/`arm_winner`/`s_arm_winners`.

> This is the largest task. It replaces the two bespoke renderers with one. Implement it as the steps below; keep `_project_skill` (skill-injection) and `_project_armour` (content-swap/analytic) as the per-kind projection back-ends called by `_project_cand`.

- [ ] **Step 1: Define the unified types (place after `arm_proj`/`_project_armour`, replacing `arm_cand`/`arm_winner`/`s_arm_winners` at ~1177-1195).**
```cpp
enum proj_kind { PK_SKILL, PK_ARMOUR, PK_WEAPON, PK_JEWEL };

// One option in a domain table (a skill, or a known gear piece).
struct proj_cand
{
    proj_kind  kind = PK_ARMOUR;
    // skill identity
    skill_type sk = SK_NONE;
    double     cur_level = 0, proj_level = 0;
    // gear identity
    item_def   disp;                 // display copy (unid -> sanitised +0/no-ego)
    item_def   real;                 // the actual known item to materialise
    level_pos  where;                // physical location (gear)
    bool       in_inv = false;
    bool       ided = true;          // false => unid floor piece (info only)
    // projection results
    proj_stats cur, proj;
    arm_res    rnew;                 // net-new resist pips (armour)
    int        net_res = 0;
    double     heur = 0;             // jewellery heuristic value
    double     score = 0;
};

// A per-domain winner the act-policy fetches/equips/trains.
struct proj_winner
{
    proj_kind      kind = PK_ARMOUR;
    skill_type     sk = SK_NONE;     // skill domain
    equipment_slot slot = SLOT_UNUSED;
    item_def       it;               // gear domains
    level_pos      where;            // where to materialise from
    double         gain = 0;
};

// A domain = one table with one winner. Gear domains carry their equipment slot.
struct proj_domain
{
    proj_kind      kind;
    const char    *title;            // "SKILLS", "ARMOUR / Body", "WEAPON", "JEWELLERY / Ring"
    equipment_slot slot = SLOT_UNUSED;
};
```

- [ ] **Step 2: Per-domain caches + winners (replace `s_skill_table`/`s_armor_table` ~964-965).**
```cpp
// One cached rendered table string + winner per domain, recomputed on real triggers
// (see autopilot_recompute_projections) and concatenated by the dump.
static const int AP_NDOM = 11;       // skills + 6 armour slots + weapon + ring + amulet (offhand is an armour slot)
static string       s_dom_table[AP_NDOM];
static proj_winner  s_dom_winner[AP_NDOM];
static bool         s_dom_has_winner[AP_NDOM];
```
Define the domain list (place near `AP_ARMOUR_SLOTS`):
```cpp
// All domains, render order. Offhand (shield) is an armour slot. Weapon excludes ranged
// + magic staves. Two jewellery slot-types: Ring, Amulet.
static const proj_domain AP_DOMAINS[AP_NDOM] = {
    { PK_SKILL,  "SKILLS" },
    { PK_ARMOUR, "ARMOUR / Body",    SLOT_BODY_ARMOUR },
    { PK_ARMOUR, "ARMOUR / Offhand", SLOT_OFFHAND },
    { PK_ARMOUR, "ARMOUR / Helmet",  SLOT_HELMET },
    { PK_ARMOUR, "ARMOUR / Gloves",  SLOT_GLOVES },
    { PK_ARMOUR, "ARMOUR / Boots",   SLOT_BOOTS },
    { PK_ARMOUR, "ARMOUR / Cloak",   SLOT_CLOAK },
    { PK_WEAPON, "WEAPON" },
    { PK_JEWEL,  "JEWELLERY / Ring",   SLOT_RING },
    { PK_JEWEL,  "JEWELLERY / Amulet", SLOT_AMULET },
};
```
> Verify the exact slot enum spellings before coding (`grep -n 'SLOT_RING\|SLOT_AMULET\|SLOT_OFFHAND\|SLOT_BODY_ARMOUR\|SLOT_HELMET\|SLOT_GLOVES\|SLOT_BOOTS\|SLOT_CLOAK\|SLOT_UNUSED' equipment-slot.h`). If rings use a single `SLOT_RING` enum (DCSS 0.34 has multiple ring slots via `SLOT_RING`), treat "Ring" as the ring slot-type (acting handles the 2 physical ring slots — Task 7).

- [ ] **Step 3: `_enumerate_domain` (generalise `_collect_slot_candidates`, ~1223).**

Replace `_collect_slot_candidates` with a kind-aware enumerator that builds `proj_cand`s (identity only; projection filled later). Skills: the `_allowed_skills()` set. Gear: filter the known set by base type / slot / melee-ness, then dedup (artefacts each; else one per dedup-key keeping highest enchant; identified supersedes unid). Dedup key per kind: armour `(sub_type, ego)`; weapon `(sub_type, brand)`; jewellery `(sub_type, ego/plus-bucket)`.
```cpp
static bool _melee_weapon_cand(const item_def &it)
{
    return it.base_type == OBJ_WEAPONS && is_melee_weapon(it) && !is_range_weapon(it);
}

// Build the candidate list for a domain (identity + dedup; projection done in _project_cand).
static vector<proj_cand> _enumerate_domain(const proj_domain &dom,
                                           const vector<known_item> &known)
{
    vector<proj_cand> out;

    if (dom.kind == PK_SKILL)
    {
        for (skill_type s : _allowed_skills())
        {
            proj_cand c; c.kind = PK_SKILL; c.sk = s; c.ided = true;
            out.push_back(c);
        }
        return out;
    }

    // --- gear: predicate per kind ---
    auto matches = [&](const item_def &it) -> bool
    {
        if (item_is_equipped(it))
            return false;
        switch (dom.kind)
        {
        case PK_ARMOUR:
            return it.base_type == OBJ_ARMOUR && can_equip_item(it)
                && get_armour_slot(it) == dom.slot;
        case PK_WEAPON:
            return _melee_weapon_cand(it) && can_equip_item(it);
        case PK_JEWEL:
            return it.base_type == OBJ_JEWELLERY && can_equip_item(it)
                && jewellery_is_amulet(it) == (dom.slot == SLOT_AMULET);
        default: return false;
        }
    };
    auto dedup_key = [&](const item_def &it) -> long
    {
        switch (dom.kind)
        {
        case PK_ARMOUR: return (long) it.sub_type * 97 + (int) get_armour_ego_type(it);
        case PK_WEAPON: return (long) it.sub_type * 97 + (int) get_weapon_brand(it);
        case PK_JEWEL:  return (long) it.sub_type;   // sub_type alone (pluses compared below)
        default:        return (long) it.sub_type;
        }
    };
    auto consider = [&](const item_def &it, level_pos where, bool inv)
    {
        if (!matches(it))
            return;
        const bool ided = it.is_identified();
        item_def disp = it;
        if (!ided) { disp.plus = 0; disp.brand = SPARM_NORMAL; }   // assume +0/no-ego
        const bool art = ided && is_artefact(it);
        if (!art)
        {
            const long k = dedup_key(disp);
            for (proj_cand &c : out)
            {
                if ((c.ided && is_artefact(c.real)) || dedup_key(c.disp) != k)
                    continue;
                const bool replace = (ided && !c.ided)
                    || (ided == c.ided && disp.plus > c.disp.plus);
                if (replace)
                { c.disp = disp; c.real = it; c.where = where; c.in_inv = inv; c.ided = ided; }
                return;
            }
        }
        proj_cand nc; nc.kind = dom.kind; nc.slot = dom.slot;
        nc.disp = disp; nc.real = it; nc.where = where; nc.in_inv = inv; nc.ided = ided;
        out.push_back(nc);
    };
    for (const known_item &kk : known)
        consider(kk.it, kk.where, kk.in_inv);
    return out;
}
```
> Verify helper names: `jewellery_is_amulet` (grep `jewellery_is_amulet\|jewellery_is_ring` in `item-prop.h`/`art-enum.h`). If only `jewellery_is_ring` exists, invert. `get_weapon_brand`/`get_armour_ego_type` confirmed (`item-prop.h:92-93`).

- [ ] **Step 4: `_project_cand` (kind-dispatched projection filling cur/proj/score).**
```cpp
static void _project_cand(const proj_domain &dom, proj_cand &c,
                          const archetype_info &a, unsigned int N, item_def *worn)
{
    if (c.kind == PK_SKILL)
    {
        const skill_benefit b = _project_skill(c.sk, a, N);
        c.cur_level = b.cur_level; c.proj_level = b.proj_level;
        c.cur.dpr=b.dpr_cur; c.cur.acc=b.acc_cur; c.cur.hp=b.hp_cur; c.cur.ac=b.ac_cur;
        c.cur.ev=b.ev_cur; c.cur.sh=b.sh_cur; c.cur.dieR=b.die_cur; c.cur.killR=b.kill_cur;
        c.proj.dpr=b.dpr_proj; c.proj.acc=b.acc_proj; c.proj.hp=b.hp_proj; c.proj.ac=b.ac_proj;
        c.proj.ev=b.ev_proj; c.proj.sh=b.sh_proj; c.proj.dieR=b.die_proj; c.proj.killR=b.kill_proj;
        c.score = _proj_score(c.cur, c.proj, 0);
        return;
    }
    if (c.kind == PK_JEWEL)
    {
        // No stat projection (ring/amulet effects are baked into you.stat[] at equip time
        // and the content-swap can't see them). Score by the existing heuristic.
        c.cur  = _read_stats(a);
        c.proj = c.cur;
        c.heur = _jewellery_score(c.real);
        c.score = c.heur;
        return;
    }
    // PK_ARMOUR / PK_WEAPON: content-swap projection (exact) via _project_cand_stats below.
    c.cur = _read_stats(a);
    if (c.kind == PK_ARMOUR)
    {
        const arm_proj p = _project_armour(c.disp, dom.slot, a, worn);
        c.proj = c.cur;
        c.proj.ac = p.ac; c.proj.ev = p.ev; c.proj.sh = p.sh; c.proj.dieR = p.dieR_proj;
        c.cur.ac = p.ac_cur; c.cur.ev = p.ev_cur; c.cur.sh = p.sh_cur; c.cur.dieR = p.dieR_cur;
        c.rnew = p.rnew;
        c.net_res = p.rnew.rf + p.rnew.rc + p.rnew.re + p.rnew.rp;
        c.score = p.score;          // already via _proj_score (Task 4)
        return;
    }
    // PK_WEAPON: content-swap the wielded weapon, read offense; 2-hander drops the shield.
    c.proj = _project_weapon_stats(c.disp, a, worn /* = you.weapon() */);
    c.score = _proj_score(c.cur, c.proj, 0);
}
```
> `_project_weapon_stats` is defined in Task 6; for THIS task, gate `PK_WEAPON`/`PK_JEWEL` domains out of the recompute/render loop (only `PK_SKILL` + `PK_ARMOUR` are live after Task 5) so the file compiles without the weapon back-end. Add a `// TODO(Task6/7)` and `continue;` for `PK_WEAPON`/`PK_JEWEL` in the render driver (Step 6).

- [ ] **Step 5: Shared renderer `_render_domain` (one block; aligned, headered).**
```cpp
// Render ONE domain block: a slot/weapon header line, a column header, one row per
// candidate, the winner marked. Fills `winner` (identified, beats baseline). The shared
// yardstick line is emitted ONCE by the dump driver, not here.
static string _render_domain(const proj_domain &dom, vector<proj_cand> &cands,
                             const archetype_info &a, bool &have_winner, proj_winner &winner)
{
    have_winner = false;
    auto fL = [](double c, double p){ return c==p ? string("-") : make_stringf("%.1f->%.1f",c,p); };
    auto fI = [](int c, int p){ return c==p ? string("-") : make_stringf("%d->%d",c,p); };
    string body;

    if (dom.kind == PK_SKILL)
    {
        const skill_type now = _current_trained_skill(); (void) now;
        body += "\nSKILLS\n";
        body += make_stringf("  %-14s %-8s %-7s %-7s %-6s %-6s %-6s %-12s %-12s %8s\n",
                    "option","lvl->proj","DPR","acc","HP","AC","EV","dieR","killR","score");
        int wi = -1; double wbest = -1e18;
        for (size_t i=0;i<cands.size();++i)
            if (cands[i].score > wbest) { wbest = cands[i].score; wi = (int) i; }
        for (size_t i=0;i<cands.size();++i)
        {
            const proj_cand &c = cands[i];
            body += make_stringf("  %-14s %-8s %-7s %-7s %-6s %-6s %-6s %-12s %-12s %+8.2f%s\n",
                        skill_name(c.sk),
                        fL(c.cur_level,c.proj_level).c_str(),
                        fL(c.cur.dpr,c.proj.dpr).c_str(),
                        fI(c.cur.acc,c.proj.acc).c_str(),
                        fI(c.cur.hp,c.proj.hp).c_str(),
                        fI(c.cur.ac,c.proj.ac).c_str(),
                        fI(c.cur.ev,c.proj.ev).c_str(),
                        fL(c.cur.dieR,c.proj.dieR).c_str(),
                        fL(c.cur.killR,c.proj.killR).c_str(),
                        c.score, (int) i==wi ? "  <- would train" : "");
        }
        if (wi >= 0)
        {
            have_winner = true; winner.kind = PK_SKILL; winner.sk = cands[wi].sk;
            winner.gain = cands[wi].score;
        }
        return body;
    }

    // --- gear domains ---
    item_def *worn = you.equipment.get_first_slot_item(dom.slot);
    body += make_stringf("\n%s  (%s: %s)\n", dom.title,
                dom.kind==PK_WEAPON ? "wielded" : "worn",
                worn ? worn->name(DESC_PLAIN).c_str() : "none");

    if (dom.kind == PK_JEWEL)
    {
        body += make_stringf("  %-26s %-10s %8s\n", "option", "loc", "score");
        int wi=-1; double wbest=0.0001;
        for (size_t i=0;i<cands.size();++i)
            if (cands[i].ided && cands[i].score > wbest) { wbest=cands[i].score; wi=(int) i; }
        for (size_t i=0;i<cands.size();++i)
        {
            const proj_cand &c = cands[i];
            const string loc = c.in_inv ? "pack" : c.where.id.describe();
            if (!c.ided) { body += make_stringf("  %-26s [%s, unid -- grabbed on explore]\n",
                                c.disp.name(DESC_PLAIN).c_str(), loc.c_str()); continue; }
            body += make_stringf("  %-26s %-10s %8.0f%s\n",
                        c.real.name(DESC_PLAIN).c_str(), loc.c_str(), c.score,
                        (int) i==wi ? "  <- would wear" : "");
        }
        if (wi>=0){ have_winner=true; winner.kind=PK_JEWEL; winner.slot=dom.slot;
                    winner.it=cands[wi].real; winner.where=cands[wi].where; winner.gain=cands[wi].score; }
        return body;
    }

    // PK_ARMOUR / PK_WEAPON numeric blocks.
    const bool wpn = (dom.kind == PK_WEAPON);
    body += wpn
        ? make_stringf("  %-26s %-7s %-7s %-12s %8s\n","option","DPR","acc","killR","score")
        : make_stringf("  %-26s %-8s %-8s %-8s %-12s %8s\n","option","AC","EV","SH","dieR","score");
    int wi=-1; double wbest=0.0001;
    for (size_t i=0;i<cands.size();++i)
        if (cands[i].ided && cands[i].score > wbest) { wbest=cands[i].score; wi=(int) i; }
    for (size_t i=0;i<cands.size();++i)
    {
        const proj_cand &c = cands[i];
        const string loc = c.in_inv ? "pack" : c.where.id.describe();
        if (!c.ided){ body += make_stringf("  %-26s [%s, unid -- assume +0; grabbed on explore]\n",
                            c.disp.name(DESC_PLAIN).c_str(), loc.c_str()); continue; }
        const char *mark = (int) i==wi ? (wpn ? "  <- would wield" : "  <- would wear") : "";
        if (wpn)
            body += make_stringf("  %-26s %-7s %-7s %-12s %+8.2f%s\n",
                        c.real.name(DESC_PLAIN).c_str(),
                        fL(c.cur.dpr,c.proj.dpr).c_str(), fI(c.cur.acc,c.proj.acc).c_str(),
                        fL(c.cur.killR,c.proj.killR).c_str(), c.score, mark);
        else
        {
            string res;
            if (c.rnew.rf) res+="rF+"; if (c.rnew.rc) res+="rC+";
            if (c.rnew.re) res+="rE+"; if (c.rnew.rp) res+="rP+";
            body += make_stringf("  %-26s %-8s %-8s %-8s %-12s %+8.2f %s%s\n",
                        c.real.name(DESC_PLAIN).c_str(),
                        fI(c.cur.ac,c.proj.ac).c_str(), fI(c.cur.ev,c.proj.ev).c_str(),
                        fI(c.cur.sh,c.proj.sh).c_str(), fL(c.cur.dieR,c.proj.dieR).c_str(),
                        c.score, res.c_str(), mark);
        }
    }
    if (wi>=0){ have_winner=true; winner.kind=dom.kind; winner.slot=dom.slot;
                winner.it=cands[wi].real; winner.where=cands[wi].where; winner.gain=cands[wi].score; }
    return body;
}
```

- [ ] **Step 6: Recompute driver + dump concatenation (replace `_maybe_switch_skill` cache hook, `_render_skill_table`/`_render_armor_table`/`_append_*`, `_armour_known_sig`/`_maybe_recompute_armor`).**

Add a single recompute that fills `s_dom_table[]`/`s_dom_winner[]`:
```cpp
// A cheap whole-state change signature: inventory gear identity hash + current-level
// stash count. Flips when we pick up / see / ID a piece, so the recompute fires.
static int _gear_known_sig()
{
    int sig = 0, n = 0;
    for (int i=0;i<ENDOFPACK;++i)
    {
        const item_def &x = you.inv[i];
        if (x.defined() && (x.base_type==OBJ_ARMOUR||x.base_type==OBJ_WEAPONS
                            ||x.base_type==OBJ_JEWELLERY) && x.is_identified())
            sig ^= x.base_type*733 + x.sub_type*131 + x.plus*17 + (int) x.brand*7 + 9001, ++n;
    }
    const item_def *w = you.weapon(); const item_def *s = you.shield();
    sig += (w?(int)item_attack_skill(*w):0)*3 + (s?1:0);
    text_pattern matchall(".", true);
    vector<stash_search_result> res;
    StashTrack.get_matching_stashes(matchall, res, /*curr_lev=*/true);
    for (const stash_search_result &r : res)
        if (r.item.defined() && !r.shop) ++n;
    return sig*1000 + n;
}

static void _recompute_all_domains()
{
    if (!you.on_current_level)
        return;
    const archetype_info a = _archetype();
    const unsigned int N = _project_xp_n();
    vector<known_item> known; _all_known_items(known);
    for (int di=0; di<AP_NDOM; ++di)
    {
        const proj_domain &dom = AP_DOMAINS[di];
        if (dom.kind==PK_WEAPON || dom.kind==PK_JEWEL)   // TODO(Task6/7): enable
        { s_dom_table[di].clear(); s_dom_has_winner[di]=false; continue; }
        vector<proj_cand> cands = _enumerate_domain(dom, known);
        item_def *worn = dom.kind==PK_SKILL ? nullptr
                                            : you.equipment.get_first_slot_item(dom.slot);
        for (proj_cand &c : cands)
            if (c.kind==PK_SKILL || c.ided)
                _project_cand(dom, c, a, N, worn);
        proj_winner w; bool hw=false;
        s_dom_table[di] = _render_domain(dom, cands, a, hw, w);
        s_dom_has_winner[di] = hw; if (hw) s_dom_winner[di] = w;
    }
}
```
Replace `_maybe_switch_skill`/`_maybe_recompute_armor` with thin gates that decide WHETHER to recompute, and have the **switcher still set training** (keep `_maybe_switch_skill(force)` doing the training mutation, but have the *rendering* come from `_recompute_all_domains`). Simplest: fold both gates into `autopilot_recompute_projections`:
```cpp
void autopilot_recompute_projections(bool force)
{
    if (!you.on_current_level) return;
    static int last_recon = INT_MIN, last_sig = INT_MIN;
    static branch_type last_branch = NUM_BRANCHES;
    int recon = 200;
    if (const char *e = getenv("AP_ARM_RECONSIDER_TURNS")) { int v=atoi(e); if (v>0) recon=v; }
    const branch_type br = level_id::current().branch;
    const int sig = _gear_known_sig();
    const bool due = force || you.num_turns-last_recon>=recon || sig!=last_sig || br!=last_branch;
    if (!due) return;
    last_recon=you.num_turns; last_sig=sig; last_branch=br;
    _maybe_switch_skill(true);          // re-pick + set 100% training (its own internal cadence removed)
    _recompute_all_domains();           // fill every domain's cached table + winner
}
```
> Simplify `_maybe_switch_skill`: keep its scoring + `you.train[best]` mutation, drop its internal cadence/cache plumbing (now owned by the orchestrator); it can return void. Delete `s_skill_table`/`s_armor_table` and `_append_skill_projection`/`_append_armor_projection`.

Update `autopilot_dump_state` (replace the two `_append_*` calls ~4989-4990):
```cpp
    {
        const archetype_info a = _archetype();
        int kid=0, kun=0; vector<known_item> kn; _all_known_items(kn);
        for (const known_item &k : kn)
            if (k.it.base_type==OBJ_ARMOUR||k.it.base_type==OBJ_WEAPONS||k.it.base_type==OBJ_JEWELLERY)
                (k.it.is_identified()?kid:kun)++;
        body += make_stringf(
            "\n-- BENEFIT PROJECTION (yardstick: %s [HP%d AC%d EV%d]; "
            "w_surv/kill/res = %.2g/%.2g/%.2g) [known: %d id + %d unid] --\n",
            mons_type_name(a.mt,DESC_PLAIN).c_str(), a.hp, a.ac, a.ev,
            _w("AP_W_SURVIVE","AP_SKW_SURVIVE",1.0), _w("AP_W_KILL","AP_SKW_KILL",20.0),
            _w("AP_W_RESIST","AP_ARM_RESIST",0.5), kid, kun);
        for (int di=0; di<AP_NDOM; ++di)
            body += s_dom_table[di];
    }
```

- [ ] **Step 7: Update `_policy_equip_armor` to read the new winner array (temporary bridge until Task 8).**

It currently scans `s_arm_winners`. Point it at `s_dom_winner[]`/`s_dom_has_winner[]` for `PK_ARMOUR` domains and use `best->where` for the true-move (already done in Task 2 but the type changed). Keep the equip+drop logic; just change the winner source. (Task 8 replaces this wholesale.)

- [ ] **Step 8: Build.**
Run: `cd crawl-ref/source && make -j"$(nproc)" 2>&1 | tail -30`
Expected: clean. Fix any slot-enum / helper-name mismatches surfaced (re-grep the real names).

- [ ] **Step 9: Verify the new unified table format.**
```
cd crawl-ref/source
CRAWL_AP_MAX_TURNS=600 AP_DUMP_EVERY=200 ./crawl -name t5 -species Mi -background Fi \
  -extra-opt-first "weapon=war axe" -seed 1 -autopilot >/dev/null 2>&1
sed -n '/BENEFIT PROJECTION/,$p' ../../util/ap_tests/.debug/latest.txt | head -50
```
Expected: ONE `-- BENEFIT PROJECTION (yardstick…; w_surv/kill/res = 1/20/0.5) [known: N id + M unid] --` header; a `SKILLS` block (aligned header row, `<- would train` on the winner, **no `NOW`**); per-slot `ARMOUR / …` blocks (aligned, `<- would wear`, **no `[worn]` tag, no per-table yardstick**). Armour winners still equip as before (Step 7 bridge).

- [ ] **Step 10: Commit.**
```bash
cd /home/agent/repos/crawl
git add crawl-ref/source/autopilot.cc
git commit -m "Projection: unified proj_cand/domain model + single renderer; skills+armour ported (shared yardstick, aligned cols, would-train/wear)"
```

---

## Task 6: Weapon domain (content-swap projection; two-handers + combinations; excl. ranged + staves)

**Why:** spec goal #4 — weapons as a first-class domain. Per the user: any melee weapon type incl. two-handers; never ranged or magic staves.

**Files:**
- Modify: `crawl-ref/source/autopilot.cc` — add `_project_weapon_stats`; enable `PK_WEAPON` in `_recompute_all_domains`/`_project_cand`.

- [ ] **Step 1: Add `_project_weapon_stats` (content-swap the wielded weapon; analytic 2-hander shield-loss).**

Place just after `_project_armour`:
```cpp
// Project wielding `cand` (a melee weapon): content-swap the wielded item, read our
// offense via the live getters, restore. A TWO-HANDER drops the offhand, so when a shield
// is worn we analytically zero its SH and add back its EV penalty before computing dieR.
static proj_stats _project_weapon_stats(const item_def &cand, const archetype_info &a,
                                        item_def *wielded)
{
    proj_stats s;
    s.hp = get_real_hp(true, false);
    const bool two = (you.hands_reqd(cand) == HANDS_TWO);
    const item_def *off = you.shield();
    const bool lose_shield = two && off;

    if (wielded)
    {
        const item_def saved = *wielded;
        item_def tmp = cand;
        tmp.pos = saved.pos; tmp.link = saved.link;
        tmp.slot = saved.slot; tmp.quantity = saved.quantity;
        *wielded = tmp;
        s.dpr = _our_raw_dpr();
        s.acc = _our_to_hit_pool();
        const double od = _our_dpr_vs(a.ac, a.ev);
        s.killR = od > 0.01 ? a.hp / od : 999.0;
        *wielded = saved;
    }
    else
    {
        // Currently unarmed: no item_def to swap. Fall back to the static value heuristic
        // for ordering (rare for our MiFi); DPR/killR left at current (no exact projection).
        s.dpr = _our_raw_dpr();
        s.killR = (_our_dpr_vs(a.ac,a.ev) > 0.01) ? a.hp/_our_dpr_vs(a.ac,a.ev) : 999.0;
    }

    // Defences: unchanged unless we drop a shield for a 2-hander.
    int ac = you.armour_class_scaled(100)/100;
    int ev_scaled = you.evasion_scaled(100);
    int raw_sh = player_shield_class(1, false);
    if (lose_shield)
    {
        raw_sh -= _proj_shield_raw_sh(*off);            // remove the shield's SH
        ev_scaled += _proj_shield_ev_pen(*off);         // remove its EV penalty (EV improves)
        raw_sh = max(0, raw_sh); ev_scaled = max(0, ev_scaled);
    }
    s.ac = ac; s.ev = ev_scaled/100; s.sh = raw_sh/2;
    const double inc = _archetype_incoming_dpr_def(a, ac, ev_scaled, raw_sh);
    s.dieR = inc > 0.01 ? s.hp/inc : 999.0;
    return s;
}
```
> Verify `HANDS_TWO` spelling (`grep -n 'HANDS_TWO\|HANDS_ONE' item-prop-enum.h`).

- [ ] **Step 2: Enable `PK_WEAPON` in `_project_cand`.**

The `PK_WEAPON` branch in `_project_cand` (Task 5 Step 4) already calls `_project_weapon_stats(c.disp, a, worn)` where `worn = you.weapon()`. Ensure `_recompute_all_domains` passes `worn = you.weapon()` for the weapon domain:
```cpp
        item_def *worn = dom.kind==PK_SKILL  ? nullptr
                       : dom.kind==PK_WEAPON ? you.weapon()
                       : you.equipment.get_first_slot_item(dom.slot);
```
Remove `PK_WEAPON` from the `continue;` skip in `_recompute_all_domains` (keep `PK_JEWEL` skipped until Task 7). `c.cur` for a weapon candidate = `_read_stats(a)` (set in `_project_cand`); the renderer's weapon block (Task 5 Step 5) shows DPR/acc/killR.

- [ ] **Step 3: Build.**
Run: `cd crawl-ref/source && make -j"$(nproc)" 2>&1 | tail -20` → clean.

- [ ] **Step 4: Verify the weapon block.**
```
cd crawl-ref/source
CRAWL_AP_MAX_TURNS=800 AP_DUMP_EVERY=200 ./crawl -name t6 -species Mi -background Fi \
  -extra-opt-first "weapon=war axe" -seed 1 -autopilot >/dev/null 2>&1
sed -n '/^WEAPON/,/^$/p' ../../util/ap_tests/.debug/latest.txt
```
Expected: a `WEAPON  (wielded: +0 war axe)` block with aligned `option DPR acc killR score`; the wielded war axe sits at score ~0; a better-enchant/brand axe (or any better melee weapon) shows `+score` and `<- would wield`. A **two-hander** candidate shows its `killR` reflecting the shield loss (its `dieR` worsening is folded into the score via `_proj_score`). **Ranged weapons and magic staves never appear.**

- [ ] **Step 5: Commit.**
```bash
cd /home/agent/repos/crawl
git add crawl-ref/source/autopilot.cc
git commit -m "Projection: weapon domain (content-swap DPR/killR; 2-hander shield-loss analytic; melee-only)"
```

---

## Task 7: Jewellery domain (heuristic score; ring full-swap; amulet single)

**Why:** spec goal #4 — jewellery as a domain, scored by the existing `_jewellery_score` heuristic (no stat projection, since ring/amulet effects are cached in `you.stat[]` at equip time).

**Files:**
- Modify: `crawl-ref/source/autopilot.cc` — enable `PK_JEWEL` in `_recompute_all_domains`; jewellery already handled in `_project_cand` (Task 5 Step 4) + `_render_domain` (Task 5 Step 5).

- [ ] **Step 1: Enable `PK_JEWEL` in `_recompute_all_domains`.**
Remove `PK_JEWEL` from the `continue;` skip. For jewellery the per-domain `worn` is not used by `_project_cand` (heuristic), so passing `you.equipment.get_first_slot_item(dom.slot)` (the first ring/amulet) is harmless.

- [ ] **Step 2: Build.**
Run: `cd crawl-ref/source && make -j"$(nproc)" 2>&1 | tail -20` → clean.

- [ ] **Step 3: Verify the jewellery blocks.**
```
cd crawl-ref/source
CRAWL_AP_MAX_TURNS=1500 AP_DUMP_EVERY=200 ./crawl -name t7 -species Mi -background Fi \
  -extra-opt-first "weapon=war axe" -seed 3 -autopilot >/dev/null 2>&1
sed -n '/^JEWELLERY/,/^$/p' ../../util/ap_tests/.debug/latest.txt
```
Expected: `JEWELLERY / Ring  (worn: …)` and `JEWELLERY / Amulet  (worn: …)` blocks with `option loc score`; identified rings/amulets show the heuristic score (e.g. `ring of slaying +3` high), the best marked `<- would wear`; unid pieces are info-only. (Acting on these is Task 8.)

- [ ] **Step 4: Commit.**
```bash
cd /home/agent/repos/crawl
git add crawl-ref/source/autopilot.cc
git commit -m "Projection: jewellery domain (heuristic score; ring/amulet enumerated + rendered)"
```

---

## Task 8: Unified act-policy `_policy_equip_gear` (replaces `_policy_equip_armor` + the gear bits of `_policy_gear`)

**Why:** spec "Acting (shared, gear domains)" — one policy that, when safe, equips the highest-gain domain winner (materialising it if not held), handles the jewellery full-swap + the two-hander offhand-unequip, then drops one spare. Removes the separate `_policy_equip_armor`/`_policy_gear` weapon/jewellery code.

**Files:**
- Modify: `crawl-ref/source/autopilot.cc` — replace `_policy_equip_armor` (~2957) + the gear half of `_policy_gear` (~3006); generalise `_ap_drop_one_armour_spare`; rewire `_decide` (~5443-5446).

- [ ] **Step 1: Generalise the spare-drop.**

Replace `_ap_drop_one_armour_spare` with a kind-aware version that drops one unequipped spare of a given base type (so each domain sheds its own spares; weapons keep the wielded one, jewellery keeps the worn):
```cpp
static bool _ap_drop_one_spare(object_class_type base)
{
    for (int i=0;i<ENDOFPACK;++i)
    {
        item_def &x = you.inv[i];
        if (x.defined() && x.base_type==base && !item_is_equipped(x))
            return drop_item(i, x.quantity);
    }
    return false;
}
```

- [ ] **Step 2: Replace `_policy_equip_armor` with `_policy_equip_gear`.**
```cpp
// UNIFIED GEAR ACT (default ON; AP_NO_ARMOR_PROJ disables). Acts on the cached per-domain
// winners (s_dom_winner[]). When safe, highest-gain domain first: equip/wield/wear the
// winner -- materialising it (true-move) if not already held -- then drop one spare of that
// base type. Jewellery: full-swap the weaker worn piece when both slots are full. Two-
// hander: unequip the offhand before wielding. Caches refresh after each action so a just-
// equipped winner is never re-acted from a stale entry.
static command_type _policy_equip_gear()
{
    if (getenv("AP_NO_ARMOR_PROJ") || _nearest_hostile())
        return CMD_NO_CMD;

    // pick the highest-gain actionable domain winner
    int bi = -1; double bg = 0;
    for (int di=0; di<AP_NDOM; ++di)
    {
        if (!s_dom_has_winner[di] || s_dom_winner[di].kind==PK_SKILL) continue;
        if (s_dom_winner[di].gain > bg) { bg = s_dom_winner[di].gain; bi = di; }
    }
    if (bi >= 0)
    {
        proj_winner &w = s_dom_winner[bi];
        // already wearing/wielding that exact piece? (stale-cache guard)
        const item_def *cur = (w.kind==PK_WEAPON) ? you.weapon()
                                                  : you.equipment.get_first_slot_item(w.slot);
        const bool already = cur && _same_piece(*cur, w.it);
        if (!already)
        {
            // two-hander: free the offhand first (non-blocking, no effects)
            if (w.kind==PK_WEAPON && you.hands_reqd(w.it)==HANDS_TWO && you.shield())
                unequip_item(*you.shield(), /*msg=*/false, /*skip_effects=*/false);
            // jewellery full-swap: if the relevant slot(s) are full, drop the weaker worn.
            // (Engine try_equip_item handles a free slot; for a full slot we unequip first.)
            // find/ materialise the piece in the pack
            int idx = -1;
            for (int i=0;i<ENDOFPACK;++i)
                if (!item_is_equipped(you.inv[i]) && _same_piece(you.inv[i], w.it)
                    && can_equip_item(you.inv[i]))
                { idx = i; break; }
            const bool materialised = (idx < 0);
            if (idx < 0)
                idx = _ap_take_item(w.it, w.where);          // HACK: true-move into pack
            if (idx >= 0 && try_equip_item(you.inv[idx]))
            {
                _ap_why(make_stringf("equip projected-best %s (+%.2f; %s)",
                            w.kind==PK_WEAPON?"weapon":equip_slot_name(w.slot,true).c_str(),
                            w.gain, materialised ? "true-moved" : "from pack"));
                autopilot_recompute_projections(true);       // refresh -> no stale re-act
                return CMD_NEXT_CMD;
            }
        }
    }

    // pack = equipped gear only: drop one spare per base type, per turn.
    for (object_class_type b : { OBJ_ARMOUR, OBJ_WEAPONS, OBJ_JEWELLERY })
        if (_ap_drop_one_spare(b))
        { _ap_why("drop gear spare (re-materialise on demand)");
          autopilot_recompute_projections(true); return CMD_NEXT_CMD; }
    return CMD_NO_CMD;
}
```
> **Jewellery full-swap detail:** rings have two physical slots. If `try_equip_item` cannot auto-place because both ring slots are full, unequip the **weaker-scoring worn ring** first. Implement: before the `try_equip_item`, for `w.kind==PK_JEWEL && w.slot==SLOT_RING`, if both ring slots are occupied, compare `_jewellery_score` of each worn ring, `unequip_item(weaker, false, false)`. Amulet is single — unequip the worn amulet if present and the winner beats it. Verify the ring-slot occupancy API (`you.equipment` ring iteration) before coding; if 0.34's `try_equip_item` already prompts/auto-swaps under `DIS_CONFIRMATIONS`, the explicit unequip may be unnecessary — test both.

- [ ] **Step 3: Trim `_policy_gear`.**

`_policy_equip_gear` now owns weapon + jewellery. Delete the weapon + free-slot-jewellery logic from `_policy_gear` (~3006-3066). If nothing remains, delete `_policy_gear` entirely and remove its dispatch entry; otherwise leave the residual.

- [ ] **Step 4: Rewire `_decide`.**

Replace (`autopilot.cc:5443-5446`):
```cpp
    else if ((c = _policy_equip_armor()) != CMD_NO_CMD)
        result = c, pol = "equip_armor";
    else if ((c = _policy_gear()) != CMD_NO_CMD)
        result = c, pol = "gear";
```
with:
```cpp
    else if ((c = _policy_equip_gear()) != CMD_NO_CMD)
        result = c, pol = "equip_gear";
```
(plus the residual `_policy_gear` line only if Step 3 kept it).

- [ ] **Step 5: Build.**
Run: `cd crawl-ref/source && make -j"$(nproc)" 2>&1 | tail -25` → clean. Remove the now-dead `s_arm_winners`/`arm_winner`/`_collect_slot_candidates`/`_render_armor_table`/`_armour_known_sig`/`_maybe_recompute_armor` if any references remain (compiler will flag unused statics only as warnings; delete dead code for cleanliness).

- [ ] **Step 6: Deep live test — acting across all domains.**
```
cd crawl-ref/source
CRAWL_AP_MAX_TURNS=4000 AP_DUMP_EVERY=100 CRAWL_AUTOPILOT_FAST=1 \
  CRAWL_AUTOPILOT_TELEMETRY=../../util/ap_tests/.debug/telem.jsonl \
  ./crawl -name t8 -species Mi -background Fi -extra-opt-first "weapon=war axe" \
  -seed 3 -autopilot >/dev/null 2>&1
grep -o 'equip projected-best [a-z]*' ../../util/ap_tests/.debug/decisions.jsonl | sort | uniq -c
```
Expected: `equip projected-best weapon`, `… body`, `… ring`/`… amulet` events appear when better pieces are known; the pack converges to equipped gear (spares dropped); **no duplicate items** (each materialise removed a floor original — confirm via stash search). No crash, no spin-suicide attributable to the gear policy.

- [ ] **Step 7: Commit.**
```bash
cd /home/agent/repos/crawl
git add crawl-ref/source/autopilot.cc
git commit -m "Projection: unified _policy_equip_gear (weapon+armour+jewellery; true-move, 2H offhand, ring swap)"
```

---

## Task 9: Update `CLAUDE.md` (project notes) to the unified system

**Why:** `CLAUDE.md` is the first thing the next session reads; it must describe the unified pipeline, the true-move (not the fabricate hack), the new domains, the new env knobs, and the Ctrl-D force-recompute. (Per the user's global rule, `CLAUDE.md` is committed; the spec/plan under `docs/` are not.)

**Files:**
- Modify: `crawl-ref/source/../../CLAUDE.md` (repo-root `CLAUDE.md`).

- [ ] **Step 1: Replace the separate skill/armour bullets with one "benefit projection" section.**

Collapse the "Skill training" + "Armor projection + summon/equip" + "GAME-LOGIC HACK — item teleport" bullets into a unified description: ONE pipeline (enumerate → project → score → render → act) over domains {Skills, Body, Offhand, Helmet, Gloves, Boots, Cloak, Weapon, Ring, Amulet}; shared `proj_stats` + `_proj_score` (weights `AP_W_SURVIVE`/`AP_W_KILL`/`AP_W_RESIST` = 1/20/0.5, old `AP_SKW_*`/`AP_ARM_*` honoured as aliases); skills project via skill-injection, armour/weapon via content-swap (2-handers fold in shield-loss analytically; melee-only — ranged + magic staves excluded), jewellery via the `_jewellery_score` heuristic. Acting equips the highest-gain winner, **true-moving** it into the pack.

- [ ] **Step 2: Replace the fabricate-hack paragraph with the true-move description.**

State that `_ap_take_item` (`level_excursion` + `destroy_item` + `move_item_to_inv`) **removes the physical original** and adds it to the pack at zero turn cost — **no duplicates** (abort-if-not-removed; add-before-destroy so a full pack can't vaporise the item). This is the only intentional game-state mutation.

- [ ] **Step 3: Update the env-knobs + Ctrl-D lines.**

Add `AP_W_SURVIVE`/`AP_W_KILL`/`AP_W_RESIST` (note old aliases). Update the Ctrl-D bullet: "re-dump + **force-recompute every projection** first". Note Ctrl-D now calls `autopilot_recompute_projections(true)`.

- [ ] **Step 4: Verify + commit.**
```bash
cd /home/agent/repos/crawl
git add CLAUDE.md
git commit -m "CLAUDE.md: document unified benefit-projection + true-move + Ctrl-D force-recompute"
```

---

## Final deep-test pass (after all tasks)

Run after Task 9, before declaring done. (Per `CLAUDE.md`: no test suite — this is the verification.)

- [ ] **Build clean from scratch:** `cd crawl-ref/source && make -j"$(nproc)" 2>&1 | tail -5` — no errors/warnings in `autopilot.cc`.
- [ ] **RNG-free model check:** `CRAWL_AP_NOMODEL=1` run does not crash; projections are deterministic across two identical-seed runs (diff the `latest.txt` projection block at the same turn).
- [ ] **No-duplicate invariant (the central spec requirement):** drive a seed long enough to trigger several materialises; after each, run the in-game stash search (`Ctrl-F ..`) / inspect `decisions.jsonl` and confirm the `[known: N id]` count does not accumulate phantom copies and the source tiles are emptied.
- [ ] **Multi-seed smoke:** seeds 1, 3, 7, 30 to ~Lair, `CRAWL_AUTOPILOT_FAST=1 AP_DUMP_EVERY=100`; confirm no crash, no gear-policy-induced spin-suicide, and each domain's table renders with the new format.
- [ ] **Snapshot replay:** take a `Ctrl-T` snapshot on a turn with a rich projection table, `util/ap_tests/play_snapshot.sh`, and confirm Ctrl-D force-recompute + the unified table behave on the replayed state.
- [ ] **Ctrl-D force-recompute:** by-hand, confirm a freshly-seen piece appears in the table the instant Ctrl-D is pressed.

---

## Self-review (run by the plan author before execution)

- **Spec coverage:** Goal 1 (Ctrl-D recompute) → Task 3. Goal 2 (less-noisy tables: drop NOW/yardstick-legend, drop `[worn]` → `would wear`, aligned headered cols, one shared yardstick) → Task 5. Goal 3 (true-move, no duplicates) → Task 2. Goal 4 (unify + weapons + jewellery + shields) → Tasks 4–8 (shields = the `SLOT_OFFHAND` armour domain, already covered). ✔
- **Type consistency:** `proj_stats`, `proj_cand`, `proj_winner`, `proj_domain`, `proj_kind` used consistently Tasks 4–8; `_read_stats`/`_proj_score`/`_w`/`_project_cand`/`_enumerate_domain`/`_render_domain`/`_recompute_all_domains`/`_project_weapon_stats`/`_ap_take_item`/`_ap_drop_one_spare`/`_policy_equip_gear`/`autopilot_recompute_projections` names stable across tasks. `known_item.where` (level_pos) introduced Task 1, consumed Tasks 2/5. ✔
- **Known risks flagged inline:** slot-enum spellings (verify pre-code), `jewellery_is_amulet`/`jewellery_is_ring`, `HANDS_TWO`, ring full-swap vs `try_equip_item` auto-swap under `DIS_CONFIRMATIONS`, `level_excursion` headless safety (guarded by abort-if-not-removed), unarmed-weapon projection fallback. ✔
- **Verification method:** every task ends with `make -j` + a targeted live-run/dump check — the project's actual (and only) verification path. No pytest invented. ✔
