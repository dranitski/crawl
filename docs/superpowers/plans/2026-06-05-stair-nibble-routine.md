# Stair-Nibble Routine Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Add a `_policy_stair_nibble` to the DCSS autopilot that, on arriving at a fresh level, works it from every parent-level down-stair entrance (shout + radius-25 clear + ascend, repeated) before full-clearing it.

**Architecture:** One self-contained navigation policy with an explicit 3-phase state machine (CLEAR_RADIUS → ASCEND → GOTO_NEXT), inserted just above `_policy_stair_first` in `_decide()`. It owns navigation only; all fighting/peeling stays with the higher combat/stairdance/survival policies that pre-empt it every tick. A per-level turn budget abandons (never suicides) if it fails to converge. State persists to `you.props`.

**Tech Stack:** C++ (DCSS 0.34.1 engine), single file `crawl-ref/source/autopilot.cc`. No unit-test suite — validation is `make` + hand-driven replay per `crawl-ref/CLAUDE.md` / project `CLAUDE.md`.

**Spec:** `docs/superpowers/specs/2026-06-05-stair-nibble-routine-design.md`

---

## Conventions for this codebase

- **No test framework.** Each task's gate is: incremental build is clean
  (`cd crawl-ref/source && make -j"$(nproc)"` — autopilot.cc-only builds are ~4s).
  Behavioural validation is the final hand-driven task.
- **No new `command_type` / no widely-included headers** (keeps the 4s incremental build).
- All new file-static state lives in `autopilot.cc` alongside `s_cleared_levels` /
  `s_visited_down`.
- Reused existing helpers (already defined in the file): `_is_stone_down(feat)`,
  `_is_up_stair(feat)`, `_explore_target()`, `_travel_to(coord)`, `_step_toward(coord)`,
  `_nearest_feat(pred)`, `_ap_why(string)`, `_ser_lp(level_pos)` / `_parse_lp(string)`.
- Commit after each task. Match the repo's commit style (check `git log --oneline -5`;
  recent autopilot commits read like `Autopilot: <summary>`).

---

## File Structure

- **Modify only:** `crawl-ref/source/autopilot.cc`
  - New block: nibble state + `_down_stairs_known()` + `_policy_stair_nibble()` (placed just
    before `_mode_arrival_shout` / `_policy_stair_first`, i.e. near line ~4498).
  - Edit: the arrival-detection block (~line 6662) — add the nibble re-anchor hook + parent
    down-stair-count capture.
  - Edit: `_decide()` dispatch (~line 6949) — insert the policy call above `stair_first`.
  - Edit: `_persist_ap_state` (~6280) / `_restore_ap_state` (~6303) — persist nibble state.
- **Modify:** `crawl-ref/source/CLAUDE.md`... actually the project notes file is the repo
  root `CLAUDE.md` — update its "Key tactics" line and "Env knobs" list.

---

## Task 1: Add nibble state, the down-stair counter, and the policy skeleton

**Files:**
- Modify: `crawl-ref/source/autopilot.cc` (insert a new block immediately ABOVE the
  `// SHOUT-AND-WAIT ON ARRIVAL` comment that precedes `_mode_arrival_shout`, ~line 4498)

- [ ] **Step 1: Insert the state declarations, the counter helper, and the policy**

Insert this block immediately before the `// SHOUT-AND-WAIT ON ARRIVAL (issue 4):` comment
(the one just above `static command_type _mode_arrival_shout()`):

```cpp
// ---- STAIR-NIBBLE ROUTINE (user-specified) ------------------------------------
// Work a fresh level from EVERY entrance before full-clearing it. DCSS stone stairs are
// paired+reversible: descending the parent level L-1's down-stair i lands us on L's up-stair
// i, and ascending it returns to that same down-stair. So to reach a DIFFERENT (possibly
// disconnected) part of L we ascend, traverse the already-cleared parent to a different
// down-stair, and descend it. At each arrival point arrival_shout pulls near-stair packs (it
// runs above us), the combat policies kill them, then we explore radius AP_NIBBLE_R around the
// arrival stair; once that entrance is clear we ascend FROM THE ARRIVAL STAIR (so the parent
// down-stair we land on is exactly the entrance we just worked), mark it used, walk to the next
// unused parent down-stair, and descend. When every parent down-stair has been used we mark L
// nibbled and yield to normal explore/descend (which full-clears L and dives to L+1, re-arming
// the routine for L+1). Navigation only -- all fighting stays with the higher policies. Backstop:
// AP_NIBBLE_BUDGET turns/level, then abandon (NEVER suicide). Off-switch AP_NO_NIBBLE.
enum ap_nib_phase { NIB_CLEAR = 0, NIB_ASCEND = 1, NIB_GOTONEXT = 2 };
static set<level_id>     s_nibbled;            // levels whose routine is complete/abandoned
static level_id          s_nib_level;          // level L being nibbled (invalid id = inactive)
static int               s_nib_phase = NIB_CLEAR;
static coord_def         s_nib_anchor;         // arrival up-stair on L (the CLEAR_RADIUS anchor)
static set<level_pos>    s_nib_used;            // parent down-stairs already worked (L-1 coords)
static int               s_nib_start_turn = 0;  // you.num_turns when the routine for L began
static bool              s_nib_arrived = false; // arrival detection -> (re)anchor needed
static int               s_nib_prev_down = 0;   // down-stairs known on the level we were on LAST tick
static map<level_id,int> s_nib_parent_down;     // L -> parent L-1's down-stair count (captured at descent)

// Count stone down-stairs currently KNOWN on the level we are standing on.
static int _down_stairs_known()
{
    int n = 0;
    for (rectangle_iterator ri(1); ri; ++ri)
        if (env.map_knowledge(*ri).known()
            && _is_stone_down(env.map_knowledge(*ri).feat()))
        {
            ++n;
        }
    return n;
}

static command_type _policy_stair_nibble()
{
    if (getenv("AP_NO_NIBBLE"))
        return CMD_NO_CMD;
    const level_id here = level_id::current();

    // (Re)anchor whenever arrival detection saw us descend onto a deeper level.
    if (s_nib_arrived)
    {
        s_nib_arrived = false;
        if (!s_nibbled.count(here))
        {
            if (s_nib_level != here)           // a NEW level to consider nibbling
            {
                const int pd = s_nib_parent_down.count(here) ? s_nib_parent_down[here] : 0;
                if (here.depth < 2 || pd < 2)  // branch-entry/D:1, or single entrance -> skip
                {
                    s_nibbled.insert(here);
                    s_nib_level = level_id();
                }
                else
                {
                    s_nib_level      = here;
                    s_nib_used.clear();
                    s_nib_start_turn = you.num_turns;
                }
            }
            if (s_nib_level == here)           // (re)anchor on the up-stair we landed on
            {
                s_nib_anchor = you.pos();
                s_nib_phase  = NIB_CLEAR;
            }
        }
    }

    // Active on L for CLEAR/ASCEND, or on the parent for GOTO_NEXT.
    const level_id parent = s_nib_level.is_valid()
        ? level_id(s_nib_level.branch, s_nib_level.depth - 1) : level_id();
    const bool active = s_nib_level.is_valid() && !s_nibbled.count(s_nib_level)
        && (here == s_nib_level
            || (s_nib_phase == NIB_GOTONEXT && here == parent));
    if (!active)
        return CMD_NO_CMD;

    return CMD_NO_CMD;   // phases filled in by Task 2
}
```

- [ ] **Step 2: Build**

Run: `cd crawl-ref/source && make -j"$(nproc)"`
Expected: clean build (the policy is defined but not yet called — a `-Wunused-function`
warning on `_policy_stair_nibble`/`_down_stairs_known` is acceptable at this step; the repo
builds without `-Werror`). If it errors, fix before continuing.

- [ ] **Step 3: Commit**

```bash
cd /home/agent/repos/crawl
git add crawl-ref/source/autopilot.cc
git commit -m "Autopilot: stair-nibble state + skeleton (gating: depth>=2, parent >=2 downstairs)"
```

---

## Task 2: Implement the three phases (CLEAR_RADIUS / ASCEND / GOTO_NEXT)

**Files:**
- Modify: `crawl-ref/source/autopilot.cc` (the `return CMD_NO_CMD;   // phases filled in by Task 2`
  line at the end of `_policy_stair_nibble`)

- [ ] **Step 1: Replace the placeholder return with the budget check + the three phases**

Replace this exact line:

```cpp
    return CMD_NO_CMD;   // phases filled in by Task 2
}
```

with:

```cpp
    // Budget backstop: abandon (NEVER suicide) if the routine fails to converge.
    static const int budget = []{
        const char *e = getenv("AP_NIBBLE_BUDGET"); int v = e ? atoi(e) : 600;
        return v > 0 ? v : 600;
    }();
    if (you.num_turns - s_nib_start_turn > budget)
    {
        _ap_why("nibble: budget exhausted -> abandon (normal explore/descend resumes)");
        s_nibbled.insert(s_nib_level);
        s_nib_level = level_id();
        return CMD_NO_CMD;
    }

    static const int R = []{
        const char *e = getenv("AP_NIBBLE_R"); int v = e ? atoi(e) : 25;
        return v > 0 ? v : 25;
    }();

    // PHASE 1: explore the nearest frontier within R of the arrival up-stair.
    if (s_nib_phase == NIB_CLEAR)
    {
        const coord_def target = _explore_target();
        if (!target.origin() && grid_distance(target, s_nib_anchor) <= R)
        {
            _ap_why(make_stringf("nibble: clear radius %d around arrival @(%d,%d)",
                                 R, s_nib_anchor.x, s_nib_anchor.y));
            return _travel_to(target);
        }
        s_nib_phase = NIB_ASCEND;   // radius charted (or nothing left): this entrance is done
    }

    // PHASE 2: ascend FROM THE ARRIVAL STAIR so we land on its paired parent down-stair.
    if (s_nib_phase == NIB_ASCEND)
    {
        if (you.pos() == s_nib_anchor && _is_up_stair(env.grid(you.pos())))
        {
            s_nib_phase = NIB_GOTONEXT;
            _ap_why("nibble: ascend from the arrival stair to reach the next entrance");
            return CMD_GO_UPSTAIRS;
        }
        if (_is_up_stair(env.grid(s_nib_anchor)) && _step_toward(s_nib_anchor) != CMD_NO_CMD)
        {
            _ap_why("nibble: return to the arrival stair to ascend");
            return _travel_to(s_nib_anchor);
        }
        // Anchor lost/unreachable: fall back to the nearest up-stair (still a valid entrance).
        if (_is_up_stair(env.grid(you.pos())))
        {
            s_nib_phase = NIB_GOTONEXT;
            _ap_why("nibble: ascend (fallback up-stair) to reach the next entrance");
            return CMD_GO_UPSTAIRS;
        }
        const coord_def up = _nearest_feat(_is_up_stair);
        if (up.origin())
        {
            _ap_why("nibble: no reachable up-stair -> complete");
            s_nibbled.insert(s_nib_level);
            s_nib_level = level_id();
            return CMD_NO_CMD;
        }
        _ap_why("nibble: walk to an up-stair to ascend");
        return _travel_to(up);
    }

    // PHASE 3: on the parent level -- mark the entrance we just used, go to the next one.
    if (s_nib_phase == NIB_GOTONEXT)
    {
        if (here != parent)
            return CMD_NO_CMD;     // not on the parent (e.g. a shaft) -> let others act
        if (_is_stone_down(env.grid(you.pos())))
            s_nib_used.insert(level_pos(here, you.pos()));

        coord_def best; int best_d = INT_MAX;
        for (rectangle_iterator ri(1); ri; ++ri)
        {
            const coord_def p = *ri;
            if (!env.map_knowledge(p).known()
                || !_is_stone_down(env.map_knowledge(p).feat())
                || s_nib_used.count(level_pos(here, p)))
            {
                continue;
            }
            const int d = grid_distance(you.pos(), p);
            if (d < best_d && _step_toward(p) != CMD_NO_CMD)   // reachable
            {
                best_d = d;
                best   = p;
            }
        }
        if (best.origin())
        {
            _ap_why("nibble: all entrances worked -> complete");
            s_nibbled.insert(s_nib_level);
            s_nib_level = level_id();
            return CMD_NO_CMD;     // normal explore/descend resumes (full-clear L, dive to L+1)
        }
        if (grid_distance(you.pos(), best) > 1)
        {
            _ap_why(make_stringf("nibble: go to next entrance down-stair @(%d,%d)",
                                 best.x, best.y));
            return _travel_to(best);
        }
        _ap_why("nibble: descend to the next entrance");
        return CMD_GO_DOWNSTAIRS;  // -> arrival on L; arrival detection re-anchors via s_nib_arrived
    }

    return CMD_NO_CMD;
}
```

- [ ] **Step 2: Build**

Run: `cd crawl-ref/source && make -j"$(nproc)"`
Expected: clean build. (`_down_stairs_known`/`_policy_stair_nibble` may still warn as
unused until Tasks 3-4 wire them in.) Fix any compile error before continuing.

- [ ] **Step 3: Commit**

```bash
cd /home/agent/repos/crawl
git add crawl-ref/source/autopilot.cc
git commit -m "Autopilot: stair-nibble CLEAR/ASCEND/GOTO_NEXT phases + budget backstop"
```

---

## Task 3: Hook arrival detection — re-anchor flag + parent down-stair count

**Files:**
- Modify: `crawl-ref/source/autopilot.cc` (the arrival-detection block, ~line 6662)

- [ ] **Step 1: Extend the arrival-detection block**

Find this block (search for `// ARRIVAL DETECTION (issue 4):`):

```cpp
    {
        static bool      have_prev = false;
        static level_id  prev_level;
        const level_id   cur = level_id::current();
        if (have_prev && cur != prev_level && cur.absdepth() > prev_level.absdepth())
        {
            s_pending_arrival = true;
            s_arrival_shouted = false;
            s_arrival_waits   = 0;
        }
        prev_level = cur;
        have_prev  = true;
    }
```

Replace it with (adds the nibble re-anchor flag, the parent down-count capture, and the
per-tick down-count snapshot):

```cpp
    {
        static bool      have_prev = false;
        static level_id  prev_level;
        const level_id   cur = level_id::current();
        if (have_prev && cur != prev_level && cur.absdepth() > prev_level.absdepth())
        {
            s_pending_arrival = true;
            s_arrival_shouted = false;
            s_arrival_waits   = 0;
            // NIBBLE: we just descended onto `cur`. s_nib_prev_down still holds the down-stair
            // count of the level we were on LAST tick (the parent, fully known since descend is
            // gated on cleared). Record it as cur's entrance count, and ask the nibble policy to
            // (re)anchor on the up-stair we just landed on.
            s_nib_parent_down[cur] = s_nib_prev_down;
            s_nib_arrived = true;
        }
        prev_level = cur;
        have_prev  = true;
        // Snapshot THIS tick's down-stair count for the next tick's arrival check.
        s_nib_prev_down = _down_stairs_known();
    }
```

- [ ] **Step 2: Build**

Run: `cd crawl-ref/source && make -j"$(nproc)"`
Expected: clean build.

- [ ] **Step 3: Commit**

```bash
cd /home/agent/repos/crawl
git add crawl-ref/source/autopilot.cc
git commit -m "Autopilot: arrival hook sets nibble re-anchor flag + captures parent down-stair count"
```

---

## Task 4: Wire `_policy_stair_nibble` into the `_decide()` dispatch

**Files:**
- Modify: `crawl-ref/source/autopilot.cc` (`_decide()`, just above the `stair_first` call,
  ~line 6947)

- [ ] **Step 1: Insert the dispatch call above `stair_first`**

Find this snippet in `_decide()`:

```cpp
    // stair_first runs just above explore: chart each reachable downstair (clearing
    // near-stair packs en route via the policies above) before the full-level sweep.
    else if ((c = _policy_stair_first()) != CMD_NO_CMD)
        result = c, pol = "stair_first";
```

Insert immediately BEFORE it:

```cpp
    // stair-nibble: on a fresh multi-entrance level, work every parent down-stair entrance
    // (shout+radius-clear+ascend) before full-clearing. Owns navigation only; the combat
    // policies above still pre-empt every tick. Self-gates (inert once the level is nibbled).
    else if ((c = _policy_stair_nibble()) != CMD_NO_CMD)
        result = c, pol = "nibble";
    // stair_first runs just above explore: chart each reachable downstair (clearing
    // near-stair packs en route via the policies above) before the full-level sweep.
    else if ((c = _policy_stair_first()) != CMD_NO_CMD)
        result = c, pol = "stair_first";
```

- [ ] **Step 2: Build**

Run: `cd crawl-ref/source && make -j"$(nproc)"`
Expected: clean build, no unused-function warnings for the nibble symbols now.

- [ ] **Step 3: Commit**

```bash
cd /home/agent/repos/crawl
git add crawl-ref/source/autopilot.cc
git commit -m "Autopilot: dispatch _policy_stair_nibble above stair_first in _decide()"
```

---

## Task 5: Persist nibble state across save/reload

**Files:**
- Modify: `crawl-ref/source/autopilot.cc` (`_persist_ap_state` ~6280, `_restore_ap_state` ~6303)

- [ ] **Step 1: Add the persist lines**

In `_persist_ap_state`, immediately before the closing `}` (after the `ap_temple_done` line),
add:

```cpp
    // NIBBLE: levels already worked + the in-progress routine (resume after reload).
    string nb;
    for (const level_id &l : s_nibbled)
        nb += (nb.empty() ? "" : ",") + l.describe();
    you.props["ap_nibbled"] = nb;
    you.props["ap_nib_level"]      = s_nib_level.is_valid() ? s_nib_level.describe() : "";
    you.props["ap_nib_phase"]      = s_nib_phase;
    you.props["ap_nib_anchor"]     = make_stringf("%d,%d", s_nib_anchor.x, s_nib_anchor.y);
    you.props["ap_nib_start_turn"] = s_nib_start_turn;
    string nu;
    for (const level_pos &lp : s_nib_used)
        nu += (nu.empty() ? "" : ";") + _ser_lp(lp);
    you.props["ap_nib_used"] = nu;
```

- [ ] **Step 2: Add the restore lines**

In `_restore_ap_state`, immediately before its closing `}` (after the `ap_temple_done`
restore), add:

```cpp
    if (you.props.exists("ap_nibbled"))
        for (const string &t : split_string(",", you.props["ap_nibbled"].get_string()))
            if (!t.empty())
                s_nibbled.insert(level_id::parse_level_id(t));
    if (you.props.exists("ap_nib_level"))
    {
        const string s = you.props["ap_nib_level"].get_string();
        s_nib_level = s.empty() ? level_id() : level_id::parse_level_id(s);
    }
    if (you.props.exists("ap_nib_phase"))
        s_nib_phase = you.props["ap_nib_phase"].get_int();
    if (you.props.exists("ap_nib_anchor"))
    {
        const vector<string> xy = split_string(",", you.props["ap_nib_anchor"].get_string());
        if (xy.size() == 2)
            s_nib_anchor = coord_def(atoi(xy[0].c_str()), atoi(xy[1].c_str()));
    }
    if (you.props.exists("ap_nib_start_turn"))
        s_nib_start_turn = you.props["ap_nib_start_turn"].get_int();
    if (you.props.exists("ap_nib_used"))
        for (const string &t : split_string(";", you.props["ap_nib_used"].get_string()))
        {
            const level_pos lp = _parse_lp(t);
            if (lp.is_valid()) s_nib_used.insert(lp);
        }
```

- [ ] **Step 3: Build**

Run: `cd crawl-ref/source && make -j"$(nproc)"`
Expected: clean build.

- [ ] **Step 4: Commit**

```bash
cd /home/agent/repos/crawl
git add crawl-ref/source/autopilot.cc
git commit -m "Autopilot: persist stair-nibble state (nibbled set + in-progress routine) to you.props"
```

---

## Task 6: Update project notes (`CLAUDE.md`)

**Files:**
- Modify: `CLAUDE.md` (repo root) — the "Key tactics" line and the "Env knobs" section

- [ ] **Step 1: Add the nibble to the Key tactics priority list**

In the `**Key tactics** (priority order):` paragraph, find the segment
`→ **`stair_first`** (chart each reachable downstair before full-explore) → **`explore`** → `descend`.`
and replace it with:

```
→ **`stair_nibble`** (on a fresh multi-entrance level, work EVERY parent down-stair
entrance — shout + radius-25 clear + ascend — before full-clearing; navigation only, combat
policies pre-empt; per-level turn budget abandons cleanly, never suicides) → **`stair_first`**
(chart each reachable downstair before full-explore) → **`explore`** → `descend`.
```

- [ ] **Step 2: Add the env knobs**

In the `**Tactic toggles (A/B):**` line, append `, AP_NO_NIBBLE` to the list. Then, in the
`**2026-06 fix toggles**` paragraph (or as a new short line under Env knobs), add:

```
- **Stair-nibble:** `AP_NO_NIBBLE` (disable the per-entrance routine), `AP_NIBBLE_R` (radius
  around each arrival stair, default 25), `AP_NIBBLE_BUDGET` (per-level turn backstop before
  abandoning the routine, default 600).
```

- [ ] **Step 3: Commit**

```bash
cd /home/agent/repos/crawl
git add CLAUDE.md
git commit -m "Docs: note stair-nibble tactic + AP_NO_NIBBLE/AP_NIBBLE_R/AP_NIBBLE_BUDGET knobs"
```

---

## Task 7: Hand-driven validation (per project CLAUDE.md — no test suite)

**Files:** none (manual replay).

- [ ] **Step 1: Pick a seed with a known multi-down-stair early level and launch manually**

```bash
cd crawl-ref/source
./crawl -name nib1 -species Mi -background Fi -extra-opt-first "weapon=war axe" -seed 1
```

In a second pane:

```bash
watch -n0.2 cat /home/agent/repos/crawl/util/ap_tests/.debug/latest.txt
```

- [ ] **Step 2: Step the autopilot and confirm the multi-entrance loop**

Descend to a level whose PARENT has ≥2 stone down-stairs (D:2+). Press `Ctrl-V` repeatedly.
Expected progression visible in `latest.txt`'s `pol`/why line:
- `pol = nibble` with `nibble: clear radius 25 around arrival @(x,y)` while exploring near
  the arrival up-stair,
- then `nibble: ascend from the arrival stair ...` (a `<` / up-stairs command),
- then on the parent: `nibble: go to next entrance down-stair @(x,y)` and
  `nibble: descend to the next entrance` (a `>`),
- a NEW arrival point on the level below, and the cycle repeats,
- finally `nibble: all entrances worked -> complete`, after which `pol` becomes
  `explore`/`descend` (normal full-clear then dive).

- [ ] **Step 3: Confirm the degenerate + backstop cases**

- On a level whose parent has exactly ONE down-stair, confirm `pol` never becomes `nibble`
  (it goes straight to `stair_first`/`explore`) — the `depth>=2 && parent>=2` gate.
- Run a seed with `CRAWL_AP_MAX_TURNS` and observe that no run wedges in an ascend/descend
  ping-pong: either the routine completes or `nibble: budget exhausted -> abandon` appears
  and normal explore/descend resumes. Confirm no `stuck`/`level-cap` suicide is caused by the
  nibble.

- [ ] **Step 4: A/B the Dungeon piety cost (optional but recommended)**

Run the same seed twice to a fixed depth, once with `AP_NO_NIBBLE=1` and once without
(keep `CRAWL_AUTOPILOT_TELEMETRY` on). Compare turns-per-level and whether Trog piety stays
above the Berserk threshold. Record the finding; if Dungeon nibbling decays piety badly,
note that `AP_NO_NIBBLE` is the mitigation (design decision: routine runs all branches by
default).

- [ ] **Step 5: Final clean build**

Run: `cd crawl-ref/source && make -j"$(nproc)"`
Expected: clean build. The feature is complete.

---

## Self-review notes (addressed)

- **Termination guarantee:** ASCEND uses the recorded `s_nib_anchor` up-stair, so the parent
  down-stair landed on is exactly the entrance just cleared; GOTO_NEXT marks it used and only
  ever picks UNUSED parent down-stairs — a finite set — so the routine always converges (and
  the budget is a second backstop).
- **Watchdog:** unchanged; `here != wd_level` already resets the per-level entry/anchor
  timers on every ascend/descend, so the intentional oscillation never trips the
  level-cap/`stuck` suicide. The budget is the nibble-specific non-converge guard.
- **Re-arming after completion:** `s_nibbled` is keyed per `level_id`; descending back through
  a nibbled level is inert, and a genuinely new level (L+1) re-arms via `s_nib_arrived`.
- **Name consistency:** `s_nib_level`/`s_nib_phase`/`s_nib_anchor`/`s_nib_used`/
  `s_nib_start_turn`/`s_nib_arrived`/`s_nib_prev_down`/`s_nib_parent_down`/`s_nibbled` and
  the phases `NIB_CLEAR`/`NIB_ASCEND`/`NIB_GOTONEXT` are used identically across all tasks.
```
