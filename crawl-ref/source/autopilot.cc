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

#include <cstdio>
#include <cstdlib>
#include <ctime>

#include "act-iter.h"
#include "cio.h"
#include "coord.h"
#include "coordit.h"
#include "env.h"
#include "equipment-slot.h"
#include "item-prop.h"
#include "item-use.h"
#include "items.h"
#include "level-id.h"
#include "player-equip.h"
#include "message.h"
#include "monster.h"
#include "options.h"
#include "player.h"
#include "potion-type.h"
#include "state.h"
#include "terrain.h"
#include "travel.h"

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

// One step toward target along the travel pathfinder, or CMD_NO_CMD if there
// is no reachable next step. Moving into a hostile resolves as an attack.
static command_type _step_toward(const coord_def &target)
{
    if (grid_distance(you.pos(), target) <= 1)
    {
        const coord_def d = target - you.pos();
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
    start_travel(target);
    if (you.running)
        return CMD_NEXT_CMD;
    return step;
}

// ----------------------------------------------------------------------------
// Policies
// ----------------------------------------------------------------------------

static command_type _policy_survival()
{
    if (you.hp * 100 >= you.hp_max * 40)
        return CMD_NO_CMD;

    for (int i = 0; i < ENDOFPACK; ++i)
    {
        item_def &it = you.inv[i];
        if (!it.defined() || it.base_type != OBJ_POTIONS || !it.is_identified())
            continue;
        if (it.sub_type == POT_HEAL_WOUNDS || it.sub_type == POT_CURING)
        {
            if (drink(&it))
                return CMD_NEXT_CMD;
        }
    }
    return CMD_NO_CMD;
}

// When critically wounded with a reachable threat, escape down (or up) the
// stairs rather than trade blows to the death. Taking the stairs resets the
// encounter; the rest policy then heals us on the next level.
static command_type _policy_retreat()
{
    if (you.hp * 100 >= you.hp_max * 30)
        return CMD_NO_CMD;
    monster *m = _nearest_hostile();
    if (!m || _step_toward(m->pos()) == CMD_NO_CMD)
        return CMD_NO_CMD; // no reachable threat; let rest/heal handle it

    const dungeon_feature_type f = env.grid(you.pos());
    if (_is_down_stair(f))
        return CMD_GO_DOWNSTAIRS;
    if (_is_up_stair(f))
        return CMD_GO_UPSTAIRS;

    // Flee toward the nearest stairs (prefer down: escape and make progress).
    coord_def s = _nearest_feat(_is_down_stair);
    if (s.origin())
        s = _nearest_feat(_is_up_stair);
    if (!s.origin())
        return _step_toward(s);
    return CMD_NO_CMD; // nowhere to flee; stand and fight
}

static command_type _policy_combat()
{
    monster *m = _nearest_hostile();
    if (!m)
        return CMD_NO_CMD;

    // Unreachable hostile (across lava, behind a wall): _step_toward returns
    // CMD_NO_CMD; ignore it so it cannot block exploration or descent.
    return _step_toward(m->pos());
}

// Recover HP between fights and before descending. Only rests when no hostile
// is in view (the engine would refuse/interrupt otherwise), so this runs after
// the combat policy has already declined.
static command_type _policy_rest()
{
    if (you.hp >= you.hp_max)
        return CMD_NO_CMD;
    if (_nearest_hostile())
        return CMD_NO_CMD;
    return CMD_REST;
}

// Equip armour upgrades from the pack when safe: fill empty light aux slots.
// Minotaurs can't wear helmets (can_equip_item handles that).
static command_type _policy_gear()
{
    if (_nearest_hostile())
        return CMD_NO_CMD;

    for (int i = 0; i < ENDOFPACK; ++i)
    {
        item_def &it = you.inv[i];
        if (!it.defined() || it.base_type != OBJ_ARMOUR || item_is_equipped(it))
            continue;
        if (!can_equip_item(it))
            continue;
        const equipment_slot slot = get_armour_slot(it);
        // Light aux slots only: pure AC with negligible encumbrance. Avoid body
        // armour swaps (encumbrance/skill penalties can be a net loss).
        if (slot != SLOT_CLOAK && slot != SLOT_GLOVES && slot != SLOT_BOOTS
            && slot != SLOT_OFFHAND)
        {
            continue;
        }
        // Only fill an empty slot (no risky swaps of already-worn aux gear).
        if (you.equipment.get_first_slot_item(slot))
            continue;
        if (try_equip_item(it))
            return CMD_NEXT_CMD;
    }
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

static command_type _policy_descend()
{
    const dungeon_feature_type here = env.grid(you.pos());
    if (here == DNGN_ENTER_LAIR || _is_down_stair(here))
        return CMD_GO_DOWNSTAIRS;

    // Prefer the Lair branch entrance if we have already seen it.
    coord_def t = _nearest_feat([](dungeon_feature_type f)
                                { return f == DNGN_ENTER_LAIR; });
    if (!t.origin())
        return _travel_to(t);

    // Otherwise keep going deeper in the Dungeon.
    t = _nearest_feat(_is_down_stair);
    if (!t.origin())
        return _travel_to(t);

    return CMD_NO_CMD;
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
        // Pick up gear so the autopilot can equip upgrades (default autopickup
        // ignores armour and weapons).
        Options.autopickups.set(OBJ_ARMOUR);
        // Speed/test mode: disable console rendering entirely. Normal watchable
        // play leaves this unset so rendering works as usual.
        if (getenv("CRAWL_AUTOPILOT_FAST") && !in_headless_mode())
            enter_headless_mode();
    }

    _log_progress();

    const level_id here = level_id::current();

    // Goal reached: hand control back to the player.
    if (here.branch == BRANCH_LAIR)
    {
        if (crawl_state.io_inited)
            mprf(MSGCH_PLAIN, "Autopilot reached the Lair. Disengaging.");
        s_active = false;
        return CMD_NEXT_CMD;
    }

    command_type result;
    command_type c;
    if ((c = _policy_survival()) != CMD_NO_CMD)
        result = c;
    else if ((c = _policy_retreat()) != CMD_NO_CMD)
        result = c;
    else if ((c = _policy_combat()) != CMD_NO_CMD)
        result = c;
    else if ((c = _policy_gear()) != CMD_NO_CMD)
        result = c;
    else if ((c = _policy_rest()) != CMD_NO_CMD)
        result = c;
    else if ((c = _policy_explore()) != CMD_NO_CMD)
        result = c;
    else if ((c = _policy_descend()) != CMD_NO_CMD)
        result = c;
    else
        result = CMD_SAFE_WAIT;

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
