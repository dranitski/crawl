/**
 * @file
 * @brief Native C auto-player implementation. See autopilot.h.
 *
 * Architecture: autopilot_next_command() runs a fixed priority of policies and
 * returns the first action a policy proposes:
 *
 *   1. survival  - quaff a known healing potion when badly hurt
 *   2. retreat   - when critically wounded with a reachable threat, flee to stairs
 *   3. combat    - approach / attack the nearest reachable hostile
 *   4. gear      - equip armour upgrades into empty light aux slots when safe
 *   5. rest      - recover HP when no hostile is in view
 *   6. explore   - autoexplore the current level (also handles pickup)
 *   7. descend   - travel toward the Lair entrance, else deeper down stairs
 *
 * Each policy returns a command_type, or CMD_NO_CMD to "pass" to the next
 * policy. A policy that performs a direct action itself returns CMD_NEXT_CMD.
 *
 * The goal is to reach Lair:1. The module keeps no knowledge of game internals
 * beyond reading published state (you.*, env.*) and issuing ordinary commands.
 */

#include "AppHdr.h"

#include "autopilot.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <ctime>
#include <vector>

#include "ability.h"
#include "ability-type.h"
#include "act-iter.h"
#include "cio.h"
#include "coord.h"
#include "god-type.h"
#include "coordit.h"
#include "disable-type.h"
#include "end.h"
#include "env.h"
#include "equipment-slot.h"
#include "hiscores.h"
#include "item-prop.h"
#include "item-prop-enum.h"
#include "item-use.h"
#include "items.h"
#include "level-id.h"
#include "mon-util.h"
#include "player-equip.h"
#include "message.h"
#include "monster.h"
#include "options.h"
#include "player.h"
#include "potion-type.h"
#include "religion.h"
#include "shopping.h"
#include "shop-type.h"
#include "state.h"
#include "stringutil.h"
#include "terrain.h"
#include "travel.h"
#include "zot.h"

// ----------------------------------------------------------------------------
// Module state
// ----------------------------------------------------------------------------

static bool s_active = false;

// --- profiling counters (gated by CRAWL_AUTOPILOT_LOG) ---
static double s_decide_cpu = 0;  // CPU seconds inside autopilot_next_command
static double s_path_cpu = 0;    // CPU seconds inside travel_pathfind helpers
static long s_decide_calls = 0;
static long s_path_calls = 0;
static inline double _cpu() { return (double) clock() / CLOCKS_PER_SEC; }

bool autopilot_active() { return s_active; }

void autopilot_set_active(bool on)
{
    s_active = on;
}

void autopilot_toggle()
{
    s_active = !s_active;
    if (crawl_state.io_inited)
        mprf(MSGCH_PLAIN, "Autopilot %s.", s_active ? "engaged" : "disengaged");
}

// Optional progress log for automated testing, gated by an env var. Appends a
// line whenever the current level changes. No effect during normal play.
static void _log_progress()
{
    const char *path = getenv("CRAWL_AUTOPILOT_LOG");
    if (!path)
        return;
    static string last_place;
    const string place = level_id::current().describe();
    if (place == last_place)
        return;
    last_place = place;
    if (FILE *f = fopen(path, "a"))
    {
        fprintf(f, "turns=%d place=%s hp=%d/%d decide_cpu=%.2f path_cpu=%.2f "
                   "calls=%ld pathcalls=%ld\n",
                you.num_turns, place.c_str(), you.hp, you.hp_max,
                s_decide_cpu, s_path_cpu, s_decide_calls, s_path_calls);
        fclose(f);
    }
}

// ----------------------------------------------------------------------------
// Pacing and input
// ----------------------------------------------------------------------------

static int _delay_ms()
{
    static int cached = -1;
    if (cached < 0)
    {
        const char *v = getenv("CRAWL_AUTOPILOT_DELAY");
        cached = v ? atoi(v) : 50;
        if (cached < 0)
            cached = 0;
    }
    return cached;
}

void autopilot_pace()
{
    const int ms = _delay_ms();
    if (ms > 0)
        delay(ms);
}

// Tunable engagement parameters, read once from the environment so a parameter
// sweep can explore values without rebuilding. Defaults are the current policy.
struct engage_cfg
{
    int  disengage_pct; // HP%: below this, flee a *serious* threat to the stairs
    int  buff_pack;     // buff when this many hostiles are within 2 tiles
    bool focus_ranged;  // prefer attacking reachable casters/archers first
    int  stuck_turns;   // no-progress turns before the watchdog forces a reroute
    int  branch_xl;     // min XL before diving into a Lair rune sub-branch
    bool prefer_okawaru;// prefer an Okawaru altar over Trog (Heroism is rank-1)
    int  temple_depth;  // only detour to the Temple at/after this Dungeon depth
};

static const engage_cfg &cfg()
{
    static engage_cfg c;
    static bool init = false;
    if (!init)
    {
        init = true;
        auto envi = [](const char *k, int d) {
            const char *v = getenv(k); return v ? atoi(v) : d; };
        c.disengage_pct  = envi("AP_DISENGAGE_PCT", 45);
        c.buff_pack      = envi("AP_BUFF_PACK", 2);
        c.focus_ranged   = envi("AP_FOCUS_RANGED", 1) != 0;
        c.stuck_turns    = envi("AP_STUCK_TURNS", 500);
        c.branch_xl      = envi("AP_BRANCH_XL", 10);
        c.prefer_okawaru = envi("AP_PREFER_OKAWARU", 0) != 0;
        // Detour to the Temple as soon as it is found: these seeds rarely have an
        // early overflow altar, so the Temple is the only god source and joining
        // ASAP banks the most kill-piety (gating it deeper measurably regressed).
        c.temple_depth   = envi("AP_TEMPLE_DEPTH", 1);
    }
    return c;
}

void autopilot_poll_input()
{
    // Drain any buffered keys; Ctrl-A toggles autopilot off, others are ignored
    // (so the autopilot keeps driving rather than stalling on stray input).
    while (kbhit())
    {
        if (getch_ck() == CONTROL('A'))
        {
            autopilot_toggle();
            return;
        }
    }
}

// ----------------------------------------------------------------------------
// Helpers
// ----------------------------------------------------------------------------

static bool _is_down_stair(dungeon_feature_type f)
{
    return f == DNGN_STONE_STAIRS_DOWN_I
        || f == DNGN_STONE_STAIRS_DOWN_II
        || f == DNGN_STONE_STAIRS_DOWN_III
        || f == DNGN_ESCAPE_HATCH_DOWN;
}

// Stone down stairs only -- NOT escape hatches. Hatches drop 1-3 levels at once
// and are one-way, so descending via them skips whole levels of XP/loot and
// leaves the character badly underleveled (a major death cause). Normal descent
// and flight use these; only the stuck-watchdog falls back to any down feature.
static bool _is_stone_down(dungeon_feature_type f)
{
    return f == DNGN_STONE_STAIRS_DOWN_I
        || f == DNGN_STONE_STAIRS_DOWN_II
        || f == DNGN_STONE_STAIRS_DOWN_III;
}

static bool _is_up_stair(dungeon_feature_type f)
{
    return f == DNGN_STONE_STAIRS_UP_I
        || f == DNGN_STONE_STAIRS_UP_II
        || f == DNGN_STONE_STAIRS_UP_III
        || f == DNGN_ESCAPE_HATCH_UP;
}

// Nearest map-known cell whose feature satisfies the predicate.
template <typename Pred>
static coord_def _nearest_feat(Pred pred)
{
    coord_def best;
    int best_dist = INT_MAX;
    for (rectangle_iterator ri(1); ri; ++ri)
    {
        if (!env.map_knowledge(*ri).known())
            continue;
        if (!pred(env.map_knowledge(*ri).feat()))
            continue;
        const int d = grid_distance(you.pos(), *ri);
        if (d < best_dist)
        {
            best_dist = d;
            best = *ri;
        }
    }
    return best;
}

static monster *_nearest_hostile()
{
    monster *best = nullptr;
    int best_dist = INT_MAX;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you))
            continue;
        if (m->attitude != ATT_HOSTILE)
            continue;
        if (m->is_firewood())
            continue;
        const int d = grid_distance(you.pos(), m->pos());
        if (d < best_dist)
        {
            best_dist = d;
            best = m;
        }
    }
    return best;
}

// A monster that can hurt us without being adjacent: spellcasters (orc wizard,
// Ijyb), priests (orc priest smiting), and archers/throwers (gnoll with stones).
// These cause the burst deaths and can't be out-positioned by standing still,
// so the combat policy prioritizes killing them.
static bool _ranged_threat(const monster *m)
{
    return m->has_spells() || m->is_actual_spellcaster() || m->is_priest()
        || m->is_archer();
}

// Survey the hostiles in view. Fills the number adjacent, the number within two
// tiles (pack proximity), whether any is a ranged/caster threat, and the peak
// individual threat level. Returns the nearest hostile (or nullptr).
struct threat_survey
{
    int  adjacent = 0;
    int  within2  = 0;
    int  max_threat = -1;
    bool ranged = false;
};

static threat_survey _survey()
{
    threat_survey s;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || m->is_firewood())
        {
            continue;
        }
        const int d = grid_distance(you.pos(), m->pos());
        if (d <= 1) s.adjacent++;
        if (d <= 2) s.within2++;
        const int thr = (int) mons_threat_level(*m, false);
        if (thr != MTHRT_UNDEF && thr > s.max_threat) s.max_threat = thr;
        if (_ranged_threat(m)) s.ranged = true;
    }
    return s;
}

// A threat worth escaping rather than trading blows with: a pack at our flanks,
// or anything that can burst us from range.
static bool _serious_threat(const threat_survey &s)
{
    return s.adjacent >= 2 || s.ranged || s.max_threat >= MTHRT_NASTY;
}

// --- inventory lookups for the consumable policies ---

// First identified potion of the given type in the pack, or nullptr.
static item_def *_find_potion(potion_type pt)
{
    for (int i = 0; i < ENDOFPACK; ++i)
    {
        item_def &it = you.inv[i];
        if (it.defined() && it.base_type == OBJ_POTIONS && it.is_identified()
            && it.sub_type == pt)
        {
            return &it;
        }
    }
    return nullptr;
}

// First identified scroll of the given type in the pack, or nullptr.
static item_def *_find_scroll(scroll_type st)
{
    for (int i = 0; i < ENDOFPACK; ++i)
    {
        item_def &it = you.inv[i];
        if (it.defined() && it.base_type == OBJ_SCROLLS && it.is_identified()
            && it.sub_type == st)
        {
            return &it;
        }
    }
    return nullptr;
}

// First *unidentified* potion in the pack, or nullptr. Used as a last-ditch
// gamble when about to die: most early potions help (heal/curing/might/haste/
// berserk/brilliance) and quaffing one costs nothing extra when death is certain.
static item_def *_find_unid_potion()
{
    for (int i = 0; i < ENDOFPACK; ++i)
    {
        item_def &it = you.inv[i];
        if (it.defined() && it.base_type == OBJ_POTIONS && !it.is_identified())
            return &it;
    }
    return nullptr;
}

static item_def *_find_unid_scroll()
{
    for (int i = 0; i < ENDOFPACK; ++i)
    {
        item_def &it = you.inv[i];
        if (it.defined() && it.base_type == OBJ_SCROLLS && !it.is_identified())
            return &it;
    }
    return nullptr;
}

// One step toward target along the travel pathfinder, or CMD_NO_CMD if there
// is no reachable next step. Moving into a hostile resolves as an attack.
static command_type _step_toward(const coord_def &target)
{
    if (grid_distance(you.pos(), target) <= 1)
    {
        const coord_def d = target - you.pos();
        // A diagonal step between two solid cells is an illegal "squeeze": the
        // engine silently refuses it (no turn elapses), which used to busy-loop
        // the autopilot forever. If the direct step would squeeze, fall through
        // to the pathfinder, which only returns legal moves.
        const bool squeeze = d.x != 0 && d.y != 0
            && cell_is_solid(you.pos() + coord_def(d.x, 0))
            && cell_is_solid(you.pos() + coord_def(0, d.y));
        if (!squeeze)
            return direction_to_command(d.x, d.y);
    }

    const double t0 = _cpu();
    travel_pathfind tp;
    tp.set_src_dst(you.pos(), target);
    tp.set_ignore_danger();
    const coord_def next = tp.pathfind(RMODE_TRAVEL);
    s_path_cpu += _cpu() - t0;
    ++s_path_calls;
    if (next.origin() || next == you.pos())
        return CMD_NO_CMD;

    const coord_def d = next - you.pos();
    return direction_to_command(d.x, d.y);
}

// Head toward target. Prefer engine autotravel (fast, multi-turn); if travel
// refuses to start (e.g. a monster is in view), single-step along the
// pathfinder instead, which is robust to visible-but-irrelevant monsters.
// Returns CMD_NEXT_CMD if travel started, a step command, or CMD_NO_CMD if the
// target is unreachable.
static command_type _travel_to(const coord_def &target)
{
    // Probe reachability first; only commit to multi-turn travel if we can
    // actually step toward the target. This avoids calling start_travel (which
    // mutates you.running / level_target before its own safety checks) purely as
    // a reachability test and leaving those globals stale on an unreachable goal.
    const command_type step = _step_toward(target);
    if (step == CMD_NO_CMD)
        return CMD_NO_CMD;
    // Multi-turn autotravel runs synchronously inside this call. With a hostile
    // around it can wedge in the travel/safety machinery (i_feel_safe + delay),
    // and the progress watchdog -- which only runs between decisions -- can't
    // see a hang that never returns here. When anything hostile is in view,
    // single-step instead so every move re-enters the decision loop.
    if (_nearest_hostile())
        return step;
    start_travel(target);
    if (you.running)
        return CMD_NEXT_CMD;
    return step;
}

// ----------------------------------------------------------------------------
// Policies
// ----------------------------------------------------------------------------

// --- god (Trog) ---------------------------------------------------------
// Trog is the ideal melee god: Berserk on demand (no potion needed), Trog's Hand
// regeneration, and Brothers in Arms in emergencies, all fuelled by killing
// (which we do constantly) and forbidding only spellcasting (which we never do).

static bool _invoke(ability_type abil)
{
    if (!player_has_ability(abil) || !check_ability_possible(abil, true))
        return false;
    return activate_talent(get_talent(abil), nullptr);
}

static bool _wants_god(god_type g) { return g == GOD_TROG || g == GOD_OKAWARU; }

// Whether we've already visited the Ecumenical Temple (so we don't loop back to
// it if it had no melee-god altar). Reset per game when we re-enter D:1.
static bool s_temple_done = false;

// Join a melee god: take a Trog/Okawaru altar we are on or that is known on this
// level; otherwise make a one-time detour into the Ecumenical Temple, whose
// altars are guaranteed. Only runs when safe (placed after combat).
static command_type _policy_god()
{
    if (!you_worship(GOD_NO_GOD) || _nearest_hostile())
        return CMD_NO_CMD;

    if (_wants_god(feat_altar_god(env.grid(you.pos()))))
    {
        join_religion(feat_altar_god(env.grid(you.pos())));
        return CMD_NEXT_CMD;
    }
    // Prefer the configured melee god's altar, then any wanted altar, on this
    // level. Okawaru's Heroism is usable at rank 1 (piety 30) -- far earlier than
    // Trog's Hand (rank 2, piety 50) -- so Okawaru can be the better default.
    const god_type first = cfg().prefer_okawaru ? GOD_OKAWARU : GOD_TROG;
    coord_def t = _nearest_feat([first](dungeon_feature_type f)
                                { return feat_altar_god(f) == first; });
    if (t.origin())
        t = _nearest_feat([](dungeon_feature_type f)
                          { return _wants_god(feat_altar_god(f)); });
    if (!t.origin())
        return _travel_to(t);

    // No altar here: detour into the Temple, but only once we're deep enough that
    // an early overflow altar is unlikely -- joining ASAP banks more kill-piety,
    // which is what unlocks the god's payload before the Lair.
    if (!s_temple_done && level_id::current().branch == BRANCH_DUNGEON
        && level_id::current().depth >= cfg().temple_depth)
    {
        if (env.grid(you.pos()) == DNGN_ENTER_TEMPLE)
            return CMD_GO_DOWNSTAIRS;
        t = _nearest_feat([](dungeon_feature_type f)
                          { return f == DNGN_ENTER_TEMPLE; });
        if (!t.origin())
            return _travel_to(t);
    }
    return CMD_NO_CMD;
}

// Layered emergency response, hurt -> critical:
//   1. quaff a known healing potion (heal wounds, then curing);
//   2. when critical with a real threat, read a known teleport scroll to escape;
//   3. last-ditch: quaff an *unidentified* potion (positive expected value when
//      death is otherwise certain -- it may be heal/might/haste/berserk/curing).
// Prior to this the autopilot died with a full emergency kit unused in ~96% of
// runs; this is the single biggest lever found in the death telemetry.
static command_type _policy_survival()
{
    // Cure serious poison before it ticks us to death -- this can happen from a
    // high HP bar (killer bees, adders), so it is checked before the HP gate.
    // poison_survival() is the HP we'd be left with after all queued poison.
    if (get_player_poisoning() > 0 && poison_survival() <= you.hp_max / 3)
        if (item_def *p = _find_potion(POT_CURING))
            if (drink(p))
                return CMD_NEXT_CMD;

    const bool hurt = you.hp * 100 < you.hp_max * 40;
    const bool crit = you.hp * 100 < you.hp_max * 30;
    if (!hurt)
        return CMD_NO_CMD;

    if (item_def *p = _find_potion(POT_HEAL_WOUNDS))
        if (drink(p))
            return CMD_NEXT_CMD;
    if (item_def *p = _find_potion(POT_CURING))
        if (drink(p))
            return CMD_NEXT_CMD;

    // Surrounded and losing: summon Brothers in Arms to split the pack's attacks
    // off us, then Trog's Hand to sustain. Both are huge for surviving a burst.
    if (_nearest_hostile() && _survey().adjacent >= 2
        && _invoke(ABIL_TROG_BROTHERS_IN_ARMS))
    {
        return CMD_NEXT_CMD;
    }
    // Trog's Hand: strong regeneration to sustain a fight we're losing (after
    // instant heals, which a burst needs more).
    if (_nearest_hostile() && _invoke(ABIL_TROG_HAND))
        return CMD_NEXT_CMD;

    if (!crit)
        return CMD_NO_CMD;

    // No known healing left and critically wounded.
    monster *m = _nearest_hostile();
    if (m && !you.duration[DUR_TELEPORT])
        if (item_def *s = _find_scroll(SCR_TELEPORTATION))
            if (read(s))
                return CMD_NEXT_CMD;

    // Cornered by a pack with no known escape: read an unidentified scroll as a
    // last resort. ~1/3 of early scrolls escape (teleport/blink/fear/fog); when
    // death is otherwise near-certain the gamble's EV is strongly positive. Only
    // when actually surrounded (>=2 adjacent) so we don't burn scrolls on a fight
    // we could win. Distinct from reading scrolls proactively (which wastes them).
    if (m && !you.confused() && _survey().adjacent >= 2
        && !_find_scroll(SCR_TELEPORTATION))
    {
        if (item_def *s = _find_unid_scroll())
            if (read(s))
                return CMD_NEXT_CMD;
    }

    if (item_def *p = _find_unid_potion())
        if (drink(p))
            return CMD_NEXT_CMD;

    return CMD_NO_CMD;
}

// Number of non-solid (steppable-into for a monster) tiles around a cell -- a
// proxy for how many enemies can attack something standing there. A corridor is
// 2, a doorway/corner ~3, an open room 5-8.
static int _open_neighbors(const coord_def &p)
{
    int n = 0;
    for (adjacent_iterator ai(p); ai; ++ai)
        if (in_bounds(*ai) && !cell_is_solid(*ai))
            ++n;
    return n;
}

// Pre-emptively back into a corridor/corner when a pack is closing in, so fewer
// monsters can reach us at once. Fires only before we're surrounded, only while
// healthy, and only when standing in the open; once we're in a choke (or can't
// improve) it yields and we fight. Strictly-decreasing exposure + never stepping
// toward the enemy centroid keeps it from oscillating or walking into the pack.
static command_type _policy_position()
{
    if (you.hp * 100 < you.hp_max * 40)
        return CMD_NO_CMD; // too hurt to maneuver; survival/retreat own this

    int within2 = 0, adj = 0, cnt = 0;
    coord_def sum;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || m->is_firewood())
        {
            continue;
        }
        const int d = grid_distance(you.pos(), m->pos());
        if (d <= 2) { ++within2; sum += m->pos(); ++cnt; }
        if (d <= 1) ++adj;
    }
    if (within2 < 2 || adj >= 2)
        return CMD_NO_CMD; // not a closing pack, or already engaged/surrounded
    const int here_exp = _open_neighbors(you.pos());
    if (here_exp <= 3)
        return CMD_NO_CMD; // already in a choke; stand and fight

    const coord_def cen(sum.x / cnt, sum.y / cnt);
    const int here_cen = grid_distance(you.pos(), cen);
    int best_exp = here_exp;
    coord_def best;
    bool found = false;
    for (adjacent_iterator ai(you.pos()); ai; ++ai)
    {
        const coord_def p = *ai;
        if (!in_bounds(p))
            continue;
        const dungeon_feature_type f = env.grid(p);
        if (!you.can_pass_through_feat(f) || !you.is_habitable_feat(f)
            || is_feat_dangerous(f) || feat_is_trap(f) || monster_at(p))
        {
            continue;
        }
        if (grid_distance(p, cen) < here_cen)
            continue; // never step toward the pack
        const int e = _open_neighbors(p);
        if (e < best_exp) { best_exp = e; best = p; found = true; }
    }
    if (found)
    {
        const coord_def d = best - you.pos();
        return direction_to_command(d.x, d.y);
    }
    return CMD_NO_CMD;
}

// True stairdancing: against a pack too big to fight head-on at a dangerous depth,
// dance on an up-stair. Ascending takes only the 1-2 *adjacent* followers up with
// us onto the (already-cleared, safe) level above, where we kill them and rest;
// descending re-engages a pack now thinned by those kills. Repeating peels a
// deadly pack apart a couple monsters at a time -- the canonical melee answer to
// being surrounded, and the thing flat flee-to-stairs (late, unproductive) lacked.
// Fires only at depth, for a real pack, while healthy enough to reach the stair.
static command_type _policy_stairdance()
{
    const level_id here = level_id::current();
    if (here.branch == BRANCH_DUNGEON && here.depth < 6)
        return CMD_NO_CMD; // early Dungeon: just fight, packs are weak
    if (you.hp * 100 < you.hp_max * 35)
        return CMD_NO_CMD; // too hurt to reach the stair; survival/retreat own it
    const threat_survey s = _survey();
    if (s.within2 < 3)
        return CMD_NO_CMD; // not a real pressing pack
    const dungeon_feature_type hf = env.grid(you.pos());
    if (_is_up_stair(hf) && s.within2 >= 2)
        return CMD_GO_UPSTAIRS; // on the stair with the pack on us -> peel + escape
    const coord_def t = _nearest_feat(_is_up_stair);
    if (!t.origin())
    {
        const command_type step = _step_toward(t);
        if (step != CMD_NO_CMD)
            return step; // reposition onto the up-stair
    }
    return CMD_NO_CMD; // no up-stair reachable; fall through to fight
}

// Buff into a tough melee fight while still healthy. Minotaurs hit very hard
// under Might/Berserk, so ending a dangerous fight faster both prevents
// attrition deaths and accelerates leveling (the other dominant death factor).
// Only fires at high HP against an imminent (<=2 tiles) tough/nasty hostile so a
// buffed kill, not a buffed retreat, is the plan.
static command_type _policy_buff()
{
    if (you.hp * 100 < you.hp_max * 60)
        return CMD_NO_CMD;
    if (you.berserk() || you.duration[DUR_EXHAUSTED] || you.duration[DUR_MIGHT])
        return CMD_NO_CMD;

    const threat_survey s = _survey();
    // Worth a buff: an imminent pack (>= buff_pack hostiles within 2 tiles) or a
    // single genuinely tough/nasty monster within striking range.
    const bool pack  = s.within2 >= cfg().buff_pack;
    const bool tough = s.adjacent >= 1 && s.max_threat >= MTHRT_TOUGH;
    if (!pack && !tough)
        return CMD_NO_CMD;

    // Okawaru's Heroism (rank 1, piety>=30) is a flat skill boost -- +to-hit, AC,
    // EV and damage on every swing -- and is reachable at the piety we actually
    // reach, unlike Trog's higher-rank payload. _invoke no-ops if not worshipped
    // or below rank, so both gods' buff paths are safe to list unconditionally.
    if (_invoke(ABIL_OKAWARU_HEROISM))
        return CMD_NEXT_CMD;
    if (s.max_threat >= MTHRT_NASTY && _invoke(ABIL_OKAWARU_FINESSE))
        return CMD_NEXT_CMD;
    // Trog's Berserk is free and on demand -- the strongest melee buff we have.
    if (_invoke(ABIL_TROG_BERSERK))
        return CMD_NEXT_CMD;
    // Against a genuinely nasty pack, summon Brothers in Arms: berserk allies that
    // absorb the pack's attacks and add damage -- the best answer to the surround-
    // bursts that otherwise cap us at the Lair entrance.
    if (s.max_threat >= MTHRT_NASTY && _invoke(ABIL_TROG_BROTHERS_IN_ARMS))
        return CMD_NEXT_CMD;
    // Berserk potion for the truly nasty fights (huge for a Minotaur); otherwise
    // Might (pure upside, no exhaustion) to crush packs faster.
    if (s.max_threat >= MTHRT_NASTY)
        if (item_def *p = _find_potion(POT_BERSERK_RAGE))
            if (you.can_go_berserk(true, true) && drink(p))
                return CMD_NEXT_CMD;
    if (item_def *p = _find_potion(POT_MIGHT))
        if (drink(p))
            return CMD_NEXT_CMD;
    if (item_def *p = _find_potion(POT_HASTE))
        if (drink(p))
            return CMD_NEXT_CMD;
    return CMD_NO_CMD;
}

// When critically wounded with a reachable threat, escape down (or up) the
// stairs rather than trade blows to the death. Taking the stairs resets the
// encounter; the rest policy then heals us on the next level.
static command_type _policy_retreat()
{
    const threat_survey s = _survey();
    const bool crit   = you.hp * 100 < you.hp_max * 30;
    const bool losing = you.hp * 100 < you.hp_max * cfg().disengage_pct
                        && _serious_threat(s);
    if (!crit && !losing)
        return CMD_NO_CMD;
    monster *m = _nearest_hostile();
    if (!m)
        return CMD_NO_CMD; // nothing to flee; rest/heal handles recovery

    // Instant escape from a fight we are losing: a known teleport scroll.
    if (!you.duration[DUR_TELEPORT])
        if (item_def *sc = _find_scroll(SCR_TELEPORTATION))
            if (read(sc))
                return CMD_NEXT_CMD;

    // Fleeing on foot only works if we can gain ground. A same-speed monster
    // that is already adjacent just follows us step for step -- and follows us
    // through stairs too -- so a stair shuffle only bleeds HP. If the nearest
    // threat is adjacent, stand and fight (combat/buff will handle it, ideally
    // with a berserk) rather than oscillate to death.
    if (grid_distance(you.pos(), m->pos()) <= 1)
        return CMD_NO_CMD;

    // Otherwise change levels: taking the stairs drops the whole encounter.
    // Prefer going *up* to an already-cleared, safer level where we can rest to
    // full and re-engage -- fleeing *down* would only deepen an already-
    // underleveled character into harder territory.
    const dungeon_feature_type f = env.grid(you.pos());
    if (_is_up_stair(f))
        return CMD_GO_UPSTAIRS;
    if (_is_stone_down(f))
        return CMD_GO_DOWNSTAIRS;

    coord_def st = _nearest_feat(_is_up_stair);
    if (st.origin())
        st = _nearest_feat(_is_stone_down);
    if (!st.origin())
        return _step_toward(st);
    return CMD_NO_CMD; // nowhere to flee; stand and fight
}

// Step toward a hostile to attack it. Tries the travel pathfinder first (good
// in mazes / out of LOS), then a greedy fallback: the nearest traversable, safe,
// unoccupied neighbour that gets strictly closer. The fallback is essential
// because travel_pathfind routes *to* the monster's tile, which is occupied, so
// at some geometries (notably distance 2) it reports no progress — which used
// to soft-lock the autopilot into CMD_SAFE_WAIT forever while the monster sat
// just out of reach (no turn advanced, so the monster froze too).
static command_type _combat_step(const monster *m)
{
    const coord_def tpos = m->pos();
    const coord_def here = you.pos();
    if (grid_distance(here, tpos) <= 1)
    {
        const coord_def d = tpos - here;
        return direction_to_command(d.x, d.y); // adjacent: attack
    }

    const command_type step = _step_toward(tpos);
    if (step != CMD_NO_CMD)
        return step;

    int best_d = grid_distance(here, tpos);
    coord_def best;
    bool found = false;
    for (adjacent_iterator ai(here); ai; ++ai)
    {
        const coord_def p = *ai;
        if (!in_bounds(p))
            continue;
        const int d = grid_distance(p, tpos);
        if (d >= best_d)
            continue; // must get strictly closer
        const dungeon_feature_type f = env.grid(p);
        if (!you.can_pass_through_feat(f) || !you.is_habitable_feat(f))
            continue;
        if (is_feat_dangerous(f) || feat_is_trap(f))
            continue;
        if (monster *o = monster_at(p))
            if (o != m)
                continue; // don't body-block on another monster
        best_d = d;
        best = p;
        found = true;
    }
    if (found)
    {
        const coord_def d = best - here;
        return direction_to_command(d.x, d.y);
    }
    return CMD_NO_CMD; // genuinely unreachable; let explore/descend proceed
}

// Attack the best target we can actually reach. Ranged/casters (which deal the
// burst damage) are hunted first when AP_FOCUS_RANGED is set, then by raw threat,
// then by proximity. We try targets in priority order and take the first that
// yields a step, so an unreachable smiter behind a wall doesn't freeze us.
static command_type _policy_combat()
{
    vector<monster *> hostiles;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (m && m->visible_to(&you) && m->attitude == ATT_HOSTILE
            && !m->is_firewood())
        {
            hostiles.push_back(m);
        }
    }
    if (hostiles.empty())
        return CMD_NO_CMD;

    const bool focus = cfg().focus_ranged;
    stable_sort(hostiles.begin(), hostiles.end(),
        [focus](const monster *a, const monster *b)
        {
            if (focus && _ranged_threat(a) != _ranged_threat(b))
                return _ranged_threat(a); // ranged threats first
            const int ta = (int) mons_threat_level(*a, false);
            const int tb = (int) mons_threat_level(*b, false);
            if (ta != tb)
                return ta > tb;            // then more threatening
            return grid_distance(you.pos(), a->pos())
                 < grid_distance(you.pos(), b->pos()); // then nearer
        });

    for (monster *m : hostiles)
    {
        const command_type c = _combat_step(m);
        if (c != CMD_NO_CMD)
            return c;
    }
    return CMD_NO_CMD;
}

// Recover HP between fights and before descending. Only rests when no hostile
// is in view (the engine would refuse/interrupt otherwise), so this runs after
// the combat policy has already declined.
static command_type _policy_rest()
{
    if (_nearest_hostile())
        return CMD_NO_CMD;
    // Recover only when meaningfully hurt. Topping off after every scratch used
    // to burn ~45% of all turns (rest-to-full fires once per call); that both
    // wasted the time budget and multiplied monster exposure. We rest to full
    // separately just before descending (see _policy_descend).
    if (you.hp * 100 < you.hp_max * 50)
        return CMD_REST;
    return CMD_NO_CMD;
}

// Equip armour upgrades from the pack when safe: fill empty light aux slots.
// Minotaurs can't wear helmets (can_equip_item handles that).
// Equipment value helpers. We compare only *known* enchantments (base type is
// always visible; the +N is read only once identified) so the autopilot never
// decides on information a human player couldn't see.
static int _body_ac(const item_def &it)
{
    return armour_prop(it.sub_type, PARM_AC) + (it.is_identified() ? it.plus : 0);
}
static int _weapon_value(const item_def &it)
{
    return property(it, PWPN_DAMAGE) + (it.is_identified() ? 2 * it.plus : 0);
}

// Equip the best gear we own, when safe. Body-armour and weapon upgrades (which
// the old policy skipped) are the biggest reliable survival/damage levers.
static command_type _policy_gear()
{
    if (_nearest_hostile())
        return CMD_NO_CMD;

    // 1. Best wearable body armour. For a non-casting Minotaur the AC of heavy
    //    armour easily beats its encumbrance; try_equip_item auto-swaps the
    //    currently worn piece (single-candidate slot, no prompt).
    {
        item_def *cur = you.equipment.get_first_slot_item(SLOT_BODY_ARMOUR);
        int best_v = cur ? _body_ac(*cur) : -1;
        item_def *best = nullptr;
        for (int i = 0; i < ENDOFPACK; ++i)
        {
            item_def &it = you.inv[i];
            if (!it.defined() || it.base_type != OBJ_ARMOUR || item_is_equipped(it))
                continue;
            if (get_armour_slot(it) != SLOT_BODY_ARMOUR || !can_equip_item(it))
                continue;
            if (_body_ac(it) > best_v) { best_v = _body_ac(it); best = &it; }
        }
        if (best && try_equip_item(*best))
            return CMD_NEXT_CMD;
    }

    // 2. Best one-handed axe (stay in our trained Axes skill; one-handed keeps a
    //    shield). Enchantment/brand upgrades to the war axe are the big win.
    {
        item_def *cur = you.weapon();
        int best_v = (cur && item_attack_skill(*cur) == SK_AXES)
                     ? _weapon_value(*cur) : -1;
        item_def *best = nullptr;
        for (int i = 0; i < ENDOFPACK; ++i)
        {
            item_def &it = you.inv[i];
            if (!it.defined() || it.base_type != OBJ_WEAPONS || item_is_equipped(it))
                continue;
            if (item_attack_skill(it) != SK_AXES || !can_equip_item(it))
                continue;
            if (hands_reqd(&you, OBJ_WEAPONS, it.sub_type) != HANDS_ONE)
                continue;
            if (_weapon_value(it) > best_v) { best_v = _weapon_value(it); best = &it; }
        }
        if (best && try_equip_item(*best))
            return CMD_NEXT_CMD;
    }

    // 3. Fill empty light aux slots (cloak/gloves/boots/offhand incl. shields).
    for (int i = 0; i < ENDOFPACK; ++i)
    {
        item_def &it = you.inv[i];
        if (!it.defined() || it.base_type != OBJ_ARMOUR || item_is_equipped(it))
            continue;
        if (!can_equip_item(it))
            continue;
        const equipment_slot slot = get_armour_slot(it);
        if (slot != SLOT_CLOAK && slot != SLOT_GLOVES && slot != SLOT_BOOTS
            && slot != SLOT_OFFHAND)
        {
            continue;
        }
        if (you.equipment.get_first_slot_item(slot))
            continue;
        if (try_equip_item(it))
            return CMD_NEXT_CMD;
    }
    return CMD_NO_CMD;
}

// How much we want to buy a given shop item. Only items we can fully evaluate
// (known consumables; armour/weapons by base type) score > 0, so we never gamble
// gold on an unidentified scroll/potion. Reliable escape (teleport) ranks highest
// because dying *surrounded* with no escape is the current death ceiling.
static int _shop_value(const item_def &it)
{
    if (it.base_type == OBJ_SCROLLS && it.is_identified())
    {
        switch (it.sub_type)
        {
        case SCR_TELEPORTATION: return 100;
        case SCR_BLINKING:      return 60;
        case SCR_FEAR:          return 40;
        case SCR_FOG:           return 30;
        default:                return 0;
        }
    }
    if (it.base_type == OBJ_POTIONS && it.is_identified())
    {
        switch (it.sub_type)
        {
        case POT_HEAL_WOUNDS:  return 90;
        case POT_CURING:       return 70;
        case POT_HASTE:        return 40;
        case POT_MIGHT:        return 35;
        case POT_BERSERK_RAGE: return 35;
        case POT_RESISTANCE:   return 30;
        default:               return 0;
        }
    }
    if (it.base_type == OBJ_ARMOUR && get_armour_slot(it) == SLOT_BODY_ARMOUR
        && can_equip_item(it))
    {
        item_def *cur = you.equipment.get_first_slot_item(SLOT_BODY_ARMOUR);
        const int gain = _body_ac(it) - (cur ? _body_ac(*cur) : 0);
        return gain > 0 ? 20 + gain * 3 : 0;
    }
    if (it.base_type == OBJ_WEAPONS && item_attack_skill(it) == SK_AXES
        && can_equip_item(it)
        && hands_reqd(&you, OBJ_WEAPONS, it.sub_type) == HANDS_ONE)
    {
        item_def *cur = you.weapon();
        const int base = (cur && item_attack_skill(*cur) == SK_AXES)
                         ? _weapon_value(*cur) : 0;
        const int gain = _weapon_value(it) - base;
        return gain > 0 ? 20 + gain * 2 : 0;
    }
    return 0;
}

// Buy useful gear and -- crucially -- escape/heal consumables from a shop on the
// current level. We stand *adjacent* to the entrance and purchase via the API;
// stepping onto the entrance would open the interactive (blocking) shop menu.
static command_type _policy_shop()
{
    if (_nearest_hostile() || you.gold <= 0)
        return CMD_NO_CMD;

    const coord_def spos = _nearest_feat([](dungeon_feature_type f)
                                         { return f == DNGN_ENTER_SHOP; });
    if (spos.origin())
        return CMD_NO_CMD;
    shop_struct *shop = shop_at(spos);
    if (!shop || shop->stock.empty())
        return CMD_NO_CMD;

    int best_i = -1, best_score = 0;
    for (int i = 0; i < (int) shop->stock.size(); ++i)
    {
        if (item_price(shop->stock[i], *shop) > you.gold)
            continue;
        const int s = _shop_value(shop->stock[i]);
        if (s > best_score) { best_score = s; best_i = i; }
    }
    if (best_i < 0)
        return CMD_NO_CMD; // nothing here worth our gold

    if (grid_distance(you.pos(), spos) > 1)
    {
        // Travel to the nearest walkable tile adjacent to the shop, never onto it.
        coord_def goal;
        int bd = INT_MAX;
        for (adjacent_iterator ai(spos); ai; ++ai)
        {
            const coord_def p = *ai;
            if (!in_bounds(p) || cell_is_solid(p)
                || !you.can_pass_through_feat(env.grid(p)))
            {
                continue;
            }
            const int d = grid_distance(you.pos(), p);
            if (d < bd) { bd = d; goal = p; }
        }
        if (goal.origin())
            return CMD_NO_CMD;
        return _travel_to(goal);
    }

    if (autopilot_buy(*shop, level_pos(level_id::current(), spos), best_i))
        return CMD_NEXT_CMD;
    return CMD_NO_CMD;
}

// Nearest reachable unexplored frontier square, or origin if the reachable part
// of the level is fully explored. Mirrors the engine's autoexplore floodfill
// but never refuses because a monster happens to be in view.
static coord_def _explore_target()
{
    const double t0 = _cpu();
    travel_pathfind tp;
    tp.set_floodseed(you.pos(), true);
    const coord_def whereto = tp.pathfind(RMODE_EXPLORE);
    s_path_cpu += _cpu() - t0;
    ++s_path_calls;
    if (whereto.origin() || whereto == you.pos())
        return coord_def();
    return whereto;
}

static command_type _policy_explore()
{
    const coord_def target = _explore_target();
    if (target.origin())
        return CMD_NO_CMD;
    return _travel_to(target);
}

// Lair rune sub-branches: each holds a rune at its bottom and is the most
// reachable first rune for a melee character.
static bool _is_subbranch_entry(dungeon_feature_type f)
{
    return f == DNGN_ENTER_SWAMP || f == DNGN_ENTER_SNAKE
        || f == DNGN_ENTER_SHOALS || f == DNGN_ENTER_SPIDER;
}

// The instant the Lair entrance is known (and we are leveled enough to dive),
// rush to it and enter -- BEFORE full-clearing the rest of the deadly D:8-11
// Dungeon, which is where the bot otherwise dies without ever reaching the Lair.
// The Lair is the leveling ground toward a rune; getting INTO it is the gate.
// Runs above explore in the dispatch (so it pre-empts the lethal full-clear) but
// below combat/survival (threats handled first). Below branch_xl we keep clearing
// the Dungeon to gain levels first.
static command_type _policy_seek_lair()
{
    if (level_id::current().branch != BRANCH_DUNGEON)
        return CMD_NO_CMD;
    if (you.experience_level < cfg().branch_xl)
        return CMD_NO_CMD; // level up in the Dungeon before diving into the Lair
    const dungeon_feature_type hf = env.grid(you.pos());
    if (hf == DNGN_ENTER_LAIR)
    {
        if (you.hp < you.hp_max && !_nearest_hostile())
            return CMD_REST; // top off before diving in
        return CMD_GO_DOWNSTAIRS;
    }
    const coord_def t = _nearest_feat([](dungeon_feature_type f)
                                      { return f == DNGN_ENTER_LAIR; });
    if (!t.origin())
        return _travel_to(t);
    return CMD_NO_CMD;
}

// Head toward the first rune: Dungeon -> Lair -> a Lair sub-branch -> its bottom,
// where exploration + autopickup grabs the rune. We take a branch transition we
// are standing on, otherwise travel to the highest-priority known objective for
// the current branch, otherwise just descend.
static command_type _policy_descend()
{
    const branch_type br = level_id::current().branch;
    const dungeon_feature_type hf = env.grid(you.pos());
    const bool strong = you.experience_level >= cfg().branch_xl;

    // The Temple holds no rune and only goes up: once we've explored it (joined a
    // god or confirmed it has none), leave via the branch exit (DNGN_EXIT_TEMPLE,
    // which is NOT a plain up stair) back to the Dungeon.
    if (br == BRANCH_TEMPLE)
    {
        s_temple_done = true;
        auto is_up = [](dungeon_feature_type f)
                     { return _is_up_stair(f) || feat_is_branch_exit(f); };
        if (is_up(hf))
            return CMD_GO_UPSTAIRS;
        const coord_def u = _nearest_feat(is_up);
        if (!u.origin())
            return _travel_to(u);
        return CMD_NO_CMD;
    }

    bool take = _is_stone_down(hf);
    if (hf == DNGN_ENTER_LAIR && br == BRANCH_DUNGEON)
        take = true;
    if (_is_subbranch_entry(hf) && br == BRANCH_LAIR && strong)
        take = true;
    if (take)
    {
        // Top off to full before diving into the unknown (only when safe).
        if (you.hp < you.hp_max && !_nearest_hostile())
            return CMD_REST;
        return CMD_GO_DOWNSTAIRS;
    }

    coord_def t;
    // In the Lair: dive into a rune sub-branch once we are strong enough.
    if (br == BRANCH_LAIR && strong)
    {
        t = _nearest_feat(_is_subbranch_entry);
        if (!t.origin())
            return _travel_to(t);
    }
    // In the Dungeon: make for the Lair entrance once we have found it.
    if (br == BRANCH_DUNGEON)
    {
        t = _nearest_feat([](dungeon_feature_type f)
                          { return f == DNGN_ENTER_LAIR; });
        if (!t.origin())
            return _travel_to(t);
    }
    // Otherwise keep descending (deeper Dungeon, deeper Lair toward a sub-branch
    // we have yet to find, or down a rune branch toward its rune). Stone stairs
    // only -- never hatches, which skip levels and underlevel us.
    t = _nearest_feat(_is_stone_down);
    if (!t.origin())
        return _travel_to(t);

    return CMD_NO_CMD;
}

// Watchdog escape. Triggered only when we've made no progress for a long time
// (chasing erratic monsters that never close, or stranded on a level whose down
// stairs we can't reach). Abandons the current behaviour and leaves the level:
// descend if we can (also progress), else go up to reroute connectivity, else
// push exploration to discover a way out. Converts what used to be tens of
// thousands of wasted turns into either progress or a clean death.
static command_type _unstick()
{
    const dungeon_feature_type here = env.grid(you.pos());
    if (here == DNGN_ENTER_LAIR || _is_down_stair(here))
        return CMD_GO_DOWNSTAIRS;
    if (_is_up_stair(here))
        return CMD_GO_UPSTAIRS;

    coord_def t = _nearest_feat(_is_down_stair);
    if (!t.origin())
    {
        const command_type c = _travel_to(t);
        if (c != CMD_NO_CMD)
            return c;
    }
    t = _nearest_feat(_is_up_stair);
    if (!t.origin())
    {
        const command_type c = _travel_to(t);
        if (c != CMD_NO_CMD)
            return c;
    }
    const coord_def e = _explore_target();
    if (!e.origin())
        return _travel_to(e);

    return CMD_NO_CMD; // no route off this level: caller escalates to terminate
}

// ----------------------------------------------------------------------------
// Telemetry — structured per-turn snapshots + an authoritative death record.
//
// Goal: understand *why* the autopilot dies, not just how deep it got. The
// per-turn stream (gated by CRAWL_AUTOPILOT_TELEMETRY=<path>, JSONL) records the
// HP trajectory, danger context, the policy that fired, and which escape
// resources were unused. On death, end_game() calls autopilot_record_death(),
// which dumps the engine's authoritative scorefile_entry (killer, kill method,
// final stats, damage breakdown) plus the recent HP window so a post-run
// analyzer can classify each death (burst / attrition / poison / surrounded /
// underleveled / wasted-resources). All logic stays in this TU.
// ----------------------------------------------------------------------------

static FILE *_telem_file()
{
    static FILE *f = nullptr;
    static bool tried = false;
    if (!tried)
    {
        tried = true;
        if (const char *path = getenv("CRAWL_AUTOPILOT_TELEMETRY"))
            f = fopen(path, "a");
    }
    return f;
}

// Minimal JSON string escaping for the few fields that can contain quotes /
// backslashes (monster names, vault names, killer text).
static string _json_str(const string &s)
{
    string out = "\"";
    for (char c : s)
    {
        if (c == '"' || c == '\\')
            out += '\\', out += c;
        else if (c == '\n')
            out += "\\n";
        else if ((unsigned char) c < 0x20)
            continue;
        else
            out += c;
    }
    out += '"';
    return out;
}

// Counts of escape/recovery resources currently in the pack. "id" variants are
// items the player can knowingly use; unidentified counts hint at untapped
// potential the autopilot never gambled on.
struct resource_counts
{
    int heal = 0, cure = 0;       // identified healing potions
    int haste = 0, might = 0, berserk = 0, resist = 0;
    int teleport = 0, blink = 0, fear = 0, fog = 0; // identified escape scrolls
    int unid_pot = 0, unid_scroll = 0;
    int wands = 0;
};

static resource_counts _scan_resources()
{
    resource_counts r;
    for (int i = 0; i < ENDOFPACK; ++i)
    {
        const item_def &it = you.inv[i];
        if (!it.defined())
            continue;
        if (it.base_type == OBJ_POTIONS)
        {
            if (!it.is_identified()) { r.unid_pot += it.quantity; continue; }
            switch (it.sub_type)
            {
            case POT_HEAL_WOUNDS: r.heal    += it.quantity; break;
            case POT_CURING:      r.cure    += it.quantity; break;
            case POT_HASTE:       r.haste   += it.quantity; break;
            case POT_MIGHT:       r.might   += it.quantity; break;
            case POT_BERSERK_RAGE:r.berserk += it.quantity; break;
            case POT_RESISTANCE:  r.resist  += it.quantity; break;
            default: break;
            }
        }
        else if (it.base_type == OBJ_SCROLLS)
        {
            if (!it.is_identified()) { r.unid_scroll += it.quantity; continue; }
            switch (it.sub_type)
            {
            case SCR_TELEPORTATION: r.teleport += it.quantity; break;
            case SCR_BLINKING:      r.blink    += it.quantity; break;
            case SCR_FEAR:          r.fear     += it.quantity; break;
            case SCR_FOG:           r.fog      += it.quantity; break;
            default: break;
            }
        }
        else if (it.base_type == OBJ_WANDS)
            r.wands += 1;
    }
    return r;
}

static string _resource_json()
{
    const resource_counts r = _scan_resources();
    char buf[256];
    snprintf(buf, sizeof buf,
        "{\"heal\":%d,\"cure\":%d,\"haste\":%d,\"might\":%d,\"berserk\":%d,"
        "\"resist\":%d,\"tele\":%d,\"blink\":%d,\"fear\":%d,\"fog\":%d,"
        "\"unid_pot\":%d,\"unid_scr\":%d,\"wands\":%d}",
        r.heal, r.cure, r.haste, r.might, r.berserk, r.resist,
        r.teleport, r.blink, r.fear, r.fog, r.unid_pot, r.unid_scroll, r.wands);
    return buf;
}

// Status flags relevant to combat danger, as a compact lowercase string.
static string _status_flags()
{
    string s;
    if (you.confused())             s += 'c';
    if (you.paralysed())            s += 'p';
    if (you.petrified()
        || you.duration[DUR_PETRIFYING]) s += 'P';
    if (you.berserk())              s += 'b';
    if (you.duration[DUR_SLOW])     s += 's';
    if (you.duration[DUR_HASTE])    s += 'h';
    if (you.duration[DUR_MIGHT])    s += 'm';
    if (you.is_constricted())       s += 'x';
    if (get_player_poisoning() > 0) s += 'o';
    if (you.airborne())             s += 'f';
    return s;
}

// Summarize the hostiles in view: counts, proximity, total/peak threat, and a
// short list of the nearest few as "name@dist#threat". threat is 0..3
// (trivial/easy/tough/nasty).
struct danger_info
{
    int n = 0, adjacent = 0, nearest = 99;
    int max_threat = -1, sum_threat = 0;
    string list;
};

static danger_info _danger_summary()
{
    danger_info d;
    // collect (dist, name, threat) and emit nearest few
    struct ent { int dist; int threat; string name; };
    vector<ent> ents;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || m->is_firewood())
        {
            continue;
        }
        const int dist = grid_distance(you.pos(), m->pos());
        const int thr = (int) mons_threat_level(*m, false);
        d.n++;
        if (dist <= 1) d.adjacent++;
        if (dist < d.nearest) d.nearest = dist;
        if (thr != MTHRT_UNDEF)
        {
            if (thr > d.max_threat) d.max_threat = thr;
            d.sum_threat += thr;
        }
        ents.push_back({dist, thr, m->name(DESC_PLAIN, true)});
    }
    if (d.n == 0)
        d.nearest = 0;
    sort(ents.begin(), ents.end(),
         [](const ent &a, const ent &b) { return a.dist < b.dist; });
    d.list = "[";
    for (size_t i = 0; i < ents.size() && i < 6; ++i)
    {
        if (i) d.list += ',';
        d.list += _json_str(make_stringf("%s@%d#%d",
                    ents[i].name.c_str(), ents[i].dist, ents[i].threat));
    }
    d.list += "]";
    return d;
}

// Ring buffer of recent (turn, hp, hp_max) for burst-vs-attrition detection.
static const int HP_HIST = 24;
static int s_hist_turn[HP_HIST];
static int s_hist_hp[HP_HIST];
static int s_hist_mhp[HP_HIST];
static int s_hist_head = 0;   // next write slot
static int s_hist_count = 0;
static int s_last_telem_turn = -1;
static int s_last_telem_hp = -1;

static void _hist_push(int turn, int hp, int mhp)
{
    s_hist_turn[s_hist_head] = turn;
    s_hist_hp[s_hist_head]   = hp;
    s_hist_mhp[s_hist_head]  = mhp;
    s_hist_head = (s_hist_head + 1) % HP_HIST;
    if (s_hist_count < HP_HIST)
        s_hist_count++;
}

// Recent HP window as a JSON array of [turn,hp,mhp], oldest first.
static string _hp_window_json()
{
    string s = "[";
    for (int i = 0; i < s_hist_count; ++i)
    {
        const int idx = (s_hist_head - s_hist_count + i + 2 * HP_HIST) % HP_HIST;
        if (i) s += ',';
        s += make_stringf("[%d,%d,%d]",
                          s_hist_turn[idx], s_hist_hp[idx], s_hist_mhp[idx]);
    }
    s += "]";
    return s;
}

// Emit one per-turn snapshot. Throttled to one record per game turn, plus an
// extra record on any sharp HP drop within a turn (to catch intra-turn bursts).
static void _telemetry_tick(command_type chosen, const char *policy)
{
    FILE *f = _telem_file();
    if (!f)
        return;

    const int turn = you.num_turns;
    const bool turn_changed = (turn != s_last_telem_turn);
    const bool sharp_drop = (s_last_telem_hp >= 0
                             && you.hp < s_last_telem_hp - you.hp_max / 5);
    if (!turn_changed && !sharp_drop)
        return;

    if (turn_changed)
        _hist_push(turn, you.hp, you.hp_max);
    s_last_telem_turn = turn;
    s_last_telem_hp = you.hp;

    const level_id here = level_id::current();
    const danger_info d = _danger_summary();
    const string status = _status_flags();

    fprintf(f,
        "{\"k\":\"t\",\"turn\":%d,\"place\":%s,\"br\":%d,\"lvl\":%d,\"xl\":%d,"
        "\"runes\":%d,\"god\":%d,\"piety\":%d,"
        "\"hp\":%d,\"mhp\":%d,\"mp\":%d,\"mmp\":%d,"
        "\"ac\":%d,\"ev\":%d,\"sh\":%d,\"str\":%d,\"int\":%d,\"dex\":%d,"
        "\"pois\":%d,\"psurv\":%d,\"st\":%s,"
        "\"nh\":%d,\"adj\":%d,\"near\":%d,\"mthr\":%d,\"sthr\":%d,\"mons\":%s,"
        "\"pol\":%s,\"cmd\":%d,\"res\":%s}\n",
        turn, _json_str(here.describe()).c_str(),
        (int) here.branch, here.depth, you.experience_level,
        runes_in_pack(), (int) you.religion, you.piety(),
        you.hp, you.hp_max, you.magic_points, you.max_magic_points,
        you.armour_class(), you.evasion(), player_shield_class(1, false),
        you.strength(), you.intel(), you.dex(),
        get_player_poisoning(), poison_survival(),
        _json_str(status).c_str(),
        d.n, d.adjacent, d.nearest, d.max_threat, d.sum_threat, d.list.c_str(),
        _json_str(policy ? policy : "?").c_str(), (int) chosen,
        _resource_json().c_str());
    // Flush periodically rather than every line: keeps the file current enough
    // for live inspection without an fsync-heavy hot path. The death record
    // flushes explicitly, so nothing important is lost on a clean exit.
    static int since_flush = 0;
    if (++since_flush >= 16)
    {
        since_flush = 0;
        fflush(f);
    }
}

void autopilot_record_death(const scorefile_entry &se)
{
    FILE *f = _telem_file();
    if (!f)
        return;

    const level_id here = level_id::current();
    const danger_info d = _danger_summary();
    // Public accessors only (the score fields are private and not yet
    // serialized at this point); the rest comes from still-valid live state.
    const int dtype = se.get_death_type();
    const string cause = se.death_description(scorefile_entry::DDV_LOGVERBOSE);

    fprintf(f,
        "{\"k\":\"death\",\"turn\":%d,\"place\":%s,\"br\":%d,\"lvl\":%d,"
        "\"xl\":%d,\"runes\":%d,\"dtype\":%d,\"cause\":%s,"
        "\"hp\":%d,\"mhp\":%d,\"ac\":%d,\"ev\":%d,\"sh\":%d,"
        "\"str\":%d,\"int\":%d,\"dex\":%d,\"pois\":%d,\"psurv\":%d,\"st\":%s,"
        "\"nh\":%d,\"adj\":%d,\"near\":%d,\"mthr\":%d,\"sthr\":%d,\"mons\":%s,"
        "\"res\":%s,\"hpwin\":%s}\n",
        you.num_turns, _json_str(here.describe()).c_str(),
        (int) here.branch, here.depth,
        you.experience_level, runes_in_pack(), dtype, _json_str(cause).c_str(),
        you.hp, you.hp_max, you.armour_class(), you.evasion(),
        player_shield_class(1, false),
        you.strength(), you.intel(), you.dex(),
        get_player_poisoning(), poison_survival(),
        _json_str(_status_flags()).c_str(),
        d.n, d.adjacent, d.nearest, d.max_threat, d.sum_threat, d.list.c_str(),
        _resource_json().c_str(), _hp_window_json().c_str());
    fflush(f);
}

// Give up on a run we can't make progress on, so a trapped character never
// burns the whole budget (or the Zot clock) looping. Records a flushed "trapped"
// telemetry event, then ends the process in headless/test mode; in interactive
// play it just disengages so the human can take over (never quits their game).
static void _autopilot_terminate(const char *why)
{
    if (FILE *f = _telem_file())
    {
        const level_id here = level_id::current();
        // Diagnostic: how much of the level we know and which stairs are known,
        // so a "no-route" trap can be distinguished from a navigation bug.
        int known = 0, down = 0, up = 0, hatch = 0, branch = 0;
        int real_down = 0, real_up = 0, deep_water = 0, lava = 0; // from env.grid
        int runed = 0, sealed = 0, transporter = 0, grate = 0;
        for (rectangle_iterator ri(1); ri; ++ri)
        {
            const dungeon_feature_type rf = env.grid(*ri);
            if (_is_stone_down(rf)) ++real_down;
            if (rf == DNGN_STONE_STAIRS_UP_I || rf == DNGN_STONE_STAIRS_UP_II
                || rf == DNGN_STONE_STAIRS_UP_III) ++real_up;
            if (rf == DNGN_DEEP_WATER) ++deep_water;
            if (rf == DNGN_LAVA) ++lava;
            if (rf == DNGN_RUNED_DOOR || rf == DNGN_RUNED_CLEAR_DOOR) ++runed;
            if (rf == DNGN_SEALED_DOOR || rf == DNGN_SEALED_CLEAR_DOOR
                || rf == DNGN_BADLY_SEALED_DOOR) ++sealed;
            if (rf == DNGN_TRANSPORTER) ++transporter;
            if (rf == DNGN_GRATE) ++grate;
            if (!env.map_knowledge(*ri).known())
                continue;
            ++known;
            const dungeon_feature_type df = env.map_knowledge(*ri).feat();
            if (_is_stone_down(df)) ++down;
            else if (df == DNGN_STONE_STAIRS_UP_I || df == DNGN_STONE_STAIRS_UP_II
                     || df == DNGN_STONE_STAIRS_UP_III) ++up;
            else if (df == DNGN_ESCAPE_HATCH_DOWN || df == DNGN_ESCAPE_HATCH_UP) ++hatch;
            else if (feat_is_branch_entrance(df)) ++branch;
        }
        // Definitive connectivity test: raw BFS from our position over walkable
        // tiles (ignoring the autopilot's travel logic). If it reaches a stair the
        // explore policy missed, that's an autopilot bug; if not, the level is
        // genuinely disconnected for us.
        int bfs_reach = 0, bfs_down = 0, bfs_up = 0;
        {
            set<coord_def> seen_set;
            vector<coord_def> q{you.pos()};
            seen_set.insert(you.pos());
            for (size_t qi = 0; qi < q.size(); ++qi)
            {
                const coord_def c = q[qi];
                ++bfs_reach;
                const dungeon_feature_type cf = env.grid(c);
                if (_is_stone_down(cf)) ++bfs_down;
                if (cf == DNGN_STONE_STAIRS_UP_I || cf == DNGN_STONE_STAIRS_UP_II
                    || cf == DNGN_STONE_STAIRS_UP_III) ++bfs_up;
                for (adjacent_iterator ai(c); ai; ++ai)
                {
                    const coord_def n = *ai;
                    if (!in_bounds(n) || seen_set.count(n))
                        continue;
                    const dungeon_feature_type nf = env.grid(n);
                    if (cell_is_solid(n) || nf == DNGN_DEEP_WATER || nf == DNGN_LAVA)
                        continue;
                    seen_set.insert(n);
                    q.push_back(n);
                }
            }
        }
        fprintf(f, "{\"k\":\"trapped\",\"reason\":%s,\"turn\":%d,\"place\":%s,"
                   "\"xl\":%d,\"hp\":%d,\"mhp\":%d,\"zot_turns\":%d,"
                   "\"known_tiles\":%d,\"down\":%d,\"up\":%d,\"hatch\":%d,\"branch\":%d,"
                   "\"real_down\":%d,\"real_up\":%d,\"deep_water\":%d,\"lava\":%d,"
                   "\"runed\":%d,\"sealed\":%d,\"transporter\":%d,\"grate\":%d,"
                   "\"bfs_reach\":%d,\"bfs_down\":%d,\"bfs_up\":%d}\n",
                _json_str(why).c_str(), you.num_turns,
                _json_str(here.describe()).c_str(), you.experience_level,
                you.hp, you.hp_max, turns_until_zot(),
                known, down, up, hatch, branch,
                real_down, real_up, deep_water, lava,
                runed, sealed, transporter, grate,
                bfs_reach, bfs_down, bfs_up);
        fflush(f);
    }
    if (in_headless_mode())
        game_ended(game_exit::leave, make_stringf("autopilot stuck: %s", why));
    s_active = false;
    if (crawl_state.io_inited)
        mprf(MSGCH_PLAIN, "Autopilot stuck (%s); disengaging.", why);
}

// ----------------------------------------------------------------------------
// Dispatcher
// ----------------------------------------------------------------------------

static command_type _decide();

command_type autopilot_next_command()
{
    const double t0 = _cpu();
    ++s_decide_calls;
    const command_type r = _decide();
    s_decide_cpu += _cpu() - t0;
    return r;
}

static command_type _decide()
{
    // Never block on a --more-- prompt while driving unattended. This engine
    // flag gates every more prompt (see message.cc more_enabled()); set it each
    // turn so per-turn restores can't re-enable blocking.
    crawl_state.show_more_prompt = false;

    // Configure pacing once: the engine's own travel/explore step delay tracks
    // our action delay so movement stays watchable (0 = maximum speed).
    static bool configured = false;
    if (!configured)
    {
        configured = true;
        Options.travel_delay = _delay_ms();
        Options.explore_delay = _delay_ms();
        Options.rest_delay = _delay_ms();
        // Pick up gear and rewards so the autopilot can use upgrades and grab
        // the rune (default autopickup ignores armour and weapons).
        Options.autopickups.set(OBJ_ARMOUR);
        Options.autopickups.set(OBJ_WEAPONS);
        Options.autopickups.set(OBJ_JEWELLERY);
        Options.autopickups.set(OBJ_RUNES);
        // Unattended play must never block on a "Really quaff/read this
        // dangerous item?" confirmation; the consumable policies decide.
        Options.bad_item_prompt = false;
        // Suppress the engine's confirmation prompts (attack/move/etc.) that
        // honour this flag, complementing the yesno auto-answer for unattended
        // play. (yesno() handles the rest, including prompts that ignore this.)
        crawl_state.disables.set(DIS_CONFIRMATIONS);
        // Speed/test mode: disable console rendering entirely. Normal watchable
        // play leaves this unset so rendering works as usual.
        if (getenv("CRAWL_AUTOPILOT_FAST") && !in_headless_mode())
            enter_headless_mode();
    }

    _log_progress();

    const level_id here = level_id::current();

    // Goal reached: a rune is in the pack. Hand control back to the player.
    if (runes_in_pack() > 0)
    {
        if (crawl_state.io_inited)
            mprf(MSGCH_PLAIN, "Autopilot secured a rune. Disengaging.");
        s_active = false;
        return CMD_NEXT_CMD;
    }

    // --- progress watchdog -------------------------------------------------
    // We are "stuck" only when BOTH signals agree: confined to a small area
    // (we keep bouncing around the same few tiles) AND no experience gained
    // (no kills) for a long time. Either alone is normal -- a stand-and-fight
    // stays put but earns XP; exploration earns no XP but ranges widely -- so
    // requiring both avoids cutting legitimate play short.
    static level_id wd_level;
    static coord_def wd_anchor;
    static int wd_anchor_turn = 0;
    static int wd_entry_turn = 0;
    static unsigned int wd_xp = 0;
    static int wd_xp_turn = 0;
    static int wd_seen_turn = -1;
    static int wd_spin = 0;      // consecutive decisions with no turn elapsed
    if (here != wd_level)
    {
        wd_level = here;            wd_entry_turn = you.num_turns;
        wd_anchor = you.pos();      wd_anchor_turn = you.num_turns;
        wd_xp = you.experience;     wd_xp_turn = you.num_turns;
    }
    if (grid_distance(you.pos(), wd_anchor) > 4)
    {
        wd_anchor = you.pos();      wd_anchor_turn = you.num_turns;
    }
    if (you.experience != wd_xp)
    {
        wd_xp = you.experience;     wd_xp_turn = you.num_turns;
    }
    // Busy-loop detection: a command the engine silently refuses (e.g. an
    // illegal diagonal squeeze toward a stair, or an attack that can't land)
    // returns control without advancing num_turns. We'd then re-decide the same
    // thing forever with the turn counter frozen -- which the turn-delta signals
    // below can never see -- so count decisions that elapse no game turn.
    if (you.num_turns != wd_seen_turn) { wd_seen_turn = you.num_turns; wd_spin = 0; }
    else                                 ++wd_spin;
    const int S = cfg().stuck_turns;
    // Confined to a few tiles AND earning no XP for a while (chasing an
    // unreachable/erratic monster, stranded behind impassable terrain), or
    // spinning on a refused command.
    const bool stuck = ((you.num_turns - wd_anchor_turn) > S
                        && (you.num_turns - wd_xp_turn)  > S)
                    || wd_spin > 120;
    // Definitive "give up" backstops: the Zot clock is closing in
    // (engine-authoritative), an absurd time on one level, or a wedged busy-loop
    // that even a reroute couldn't break.
    const bool doomed = bezotted() || (you.num_turns - wd_entry_turn) > 8 * S
                     || wd_spin > 400;

    command_type result;
    command_type c;
    const char *pol;
    if ((c = _policy_survival()) != CMD_NO_CMD)
        result = c, pol = "survival";
    else if (stuck || doomed)
    {
        // Try to reroute off this level; if there is genuinely no way out, or a
        // backstop has fired, terminate so the run never loops forever.
        c = _unstick();
        if (c != CMD_NO_CMD && !doomed)
            result = c, pol = "unstick";
        else
        {
            _autopilot_terminate(doomed ? (bezotted() ? "bezotted" : "level-cap")
                                        : "no-route");
            result = (c != CMD_NO_CMD) ? c : CMD_SAFE_WAIT;
            pol = "unstick";
        }
    }
    else if ((c = _policy_retreat()) != CMD_NO_CMD)
        result = c, pol = "retreat";
    else if ((c = _policy_position()) != CMD_NO_CMD)
        result = c, pol = "position";
    else if ((c = _policy_buff()) != CMD_NO_CMD)
        result = c, pol = "buff";
    else if ((c = _policy_stairdance()) != CMD_NO_CMD)
        result = c, pol = "stairdance";
    else if ((c = _policy_combat()) != CMD_NO_CMD)
        result = c, pol = "combat";
    else if ((c = _policy_gear()) != CMD_NO_CMD)
        result = c, pol = "gear";
    else if ((c = _policy_shop()) != CMD_NO_CMD)
        result = c, pol = "shop";
    else if ((c = _policy_god()) != CMD_NO_CMD)
        result = c, pol = "god";
    else if ((c = _policy_rest()) != CMD_NO_CMD)
        result = c, pol = "rest";
    else if ((c = _policy_seek_lair()) != CMD_NO_CMD)
        result = c, pol = "seek_lair";
    else if ((c = _policy_explore()) != CMD_NO_CMD)
        result = c, pol = "explore";
    else if ((c = _policy_descend()) != CMD_NO_CMD)
        result = c, pol = "descend";
    else
        result = CMD_SAFE_WAIT, pol = "wait";

    _telemetry_tick(result, pol);

    // Debug trace: log each change of decision (gated by env var).
    if (const char *dbg = getenv("CRAWL_AUTOPILOT_LOG"))
    {
        static command_type last_logged = CMD_NO_CMD;
        static int last_logged_turn = -1;
        if (result != last_logged || you.num_turns - last_logged_turn > 300)
        {
            last_logged = result;
            last_logged_turn = you.num_turns;
            if (FILE *f = fopen(dbg, "a"))
            {
                fprintf(f, "  t=%d %s hp=%d/%d cmd=%d\n",
                        you.num_turns, here.describe().c_str(),
                        you.hp, you.hp_max, (int) result);
                fclose(f);
            }
        }
    }

    return result;
}
