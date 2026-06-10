/**
 * @file
 * @brief Native C auto-player implementation. See autopilot.h.
 *
 * Architecture: autopilot_next_command() runs a fixed PRIORITY of policies and
 * returns the first action a policy proposes. General policies (survival, retreat,
 * combat, position, buff, gear, shop, god, rest, explore, descend) rule the overall
 * run; on top of them sits a growing STRATEGY LAYER of specific, composable
 * per-situation MATCHERS/modes (e.g. _mode_peel_herd, _mode_reach_choke,
 * _blinker_swarm handling, _safe_to_ascend, the unseen-frontier explore push). The
 * authoritative dispatch order lives in _decide(); see CLAUDE.md for the full
 * priority list and the per-situation knowledge base.
 *
 * Each policy returns a command_type, or CMD_NO_CMD to "pass" to the next policy.
 * A policy that performs a direct action itself returns CMD_NEXT_CMD.
 *
 * The goal is to take a promising seed to its FIRST RUNE (the bottom of a Lair
 * sub-branch). The module keeps no knowledge of game internals beyond reading
 * published state (you.*, env.*) and issuing ordinary commands / player APIs.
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
#include "artefact.h"     // is_artefact (armour-benefit projection)
#include "branch.h"
#include "cio.h"
#include "coord.h"
#include "god-type.h"
#include "cloud.h"
#include "coordit.h"
#include "describe.h"     // damage_rating (skill-benefit projection: real engine damage)
#include "disable-type.h"
#include "nearby-danger.h"
#include "end.h"
#include "files.h"
#include "env.h"
#include "equipment-slot.h"
#include "fight.h"
#include "hiscores.h"
#include "item-prop.h"
#include "item-prop-enum.h"
#include "item-use.h"
#include "items.h"
#include "invent.h"      // equip_slot_name (armour-benefit projection table)
#include "level-id.h"
#include "los-type.h"     // LOS_NO_TRANS (break-LOS positioning)
#include "losglobal.h"    // cell_see_cell (break-LOS positioning)
#include "macro.h"        // command_to_name (debug-harness dump)
#include "mon-pick.h"     // spawn_weights_at (FEATURE-5 branch spawn table)
#include "mon-util.h"
#include "package.h"      // you.save->get_filename (snapshot copy)
#include "spell-type.h"
#include "player-equip.h"
#include "message.h"
#include "monster.h"
#include "options.h"
#include "pattern.h"      // text_pattern (whole-dungeon "everything seen" stash query)
#include "player.h"
#include "potion-type.h"
#include "religion.h"
#include "shopping.h"
#include "shop-type.h"
#include "shout.h"        // yell (shout-on-arrival to pull near-stair packs)
#include "stash.h"        // StashTrack.get_matching_stashes (whole-dungeon known items)
#include "skills.h"
#include "skill-type.h"
#include "state.h"
#include "stringutil.h"
#include "terrain.h"
#include "travel.h"
#include "zot.h"

// ----------------------------------------------------------------------------
// Module state
// ----------------------------------------------------------------------------

static bool s_active = false;

// FEATURE-3: re-anchor the fall-through detector on the next decision (skip one fall
// check) after a (re)engage. While the copilot is paused the human plays and may legit-
// imately change levels by hand; on resume the first decision would otherwise see a
// level change it did not initiate and false-fire the AP_HANDOFF_FELL trigger. Set true
// whenever the copilot is (re)engaged; cleared after the detector records its baseline.
static bool s_fell_reanchor = true;

// QA-2: true when the run was launched UNATTENDED via the -autopilot CLI flag (vs an
// interactive human session that engages with Ctrl-A). Only the CLI path calls
// autopilot_set_active(); Ctrl-A goes through autopilot_toggle(). Used to bound the
// post-handoff idle spin (a headless run has no human to press Ctrl-A to resume).
static bool s_unattended = false;
// QA-2: consecutive main-loop iterations spent idle after a handoff with the copilot
// disengaged (incremented by autopilot_idle_after_handoff). A headless run never resumes,
// so once this passes a cap we terminate cleanly instead of spinning forever on EOF.
static int  s_idle_after_handoff = 0;

// B1 NEW-GAME LIFECYCLE: a per-game generation counter, bumped by autopilot_new_game().
// File-scope state is reset directly in that function; the handful of function-static
// gates/caches that cannot be reached from outside their function (the once-per-process
// _restore gate, the watchdog/standoff anchors, the turn-cap/checkpoint anchors, and the
// spawn-population / recompute / skill-focus caches) each compare a local cached gen to
// this and re-initialise when it changes. A second game in the same process thus starts
// with NO leaked nav-memory / watchdog anchors / stale-depth projection.
static unsigned int s_game_gen = 0;

// DEBUG HARNESS: the human-readable reason the policy that fires this turn chose
// what it did. Reset at the top of every _decide(); a policy sets it at its
// decision point via _ap_why("..."). Captured into the decision record for
// autopilot_dump_state(). Uninstrumented policies leave it empty -> the dump
// falls back to the policy name + a recomputed state survey. Cheap; always on.
static string g_ap_why;
static inline void _ap_why(const string &s) { g_ap_why = s; }

// Run-log emit (defined near the telemetry section). Forward-declared so the gear/skill
// act sites earlier in the file can call it. No-op unless CRAWL_AP_RUNLOG is set.
static FILE *_runlog_file();
static void _runlog(const char *sys, const char *fmt, ...);

// DEBUG HARNESS: the most recent decision _decide() reached, captured for
// autopilot_dump_state() (which a key in main.cc writes to a file the human
// watches in another pane). Populated at the end of _decide().
struct ap_decision_record
{
    bool         valid = false;
    int          turn = 0;
    string       place;
    int          xl = 0, hp = 0, hp_max = 0;
    command_type command = CMD_NO_CMD;
    string       pol;          // policy that fired
    string       why;          // g_ap_why at decision time (may be empty)
};
static ap_decision_record g_ap_last;

// --- profiling counters (gated by CRAWL_AUTOPILOT_LOG) ---
static double s_decide_cpu = 0;  // CPU seconds inside autopilot_next_command
static double s_path_cpu = 0;    // CPU seconds inside travel_pathfind helpers
static long s_decide_calls = 0;
static long s_path_calls = 0;
static inline double _cpu() { return (double) clock() / CLOCKS_PER_SEC; }

// FEATURE-2: defined far below (needs autopilot_dump_state + the pending-handoff globals).
// Disengages on a manual stop (Ctrl-A toggle-off / ESC) and writes state.json with
// trigger="manual_stop" -- NOT a danger handoff (no history push, no suicide).
static void _ap_manual_stop(const char *how);

bool autopilot_active() { return s_active; }
bool autopilot_unattended() { return s_unattended; }

void autopilot_set_active(bool on)
{
    s_active = on;
    // QA-2: the -autopilot CLI flag is the ONLY caller of this (initfile.cc); an
    // interactive human engages via Ctrl-A -> autopilot_toggle(). So a set_active(true)
    // marks the run as unattended -- there is no human to resume after a handoff.
    if (on)
    {
        s_unattended = true;
        s_fell_reanchor = true;      // FEATURE-3: re-anchor the fall detector on engage
    }
}

void autopilot_toggle()
{
    // FEATURE-2: a true toggle. While the copilot is driving, Ctrl-A again STOPS it
    // (manual stop -> dashboard state.json trigger="manual_stop"); otherwise it engages.
    if (s_active)
    {
        _ap_manual_stop("Ctrl-A");
        return;
    }
    s_active = true;
    s_fell_reanchor = true;          // FEATURE-3: don't fall-flag a level change the human made while paused
    if (crawl_state.io_inited)
        mprf(MSGCH_PLAIN, "Autopilot engaged.");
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

// The per-decision pacing delay (ms), lazily seeded from CRAWL_AUTOPILOT_DELAY. Configurable
// ONLY at the harness level (./ap --delay) and via CRAWL_AUTOPILOT_DELAY env -- there is no
// in-game adjust key. Kept as a mutable global (vs a const) so it can be seeded once and is
// surfaced in state.json raw.config.delay_ms. -1 = not yet initialized. autopilot_pace() /
// the engine travel delay re-read it every decision.
static int s_delay_ms = -1;

static int _delay_ms()
{
    if (s_delay_ms < 0)
    {
        const char *v = getenv("CRAWL_AUTOPILOT_DELAY");
        s_delay_ms = v ? atoi(v) : 50;
        if (s_delay_ms < 0)
            s_delay_ms = 0;
    }
    return s_delay_ms;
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
    int  dive_xl;       // XL at which we dive a sub-branch even before the Lair is
                        // fully cleared (else we clear the whole Lair first)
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
        // Dive a rune sub-branch once we are this strong, OR once the whole Lair is
        // cleared (no deeper stone stairs). The morgue of a winning MiFi first-runed
        // at XL16 after clearing the full Lair -- BUT this bot cannot yet survive
        // clearing the Lair at XL10 (forked into wolf/hydra packs it dies to), so
        // deferring just relocates the death EARLIER (Lair:2) and SHALLOWER than
        // diving straight to Swamp:1. Default therefore dives immediately (=branch_xl,
        // baseline behaviour, reaches the deeper rune branch); raise AP_DIVE_XL to
        // re-enable deferral once the bot can clear the Lair. The cross-level return
        // machinery (s_subbranch) stays active regardless.
        c.dive_xl        = envi("AP_DIVE_XL", c.branch_xl);
        // Default Trog: empirically the bot reaches deeper with Trog than Okawaru
        // (free on-demand Berserk >> Heroism for a low-XL fighter). Seeds 2 & 30
        // have Okawaru altars and REGRESS under prefer-Okawaru (seed30 Lair:1->D:7,
        // seed2 D:9->D:8). Keep the knob (AP_PREFER_OKAWARU=1) + the first-seen /
        // no-switch rule; flip the default once Okawaru ability use is improved.
        c.prefer_okawaru = envi("AP_PREFER_OKAWARU", 0) != 0;
        // Detour to the Temple as soon as it is found: these seeds rarely have an
        // early overflow altar, so the Temple is the only god source and joining
        // ASAP banks the most kill-piety (gating it deeper measurably regressed).
        c.temple_depth   = envi("AP_TEMPLE_DEPTH", 1);
    }
    return c;
}

bool autopilot_poll_input()
{
    // Drain buffered keys while the copilot is driving (the top-level command prompt AND,
    // via travel(), an in-flight explore/travel/rest run -- so a deliberate stop halts a
    // multi-turn run too; menu/targeting ESC is never seen here). FEATURE-2:
    //   - Ctrl-A or ESC -> manual stop: disengage cleanly, hand the keyboard back, and
    //     write state.json (trigger="manual_stop"). Not a danger; no suicide.
    //   - any other key is ignored so a stray press doesn't stall/abort the bot.
    // (The delay is configured ONLY via ./ap --delay / CRAWL_AUTOPILOT_DELAY -- no in-game
    //  adjust key, by user request.)
    while (kbhit())
    {
        const keycode_type k = getch_ck();
        if (k == CONTROL('A'))
        {
            _ap_manual_stop("Ctrl-A");
            return true;
        }
        if (k == ESCAPE)
        {
            _ap_manual_stop("ESC");
            return true;
        }
    }
    return false;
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

// "Up" for peeling/escaping: a normal up-stair OR a branch EXIT. A branch's top
// level has no DNGN_STONE_STAIRS_UP -- the only way up is the exit (e.g. you arrive
// on Lair:1 on DNGN_EXIT_LAIR), so _is_up_stair alone finds nothing to peel on
// there. CMD_GO_UPSTAIRS ('<') works on a branch exit too.
static bool _is_up_or_exit(dungeon_feature_type f)
{
    return _is_up_stair(f) || feat_is_branch_exit(f);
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

// Like _nearest_feat but only returns a feature we can actually PATH to (one engine flood;
// reachable iff its travel-distance cell is positive, our own square reads 0). A policy that
// steps toward a known-but-walled-off feature (a down-stair across a deep-water band on a
// fragmented Lair level) issues a move the engine refuses, the turn never advances, and the
// spin watchdog suicides -- peel_herd did exactly this on Lair:3. Picking only a reachable
// target makes the step legal, or yields cleanly when none is reachable. Mirrors the
// reachability filter _nearest_down_avoiding already uses for descent.
template <typename Pred>
static coord_def _nearest_reachable_feat(Pred pred)
{
    fill_travel_point_distance(you.pos());
    coord_def best;
    int best_dist = INT_MAX;
    for (rectangle_iterator ri(1); ri; ++ri)
    {
        const coord_def p = *ri;
        if (!env.map_knowledge(p).known() || !pred(env.map_knowledge(p).feat()))
            continue;
        if (!(p == you.pos() || travel_point_distance[p.x][p.y] > 0))
            continue;                          // known but not pathable -> skip
        const int d = grid_distance(you.pos(), p);
        if (d < best_dist) { best_dist = d; best = p; }
    }
    return best;
}

// HARMLESS monsters that are never a combat TARGET or a THREAT: engine "firewood"
// (plants/fungi/stationary) plus BUTTERFLIES. Jeremiah passively streams 2 hostile
// butterflies/turn -- 1 HP, no attack, M_NO_THREAT, but NOT engine-firewood (they
// fly), so the bare is_firewood() filter counts them and the bot stalls on the
// harmless screen and wanders/dies. Mirrors qw is_harmless (is_firewood OR
// name=="butterfly"). Every hostile scan filters on !_ap_harmless(m) so butterflies
// never pollute target / threat / pack / centroid math, and _combat_step rams
// THROUGH them (the 1-HP move resolves as a kill) to reach the monster behind them.
static bool _ap_harmless(const monster *mon)
{
    return !mon || mon->is_firewood() || mon->type == MONS_BUTTERFLY;
}

// A hostile UNIQUE within r tiles (harmless excluded). Lets the buff policy quaff
// Might before engaging a unique (e.g. Jeremiah) even when its summon screen keeps
// our adjacency/pack counts low.
static bool _hostile_unique_near(int r)
{
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || _ap_harmless(m))
        {
            continue;
        }
        if (mons_is_unique(m->type) && grid_distance(you.pos(), m->pos()) <= r)
            return true;
    }
    return false;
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
        if (_ap_harmless(m))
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
    if (m->has_spells() || m->is_actual_spellcaster() || m->is_priest()
        || m->is_archer())
    {
        return true;
    }
    // A monster WIELDING a launcher, or carrying throwables it can hurl, hits us during
    // the whole approach -- treat it as ranged too (mirrors mon-info _has_launcher/_has_
    // missile). is_archer() only covers the 16 M_ARCHER types; this catches the common
    // sling-goblin / dart-kobold / boomerang-orc that otherwise read as pure-melee.
    if (m->launcher())
        return true;
    if (const item_def *miss = m->missiles())
        return is_throwable(nullptr, *miss);
    return false;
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
    double threat_sum = 0.0;   // sum of per-monster tier scalars (continuous danger)
};

// Continuous per-monster danger scalar from the engine threat TIER (which already
// accounts for the player's XL/HP): TRIVIAL 0, EASY 1, TOUGH 5, NASTY 10 -- so one
// NASTY (or two+ TOUGH) reaches the "high" buff threshold (10), mirroring qw's scale.
static double _threat_scalar(const monster *m)
{
    switch ((int) mons_threat_level(*m, false))
    {
    case MTHRT_EASY:  return 1.0;
    case MTHRT_TOUGH: return 5.0;
    case MTHRT_NASTY: return 10.0;
    default:          return 0.0;   // TRIVIAL / UNDEF
    }
}

static threat_survey _survey()
{
    threat_survey s;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || _ap_harmless(m))
        {
            continue;
        }
        const int d = grid_distance(you.pos(), m->pos());
        if (d <= 1) s.adjacent++;
        if (d <= 2) s.within2++;
        const int thr = (int) mons_threat_level(*m, false);
        if (thr != MTHRT_UNDEF && thr > s.max_threat) s.max_threat = thr;
        if (_ranged_threat(m)) s.ranged = true;
        // Only count a foe that can actually engage us toward the buff-gate threat sum:
        // ranged (hits from afar) or within the <=3 engagement window. A far foe across an
        // open room / a gap inflated the sum and triggered wasted Might/Haste (the exact
        // waste issue 1 targets). (Cheap distance bound -- no per-monster pathfind here.)
        if (_ranged_threat(m) || d <= 3)
            s.threat_sum += _threat_scalar(m);
    }
    return s;
}

// A threat worth escaping rather than trading blows with: a pack at our flanks,
// or anything that can burst us from range.
static bool _serious_threat(const threat_survey &s)
{
    return s.adjacent >= 2 || s.ranged || s.max_threat >= MTHRT_NASTY;
}

// ----------------------------------------------------------------------------
// Damage model (read-only HP-race estimation from published state)
//
// Estimates our damage-per-round (DPR) to kill a target/pack vs the incoming DPR
// that would kill us, so a strategy mode can decide "win this fight" vs "this is
// an overmatch -- flee/peel/break-LOS". All values are EXPECTED (deterministic
// means). The model MUST be strictly RNG-free: it runs every decision, so any
// random2() it consumes would perturb the deterministic per-seed trajectory (it
// did -- damage_rating/attack_delay are fine, but mons_attack_spec rolls for
// AT_RANDOM and monster_info/to_hit_pct also diverged the run). So everything
// here is hand-rolled from pure field reads + IMMUTABLE tables, verified by
// requiring an identical run with the model on vs off (CRAWL_AP_NOMODEL).
// Smiting/pain/agony IGNORE our AC and EV, which is why a high-AC fighter still
// dies to orc priests; the model tracks that "unavoidable" portion separately.
// ----------------------------------------------------------------------------

// Expected damage getting through AC for one raw-size-R hit vs armour A. AC is
// rolled random2(1+A) and clamped at 0 per hit, so the mean is NOT R-A/2: small
// hits are partly absorbed but never amplified. E[max(0,R-U)], U~uniform{0..A}.
static double _post_ac(double raw, int ac)
{
    if (raw <= 0.0) return 0.0;
    if (ac  <= 0)   return raw;
    if (raw <= ac)  return raw * (raw + 1) / (2.0 * (ac + 1));
    return raw - ac / 2.0;
}

// Our expected melee damage per swing (pre-AC), hand-rolled deterministic mean
// (NOT damage_rating). Folds in Str, weapon & Fighting skill, weapon enchant, and
// the flat +5.5 mean melee bonus from Berserk/Might.
static double _our_swing_damage()
{
    const item_def *w = you.weapon();
    const skill_type sk = w ? item_attack_skill(*w) : SK_UNARMED_COMBAT;
    const double base = w ? property(*w, PWPN_DAMAGE) : 3.0;
    const double plus = (w && w->base_type == OBJ_WEAPONS) ? w->plus : 0.0;
    const double str_mult = max(1.0, (75.0 + 2.5 * you.strength()) / 100.0);
    const double wsk_mult = (2500.0 + you.skill(sk, 1) * 50.0) / 2500.0;
    const double fsk_mult = (3000.0 + you.skill(SK_FIGHTING, 1) * 50.0) / 3000.0;
    const double buff = (you.berserk() || you.duration[DUR_MIGHT]) ? 5.5 : 0.0;
    return base * str_mult * wsk_mult * fsk_mult + plus + buff;
}

// Our melee swings per standard (10-aut) round, from weapon base speed and skill
// (hand-rolled; avoids you.attack_delay()). Berserk/Haste give ~1.5x action speed.
static double _our_swings_per_round()
{
    const item_def *w = you.weapon();
    const double base_speed = w ? property(*w, PWPN_SPEED) : 10.0;
    const double min_delay  = base_speed / 2.0;
    const skill_type sk = w ? item_attack_skill(*w) : SK_UNARMED_COMBAT;
    double delay = max(min_delay, base_speed - you.skill(sk, 1) / 2.0);
    double spr = delay > 0 ? 10.0 / delay : 1.0;
    if (you.berserk() || you.duration[DUR_HASTE])
        spr *= 1.5;
    return spr;
}

// Our melee to-hit POOL (the engine's player branch of calc_pre_roll_to_hit,
// attack.cc): a verified copy, monster-independent. The engine then rolls
// random2(pool) and lands if the roll >= target EV. Reads you.skill(...), so it
// responds to a skill override (used by the skill-benefit projection's `acc`).
static int _our_to_hit_pool()
{
    const item_def *w = you.weapon();
    const skill_type sk = w ? item_attack_skill(*w) : SK_UNARMED_COMBAT;
    int to_land = 15 + you.dex() / 2
                  + you.skill(SK_FIGHTING, 1) + you.skill(sk, 1);
    if (w && w->base_type == OBJ_WEAPONS)
        to_land += w->plus + property(*w, PWPN_HIT);
    else if (!w)
        to_land += 6; // UC accuracy compensation
    if (you.duration[DUR_VERTIGO])
        to_land -= 5;
    return to_land;
}

// Probability (0..1) a to-hit POOL lands vs a target EV (fight.cc _to_hit_hit_chance
// mean, with the 2.5% auto hit/miss floor). Pure; no RNG.
static double _hit_chance_pool_vs_ev(int to_land, int ev)
{
    if (to_land <= 0)
        return 0.0125;
    if (ev <= 0)
        return 0.9875;
    const double raw = min(1.0, max(0.0, (to_land - ev) / (double) to_land));
    return raw * 0.9875 + (1.0 - raw) * 0.0125;
}

// Probability (0..1) our melee lands on m. Pure analytic replica of the engine's
// to-hit-vs-EV model (attack.cc calc_pre_roll_to_hit + fight.cc _to_hit_hit_chance)
// from m->evasion() -- no monster_info/melee_attack construction (those touch RNG).
static double _our_hit_chance(monster *m)
{
    return _hit_chance_pool_vs_ev(_our_to_hit_pool(), m->evasion());
}

// Our expected DPR against a pack: primary at full damage plus war-axe cleave
// (70%) on every other adjacent hostile, each mitigated by its own AC.
static double _our_pack_dpr(monster *primary)
{
    if (!primary)
        return 0.0;
    const double swing = _our_swing_damage();
    const double spr   = _our_swings_per_round();
    const bool   axe   = you.weapon()
                         && item_attack_skill(*you.weapon()) == SK_AXES;
    double per_swing = _post_ac(swing, primary->armour_class())
                       * _our_hit_chance(primary);
    if (axe)
    {
        for (monster_near_iterator mi(&you); mi; ++mi)
        {
            monster *m = *mi;
            if (!m || m == primary || !m->visible_to(&you)
                || m->attitude != ATT_HOSTILE || _ap_harmless(m)
                || grid_distance(you.pos(), m->pos()) > 1)
            {
                continue;
            }
            per_swing += 0.7 * _post_ac(swing, m->armour_class())
                              * _our_hit_chance(m);
        }
    }
    return spr * per_swing;
}

// Expected incoming MELEE DPR from one monster (post-AC, hit-chance, speed). 0 if
// it cannot reach us this round or cannot act. Reads the monster's BASE attack
// table (get_monster_data, IMMUTABLE) -- NOT mons_attack_spec(), which rolls for
// AT_RANDOM monsters and would perturb the deterministic run.
static double _incoming_melee_dpr(monster *m)
{
    if (grid_distance(you.pos(), m->pos()) > m->reach_range())
        return 0.0;
    if (m->cannot_act() || m->asleep() || mons_is_fleeing(*m))
        return 0.0;
    const monsterentry *me = get_monster_data(m->type);
    if (!me)
        return 0.0;
    const item_def *w = m->mslot_item(MSLOT_WEAPON);
    const bool armed = w && is_weapon(*w) && !is_range_weapon(*w);
    // Use the *scaled* (deterministic) AC/EV: you.armour_class()/evasion() apply a
    // RANDOM rounding (div_rand_round) and would perturb the run on each call.
    const int  ac = you.armour_class_scaled(100) / 100;
    double e_round = 0.0;
    for (int s = 0; s < MAX_NUM_ATTACKS; ++s)
    {
        const mon_attack_def &a = me->attack[s];
        if (a.type == AT_NONE)
            continue;
        double e_raw;
        if (armed)
        {
            const double wmax = property(*w, PWPN_DAMAGE) + w->plus + m->slaying();
            e_raw = (wmax - 1) / 2.0 + w->plus + m->slaying()
                    + (a.damage + 1) / 2.0;
        }
        else
            e_raw = (a.damage + 1) / 2.0;
        if (m->berserk())
            e_raw *= 1.5;
        e_round += _post_ac(e_raw, ac);
    }
    const int to_land = mon_to_hit_base(m->get_hit_dice(), m->is_fighter())
                        + (armed ? w->plus + property(*w, PWPN_HIT) : 0)
                        + m->slaying();
    const double p_hit = mon_to_hit_pct(to_land, you.evasion_scaled(100)) / 100.0;
    const double cadence = m->speed / 10.0;
    return cadence * p_hit * e_round;
}

// Expected incoming SPELL/RANGED damage per round from one monster, split into
// AC/EV-ignoring ("unavoidable" -- smite/pain/agony) and AC-reducible ("avoidable"
// -- bolts, launcher fire). A monster casts ~one spell/round, so we take its
// single highest-expected damaging option, not the sum. Hardcoded from the 0.34
// damage tables (see CLAUDE.md) for robustness; can be upgraded to zap_damage().
struct incoming_magic { double unavoidable = 0.0; double avoidable = 0.0; };
static incoming_magic _incoming_magic_dpr(monster *m)
{
    incoming_magic best;
    double best_dmg = 0.0;
    const double ac = (you.armour_class_scaled(100) / 100.0) / 2.0;

    if (m->has_spells())
    {
        for (const mon_spell_slot &slot : m->spells)
        {
            double un = 0.0, av = 0.0;
            switch (slot.spell)
            {
            case SPELL_SMITING:        un = 12.0; break;
            case SPELL_PAIN:
                if (you.res_negative_energy() < 3)
                    un = 5.0;
                break;
            case SPELL_AGONY:          un = you.hp * 0.4; break;
            case SPELL_MAGIC_DART:     av = max(0.0, 7.5  - ac); break;
            case SPELL_THROW_FLAME:
            case SPELL_THROW_FROST:    av = max(0.0, 9.0  - ac); break;
            case SPELL_STONE_ARROW:
            case SPELL_FORCE_LANCE:
            case SPELL_VENOM_BOLT:     av = max(0.0, 13.0 - ac); break;
            case SPELL_BOLT_OF_FIRE:
            case SPELL_BOLT_OF_COLD:
            case SPELL_BOLT_OF_DRAINING: av = max(0.0, 18.0 - ac); break;
            case SPELL_IRON_SHOT:      av = max(0.0, 19.0 - ac); break;
            default: break;
            }
            if (un + av > best_dmg)
            {
                best_dmg = un + av;
                best.unavoidable = un;
                best.avoidable = av;
            }
        }
    }
    else if (m->is_archer())
    {
        const item_def *w = m->mslot_item(MSLOT_WEAPON);
        const double pre = (w ? property(*w, PWPN_DAMAGE) : 6) / 2.0
                           + (m->get_hit_dice() * 4 / 3) / 2.0;
        best.avoidable = max(0.0, pre - ac);
    }
    return best;
}

// B3: the modeled ranged/spell DPR this foe deals US at range (its single best damaging
// option, post-AC). 0 means it cannot hurt us at range in practice -- a "ranged" type
// whose only spells are buffs/hexes, or an archer whose damage our AC fully absorbs.
static double _ranged_incoming(const monster *m)
{
    const incoming_magic mag = _incoming_magic_dpr(const_cast<monster *>(m));
    return mag.unavoidable + mag.avoidable;
}

// B3: a foe worth treating as RANGED for break_los / focus-fire ordering. It must both
// LOOK ranged (caster/archer/launcher/throwables) AND actually deal us damage at range.
// Gating on the latter stops the bot pillar-dancing away from, or focus-firing, a foe
// whose modeled incoming is 0 (seed 2 D:1 wasted 48 decisions on exactly this); such a
// foe is simply engaged in melee like any other.
static bool _ranged_focus(const monster *m)
{
    return _ranged_threat(m) && _ranged_incoming(m) > 0.0;
}

// Total incoming DPR (melee + magic/ranged) over every hostile in view, and the
// AC/EV-ignoring portion of it (the part high AC/EV cannot save us from).
static double _total_incoming_dpr(double *unavoidable_out = nullptr)
{
    double total = 0.0, unavoid = 0.0;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || _ap_harmless(m))
        {
            continue;
        }
        total += _incoming_melee_dpr(m);
        const incoming_magic mag = _incoming_magic_dpr(m);
        total   += mag.unavoidable + mag.avoidable;
        unavoid += mag.unavoidable;
    }
    if (unavoidable_out)
        *unavoidable_out = unavoid;
    return total;
}

// Verdict on the current fight: rounds to CLEAR the engaged pack vs rounds until
// we die. winnable = we clear the pack with HP to spare. The margin grows with
// pack size because a big melee herd SPIKES well above its mean some rounds (the
// model uses means; variance is what kills). A high unavoidable share means AC/EV
// won't save us -- rush-kill the caster or flee.
struct fight_eval
{
    double our_dpr = 0.0;       // our DPR vs the engaged pack (with cleave)
    double incoming = 0.0;      // total incoming DPR this round
    double unavoidable = 0.0;   // AC/EV-ignoring portion of incoming
    double clear_rounds = 0.0;  // rounds to clear the whole engaged pack
    double die_rounds = 0.0;    // rounds until incoming DPR kills us
    int    pack = 0;            // hostiles within striking proximity (<=3 tiles)
    bool   winnable = false;
};
static fight_eval _eval_fight(monster *primary)
{
    fight_eval e;
    e.our_dpr  = _our_pack_dpr(primary);
    e.incoming = _total_incoming_dpr(&e.unavoidable);
    // Sum the HP we must chew through (the near pack), not just the primary's:
    // killing one of six yaks does not end the fight.
    double pack_hp = 0.0;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || _ap_harmless(m) || grid_distance(you.pos(), m->pos()) > 3)
        {
            continue;
        }
        pack_hp += m->hit_points;
        ++e.pack;
    }
    e.clear_rounds = e.our_dpr > 0.01 ? pack_hp / e.our_dpr : 999.0;
    e.die_rounds   = e.incoming > 0.01 ? you.hp / e.incoming : 999.0;
    const double margin = 1.5 + 0.25 * max(0, e.pack - 2); // variance ~ pack size
    e.winnable = e.clear_rounds * margin < e.die_rounds;
    return e;
}

// ===========================================================================
// COPILOT DANGER CLASSIFIER + HANDOFF (FEATURE-1)
// (spec: docs/superpowers/specs/2026-06-08-copilot-pivot-design.md, sections 1 & 3)
// The single gate evaluated BEFORE the autonomous policy chain commits to any
// action. When it returns a reason the control loop in _decide() hands the
// keyboard back to the player (s_active=false) instead of acting. Each trigger
// is an individual env toggle, default ON; resume is manual only (Ctrl-A).
// ===========================================================================

// A handoff trigger reads ON by default and is DISABLED only when its env var is
// set to a false-ish value ("0"/"off"/"no"/"false"/empty) -- matches the
// "AP_HANDOFF_* default-ON; set to DISABLE" convention documented in CLAUDE.md.
static bool _handoff_on(const char *name)
{
    const char *v = getenv(name);
    if (!v)
        return true;                       // unset => ON
    return !(v[0] == '\0' || v[0] == '0'
             || v[0] == 'n' || v[0] == 'N'
             || v[0] == 'f' || v[0] == 'F'
             || ((v[0] == 'o' || v[0] == 'O')
                 && (v[1] == 'f' || v[1] == 'F')));  // off/Off
}

// FEATURE-6: the win-at-all-costs / rune-progress solo-runner tactics (rune_rush,
// hunt_unique-to-death incl. cross-level pursuit, unique_reset, and the aggressive
// Might/Haste-on-a-unique spend in the buff policy) are DEMOTED under the copilot
// pivot: their trigger conditions are now danger -> handoff (the FEATURE-1
// _ap_danger() gate hands the keyboard to the player on a hostile unique). They do
// NOT fire autonomously in normal copilot operation. The code is kept, gated behind
// an explicit re-enable knob that DEFAULTS OFF -- the INVERSE of the AP_HANDOFF_*
// "default-ON, set to DISABLE" convention: here unset => OFF, set to a true-ish value
// (AP_HUNT=1 / AP_UNIQUE_RESET=1 / AP_RUNE_RUSH=1) brings the legacy tactic back for
// unattended/legacy -autopilot sweeps. Crucially this is independent of the handoff
// toggles, so even if a user disables AP_HANDOFF_UNIQUE the demoted tactic still does
// not fire unless its OWN re-enable knob is set.
static bool _legacy_tactic_on(const char *name)
{
    const char *v = getenv(name);
    if (!v)
        return false;                      // unset => OFF (demoted)
    return !(v[0] == '\0' || v[0] == '0'
             || v[0] == 'n' || v[0] == 'N'
             || v[0] == 'f' || v[0] == 'F'
             || ((v[0] == 'o' || v[0] == 'O')
                 && (v[1] == 'f' || v[1] == 'F')));  // off/Off
}

// state.json writer (FEATURE-2): serialize ONE structured machine-readable state.json
// into CRAWL_AP_DEBUG_DIR atomically, the document the browser dashboard polls. Called
// on every handoff and on Ctrl-D (via autopilot_dump_state). Defined below, after the
// dump/projection/danger helpers it depends on; forward-declared here so the handoff
// control loop has a single named call site.
static void _ap_write_handoff_state(const string &reason, const string &trigger);

// QA-7: a danger trigger carries BOTH its structured tag (the AP_HANDOFF_* code, the
// stable machine identity) and the human-readable prose reason. The code is set at the
// trigger site (no fragile substring re-parsing of the prose downstream); handoff.trigger
// and the FEATURE-10 advisory read .code, the dashboard shows .text.
struct ap_danger { string code; string text; };

// FEATURE-3: NO AUTONOMOUS CONSUMABLES / ESCAPE / BUFF. The copilot must never quaff a
// potion, read/zap a teleport (or any emergency escape: fear/fog/blink/unid gamble), or
// invoke a buff/escape ability (Trog Berserk / Hand / Brothers, Okawaru Heroism / Finesse)
// on its own -- those are the human's call. Whenever a policy would have done so it instead
// REQUESTS a handoff: the would-act site calls _request_consumable_handoff() and returns
// CMD_NEXT_CMD (a non-CMD_NO_CMD value) so the dispatch chain SHORT-CIRCUITS to that policy
// and no lower policy acts; _decide() then turns the pending request into a real handoff
// after the chain (keeping the policy itself side-effect-free). Knob AP_HANDOFF_CONSUMABLE
// (default ON); set it false to restore the old autonomous self-use. The request globals are
// reset at the top of every _decide().
static bool   s_consume_handoff_req = false;
static string s_consume_handoff_reason;

static bool _consumable_handoff_on() { return _handoff_on("AP_HANDOFF_CONSUMABLE"); }

// FEATURE-4: when the ONLY active dangerous status is confusion and NO hostile is in
// view, rest it out autonomously instead of handing off (default ON; set AP_CONFUSED_REST
// to a false-ish value to restore the old confused -> AP_HANDOFF_STATUS handoff). Confusion
// only randomizes MOVEMENT, never waiting, so waiting/long-resting in place ticks it down
// safely. Reuses the _handoff_on default-ON parser (the knob name aside, same semantics).
static bool _confused_rest_on() { return _handoff_on("AP_CONFUSED_REST"); }

static command_type _request_consumable_handoff(const string &reason)
{
    s_consume_handoff_req    = true;
    s_consume_handoff_reason = reason;
    return CMD_NEXT_CMD;   // short-circuits the dispatch; converted to a handoff in _decide
}

// ===========================================================================
// FEATURE-9: qw-derived CASTER + SCARY-MONSTER danger lists.
// (qw monsters.lua hand_monsters l.161-192, scary_monsters l.108-159,
//  monster_threat l.678-743). Two static, curated tables distilled from qw's
// hard-won death record: the lethality these foes carry -- smite/torment/drain/
// hex/banish for the casters, an elemental burst / out-of-depth damage spike for
// the scary list -- is INVISIBLE to our melee DPR fight model (which sees only raw
// to-hit/damage), so a curated name/type list is the only robust signal. Both feed
// _ap_danger_all (read-only, re-evaluable): casters as their own AP_HANDOFF_CASTER
// trigger, scary foes by AMPLIFYING (never fabricating) the nasty evaluation.
// ===========================================================================

// (A) qw's hand_monsters (the want_to_trogs_hand list): casters/smiters/hexers/
// drainers whose kill comes from a spell, not melee. Ported to engine monster_type
// (qw "wizard" -> MONS_OCCULTIST, "siren" -> MONS_MERFOLK_SIREN). The mons_is_unique
// members (Grinder/Rupert/Aizul/...) are ALSO caught by AP_HANDOFF_UNIQUE; kept here
// so the caster trigger still fires when AP_HANDOFF_UNIQUE is disabled.
static bool _is_hand_caster(monster_type t)
{
    switch (t)
    {
    case MONS_ORC_SORCERER:       case MONS_OCCULTIST:
    case MONS_OGRE_MAGE:          case MONS_DEEP_ELF_SORCERER:
    case MONS_DEEP_ELF_DEMONOLOGIST:
    case MONS_LICH:               case MONS_ANCIENT_LICH:
    case MONS_DREAD_LICH:         case MONS_SPHINX:
    case MONS_VAULT_SENTINEL:     case MONS_SATYR:
    case MONS_FENSTRIDER_WITCH:   case MONS_VAMPIRE_KNIGHT:
    case MONS_MERFOLK_SIREN:      case MONS_MERFOLK_AVATAR:
    case MONS_GOLDEN_EYE:         case MONS_GREAT_ORB_OF_EYES:
    case MONS_GRINDER:            case MONS_RUPERT:
    case MONS_XTAHUA:             case MONS_AIZUL:
    case MONS_EROLCHA:            case MONS_LOUISE:
    case MONS_KIRKE:              case MONS_ENCHANTRESS:
        return true;
    default:
        return false;
    }
}

// (B) qw's scary_monsters: a foe is "extra scary" while you.experience_level < xl,
// and the threat is discounted by how well we resist the named element. Ported to
// engine types, restricted to the D/Lair/Orc/Swamp/early-Vaults band a melee MiFi
// actually meets. resist == nullptr => the foe is scary purely on the XL gap.
struct ap_scary_entry { monster_type type; int xl; const char *resist; double factor; };
static const ap_scary_entry AP_SCARY[] = {
    { MONS_ICE_BEAST,        7,  "rC",    0.75 },
    { MONS_FIRE_CRAB,        14, "rF",    0.65 },
    { MONS_WOLF_SPIDER,      14, nullptr, 0.0  },
    { MONS_ICE_STATUE,       14, "rC",    1.0  },
    { MONS_FREEZING_WRAITH,  15, "rC",    0.75 },
    { MONS_SKELETAL_WARRIOR, 15, nullptr, 0.0  },
    { MONS_FIRE_DRAGON,      15, "rF",    0.5  },
    { MONS_ICE_DRAGON,       15, "rC",    0.5  },
    { MONS_HYDRA,            17, nullptr, 0.0  },
    { MONS_ENTROPY_WEAVER,   17, "rCorr", 0.75 },
    { MONS_SHOCK_SERPENT,    17, "rElec", 0.75 },
    { MONS_SPARK_WASP,       17, "rElec", 0.75 },
    { MONS_SUN_DEMON,        17, "rF",    0.75 },
};

// Our current pip level for a qw resist key (the engine getters qw mirrors).
static int _ap_resist_level(const char *r)
{
    if (!strcmp(r, "rF"))    return player_res_fire();
    if (!strcmp(r, "rC"))    return player_res_cold();
    if (!strcmp(r, "rElec")) return player_res_electricity();
    if (!strcmp(r, "rPois")) return player_res_poison();
    if (!strcmp(r, "rN"))    return player_prot_life();
    if (!strcmp(r, "rCorr")) return player_res_corrosion();
    if (!strcmp(r, "Will"))  return player_willpower();
    return 0;
}

// qw player.lua player_resist_percentage: the fraction of damage TAKEN at this
// resist level (1.0 == unresisted full damage, lower == better resisted).
static double _ap_resist_percentage(const char *r, int lvl)
{
    if (lvl < 0)  return 1.5;
    if (lvl == 0) return 1.0;
    if (!strcmp(r, "rF") || !strcmp(r, "rC"))
        return lvl == 1 ? 0.5 : (lvl == 2 ? 1.0 / 3.0 : 0.2);
    if (!strcmp(r, "rElec")) return 2.0 / 3.0;
    if (!strcmp(r, "rPois")) return 1.0 / 3.0;
    if (!strcmp(r, "rCorr")) return 0.5;
    if (!strcmp(r, "rN"))    return lvl == 1 ? 0.5 : (lvl == 2 ? 0.25 : 0.0);
    return 1.0;
}

// Threat-amplification multiplier (>=1.0) for an out-of-depth / under-resisted
// scary monster, mirroring qw monster_threat's scary_monsters branch; 1.0 == not
// scary. Sets *reason ("rF gap" / "out-of-depth" / ...) when amplified. RNG-free.
static double _ap_scary_amp(const monster *m, string *reason)
{
    if (!m)
        return 1.0;
    const ap_scary_entry *e = nullptr;
    for (const ap_scary_entry &s : AP_SCARY)
        if (s.type == m->type) { e = &s; break; }
    if (!e)
        return 1.0;
    if (you.experience_level >= e->xl)              // we have out-levelled it
        return 1.0;
    // qw resist_factor: 1.0 when we lack the resist, falling toward 1-factor as we
    // resist. If we already resist it well (factor dropped below half), the foe is
    // no longer scary -- mirrors qw discounting it back down.
    double rf = 1.0;
    if (e->resist)
    {
        const double pc = _ap_resist_percentage(e->resist,
                                                 _ap_resist_level(e->resist));
        rf = 1.0 + e->factor * (pc - 1.0);
        if (rf <= 0.5)
            return 1.0;
    }
    // Out-of-depth bump: qw adds (xl - player_xl) to an integer threat tier; we
    // express it as a bounded multiplier (0..~1 of the XL gap) times the resist gap,
    // so a comfortably-winnable fight stays winnable -- only borderline fights flip.
    const double gap = (double)(e->xl - you.experience_level) / (double) e->xl;
    double amp = rf * (1.0 + gap);
    // qw duration scalers (cheap): a berserk/strong/hasted foe hits materially harder.
    if (m->berserk())                 amp *= 1.5;
    else if (m->has_ench(ENCH_HASTE)) amp *= 1.25;
    if (m->has_ench(ENCH_MIGHT))      amp *= 1.25;
    if (m->has_ench(ENCH_SLOW))       amp *= 0.8;
    if (amp < 1.0)
        amp = 1.0;
    if (reason)
        *reason = e->resist ? (string(e->resist) + " gap") : "out-of-depth";
    return amp;
}

// FEATURE-10 (qw finding 11): precise poison / corrosion handoff thresholds, replacing
// the old coarse "heavy poison" stack heuristic. Both use the engine's own projection,
// re-evaluable read-only so the resume re-eval / dashboard agree. We do NOT auto-cure
// (FEATURE-3 stands) -- these are handoff TRIGGERS borrowed from qw's plan_cure_bad_poison
// / plan_cancellation, not qw's autonomous consumable use.
//
// Poison: qw plan_cure_bad_poison (plans-emergency.lua l.220) fires when
// poison_survival() <= you.hp() - 60 -- i.e. the queued poison projects to drain MORE than
// the margin from where we stand now, NOT a flat stack count. qw's flat 60 is calibrated
// for a developed character; the brief asks to SCALE it. We use min(60, hp_max/3): a third
// of max HP, capped at qw's 60. On a developed MiFi (hp_max>=180) this is qw's flat 60; on
// an early low-HP char it scales down so the projection stays meaningful (a flat 60 would
// only ever fire at outright-lethal there, where AP_HANDOFF_HP_PCT already catches us). The
// engine projection folds in regen, so a fast-regen char that will heal through the poison
// is NOT flagged. AP_POISON_MARGIN overrides with an explicit FLAT margin.
static int _ap_poison_margin()
{
    const char *e = getenv("AP_POISON_MARGIN");
    return e ? atoi(e) : min(60, max(1, you.hp_max / 3));
}
static bool _ap_bad_poison()
{
    return get_player_poisoning() > 0
        && poison_survival() <= you.hp - _ap_poison_margin();
}

// Corrosion: qw plan_cancellation (plans-emergency.lua l.240-241): corrosion >= 16, or
// >= 12 while below 70% HP. corrosion_amount() already folds ambient corrosion (Dis +8 /
// slime walls), matching qw's `>= 16 + base` in our base==0 D/Lair/Orc/Swamp band.
static bool _ap_bad_corrosion()
{
    const int c = you.corrosion_amount();
    return c >= 16 || (c >= 12 && you.hp * 100 < you.hp_max * 70);
}

// FEATURE-8: collect ALL currently-active danger triggers (read-only -- NO handoff,
// NO state mutation). The single-reason gate _ap_danger() is implemented on top of
// this (returns the first), so the per-trigger logic + thresholds live in ONE place
// and the "safe to resume?" indicator and the gate can never disagree. Used by
// _ap_write_handoff_state to emit state.json's "resume" key on every dump. The
// stuck/no-progress trigger (AP_HANDOFF_STUCK) lives in _decide()'s watchdog (it owns
// per-level no-progress state) and is NOT re-evaluated here -- it cannot be checked
// without that state, and clears the moment the player makes progress.
// ===========================================================================
// OUT-OF-LOS MONSTER MEMORY (ROUND-3 R2)
//
// Every non-harmless hostile SEEN on a level is REMEMBERED -- mid, type, last-seen
// position and turn, threat flags, modeled incoming DPR -- until it is confirmed
// KILLED (a mon-death.cc hook erases it on any level). A monster that merely steps
// out of LOS therefore stays known as "seen N turns ago", so the copilot does not
// relax the instant a nasty foe rounds a corner:
//   - the unique/caster handoff triggers stay ACTIVE for AP_MEM_WINDOW turns after
//     the foe leaves sight (and so does the safe-to-resume re-eval), and
//   - the rest policy refuses to settle into a long rest while a dangerous foe was
//     seen nearby moments ago.
// Cross-level tracking is free: an entry keeps the level it was last SEEN on, so
// after we lure 2 of 10 upstairs the registry still lists 8 on the level below --
// the stair-lure cycle (R3) reads those counts. Persisted in you.props like the
// nav-memory; killed monsters never resurrect into the registry (mid is save-stable).
// RNG-free (pure reads + the existing RNG-free incoming model). AP_NO_MEM disables.
// ===========================================================================

struct mon_mem
{
    mid_t        mid = 0;
    monster_type type = MONS_PROGRAM_BUG;
    string       name;
    level_id     level;          // level it was last SEEN on
    coord_def    last_pos;
    int          last_seen_turn = 0;
    int          hd = 0;
    bool         unique = false, caster = false, nasty = false, ranged = false;
    double       incoming_dpr = 0.0;   // modeled DPR vs us at last sighting
};
static map<mid_t, mon_mem> s_mon_mem;

static bool _mem_on() { return !getenv("AP_NO_MEM"); }

// How long (game turns) after losing sight a remembered foe still counts as "near"
// for the caution integrations below. Knob AP_MEM_WINDOW (default 30).
static int _mem_window()
{
    static int w = -1;
    if (w < 0)
    {
        const char *e = getenv("AP_MEM_WINDOW");
        w = e ? atoi(e) : 30;
        if (w < 0) w = 0;
    }
    return w;
}

// Upsert every visible non-harmless hostile, once per game turn. A monster seen
// non-hostile (charmed/neutral) is dropped -- it is no longer a tracked threat.
static void _mem_update()
{
    if (!_mem_on())
        return;
    static int seen_turn = -1;
    static unsigned int gen = ~0u;
    if (gen != s_game_gen) { gen = s_game_gen; seen_turn = -1; }
    if (you.num_turns == seen_turn)
        return;
    seen_turn = you.num_turns;
    const level_id here = level_id::current();
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || _ap_harmless(m))
            continue;
        if (m->attitude != ATT_HOSTILE)
        {
            s_mon_mem.erase(m->mid);
            continue;
        }
        mon_mem &e = s_mon_mem[m->mid];
        e.mid  = m->mid;
        e.type = m->type;
        e.name = m->name(DESC_PLAIN);
        e.level = here;
        e.last_pos = m->pos();
        e.last_seen_turn = you.num_turns;
        e.hd = m->get_hit_dice();
        e.unique = mons_is_unique(m->type);
        e.caster = _is_hand_caster(m->type);
        e.nasty  = (int) mons_threat_level(*m, false) >= MTHRT_NASTY;
        e.ranged = _ranged_threat(m);
        const incoming_magic mag = _incoming_magic_dpr(m);
        e.incoming_dpr = _incoming_melee_dpr(m) + mag.unavoidable + mag.avoidable;
    }
    // Bound the registry: evict oldest-seen past a generous cap (a long game's dead
    // monsters are erased by the death hook; this only catches never-killed strays).
    while (s_mon_mem.size() > 256)
    {
        auto worst = s_mon_mem.begin();
        for (auto it = s_mon_mem.begin(); it != s_mon_mem.end(); ++it)
            if (it->second.last_seen_turn < worst->second.last_seen_turn)
                worst = it;
        s_mon_mem.erase(worst);
    }
}

// Death hook (called from mon-death.cc monster_die for every real death, any level,
// any killer): the monster is GONE -- forget it. Cheap no-op when the registry is empty.
void autopilot_note_monster_death(const monster &mons)
{
    if (!s_mon_mem.empty() && s_mon_mem.count(mons.mid))
    {
        _runlog("SYSTEM", "memdbg: erase mid=%u name=%s", (unsigned) mons.mid,
                s_mon_mem[mons.mid].name.c_str());
        s_mon_mem.erase(mons.mid);
    }
}

// Is this remembered foe visibly present right now? Then the LIVE triggers/panels own
// it -- memory-based caution only applies to the out-of-sight ones.
static bool _mem_visible_now(const mon_mem &e)
{
    // you.can_see = in LOS *and* not invisible-to-us. (visible_to alone is only the
    // invisibility check -- it is true for a monster across the level, which would
    // wrongly exclude every remembered foe from the out-of-sight logic.)
    if (monster *m = monster_by_mid(e.mid))
        return m->alive() && you.can_see(*m);
    return false;
}

// The most recently seen REMEMBERED-but-out-of-sight dangerous foe (unique / hand-
// caster / NASTY tier) on the current level, seen within `window` turns and last seen
// within `radius` tiles of us (radius 0 = anywhere on the level). nullptr when none.
static const mon_mem *_mem_recent_danger(int window, int radius)
{
    if (!_mem_on())
        return nullptr;
    const level_id here = level_id::current();
    const mon_mem *best = nullptr;
    for (const auto &kv : s_mon_mem)
    {
        const mon_mem &e = kv.second;
        if (e.level != here)
            continue;
        if (you.num_turns - e.last_seen_turn > window)
            continue;
        if (radius > 0 && grid_distance(you.pos(), e.last_pos) > radius)
            continue;
        if (!(e.unique || e.caster || e.nasty))
            continue;
        if (_mem_visible_now(e))
            continue;
        if (!best || e.last_seen_turn > best->last_seen_turn)
            best = &e;
    }
    return best;
}

static bool _stair_fight_stance();       // R3 (defined with the cycle module below)
static bool _peel_fight_stance();        // R3 (the upper-level follower-fight half)

static void _ap_danger_all(vector<ap_danger> &reasons)
{
    // 1. Hostile UNIQUE anywhere in LOS (monster_near_iterator => already LOS-bound).
    if (_handoff_on("AP_HANDOFF_UNIQUE") && _hostile_unique_near(LOS_RADIUS))
        reasons.push_back({"AP_HANDOFF_UNIQUE", "hostile unique in view"});
    // 1m. R2 MEMORY: a hostile unique that slipped OUT of LOS within the last
    //     AP_MEM_WINDOW turns is still near -- keep the trigger (and the safe-to-resume
    //     re-eval) ACTIVE so the copilot doesn't relax the moment it rounds a corner.
    else if (_handoff_on("AP_HANDOFF_UNIQUE") && _mem_on())
    {
        for (const auto &kv : s_mon_mem)
        {
            const mon_mem &e = kv.second;
            if (e.unique && e.level == level_id::current()
                && you.num_turns - e.last_seen_turn <= _mem_window()
                && grid_distance(you.pos(), e.last_pos) <= 12
                && !_mem_visible_now(e))
            {
                reasons.push_back({"AP_HANDOFF_UNIQUE",
                    make_stringf("%s nearby (out of sight, seen %dt ago)",
                                 e.name.c_str(), you.num_turns - e.last_seen_turn)});
                break;
            }
        }
    }

    // 1b. FEATURE-9: a hostile "hand monster" in LOS -- a caster/smiter/hexer/drainer
    //     (qw hand_monsters) whose lethality (smite/torment/drain/paralyse/banish/
    //     beckon/hex) is INVISIBLE to our melee DPR model: the model can call the fight
    //     winnable while the foe paralyses or torments us to death. The curated type
    //     list is the only robust signal; for a copilot it's a textbook handoff -- the
    //     player decides. Read-only, so the resume re-eval / dashboard pick it up.
    if (_handoff_on("AP_HANDOFF_CASTER"))
    {
        for (monster_near_iterator mi(&you); mi; ++mi)
        {
            monster *m = *mi;
            if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
                || _ap_harmless(m))
            {
                continue;
            }
            if (_is_hand_caster(m->type))
            {
                reasons.push_back({"AP_HANDOFF_CASTER",
                                   "dangerous caster: " + m->name(DESC_PLAIN)});
                break;
            }
        }
        // R2 MEMORY: a hand-caster that left LOS within the window is still near --
        // keep the trigger active (same rationale as the unique memory check above).
        if (_mem_on()
            && (reasons.empty() || reasons.back().code != "AP_HANDOFF_CASTER"))
        {
            for (const auto &kv : s_mon_mem)
            {
                const mon_mem &e = kv.second;
                if (e.caster && e.level == level_id::current()
                    && you.num_turns - e.last_seen_turn <= _mem_window()
                    && grid_distance(you.pos(), e.last_pos) <= 12
                    && !_mem_visible_now(e))
                {
                    reasons.push_back({"AP_HANDOFF_CASTER",
                        make_stringf("dangerous caster %s nearby (out of sight, seen %dt ago)",
                                     e.name.c_str(), you.num_turns - e.last_seen_turn)});
                    break;
                }
            }
        }
    }

    // 2. Low HP: HP <= AP_HANDOFF_HP_PCT% of max (default 40; 0 disables).
    {
        const char *e = getenv("AP_HANDOFF_HP_PCT");
        const int pct = e ? atoi(e) : 40;
        if (pct > 0 && you.hp_max > 0 && you.hp * 100 <= you.hp_max * pct)
            reasons.push_back({"AP_HANDOFF_HP_PCT",
                make_stringf("HP %d/%d <= %d%%", you.hp, you.hp_max, pct)});
    }

    // 3. Status affliction: mesmerised / confused / paralysed / petrifying /
    //    heavy poison (poison queued to drop us below a third of max HP).
    if (_handoff_on("AP_HANDOFF_STATUS"))
    {
        string st;
        // FEATURE-4: confusion alone with NO hostile in view is NOT a handoff under
        // AP_CONFUSED_REST (default ON) -- the copilot rests it out (see
        // _mode_confused_hold). Suppressing the reason here keeps the resume re-eval /
        // dashboard still_blocking in agreement (status won't show while confused-but-safe).
        // Confusion WITH a hostile in view (or alongside another affliction below) still
        // hands off. (A sensed invisible foe is caught by AP_HANDOFF_INVIS, so a confused
        // player next to something unseen is NOT mis-classified as safe.)
        const bool confused_safe = you.confused() && _confused_rest_on()
                                   && !_nearest_hostile();
        if (you.beheld())                                  st = "mesmerised";
        else if (you.confused() && !confused_safe)         st = "confused";
        else if (you.paralysed())                          st = "paralysed";
        else if (you.petrifying() || you.petrified())      st = "petrifying";
        // FEATURE-10: poison/corrosion handoff on qw's projection thresholds (see
        // _ap_bad_poison / _ap_bad_corrosion above) -- projected lethality, not stack count.
        else if (_ap_bad_poison())
            st = make_stringf("heavy poison (survival %d/%d HP)",
                              poison_survival(), you.hp_max);
        else if (_ap_bad_corrosion())
            st = make_stringf("heavy corrosion (%d)", you.corrosion_amount());
        if (!st.empty())
            reasons.push_back({"AP_HANDOFF_STATUS", st});
    }

    // The fight-model triggers only matter with a real (non-harmless) hostile near.
    if (monster *nm = _nearest_hostile())
    {
        const fight_eval fe = _eval_fight(nm);

        // 4. Tough pack: >=2 near hostiles whose aggregate incoming-threat the model
        //    rates a loss OR exceeds the AP_HANDOFF_THREAT cutoff. Default cutoff =
        //    half our max HP of incoming DPR per round (a pack that can halve us each
        //    round); set AP_HANDOFF_THREAT=0 to disable, or to an absolute DPR value.
        if (fe.pack >= 2 && !_stair_fight_stance() && !_peel_fight_stance())
        {
            // (R3: in the STAIR-FIGHT STANCE -- on an up-stair, cleared level above,
            //  >=60% HP, no caster/archer in view -- the closing melee pack is the
            //  fight stairdance/lure-cycle deliberately takes; escape is one keypress
            //  away. The unique/caster/nasty/HP/status triggers all still apply.)
            const char *e = getenv("AP_HANDOFF_THREAT");
            const double base = e ? atof(e) : (you.hp_max * 0.5);
            const bool enabled = !e || base > 0.0;
            // FEATURE-13 (qw finding 10, monsters.lua l.18 high_threat_level): XL-scale the
            // tough-pack cutoff. A pack lethal at XL3 is trivial at XL12, so a FLAT cutoff
            // both over-handoffs late and under-handoffs early. qw scales its threat tiers
            // by 10-min(5,2*(10-XL)) (range 5..10); we normalise that to a multiplier on the
            // base DPR cutoff: 1.0 while XL<=7 (KEEP the current early caution -- the cutoff
            // stays the base, and an unwinnable pack still hands off via !fe.winnable), then
            // RISING to 2.0 by XL>=10 so a developed character tolerates ~twice the incoming
            // before a handoff (kills the late false handoffs). AP_HANDOFF_THREAT is the base.
            const int xl = you.experience_level;
            double scale = (10.0 - min(5, 2 * (10 - xl))) / 5.0;
            scale = max(1.0, min(2.0, scale));   // clamp: 1.0 (XL<=7) .. 2.0 (XL>=10)
            const double cutoff = base * scale;
            if (enabled && (!fe.winnable || fe.incoming >= cutoff))
                reasons.push_back({"AP_HANDOFF_THREAT",
                    make_stringf("tough pack (%d foes, incoming %.0f/round, cutoff %.0f)",
                                 fe.pack, fe.incoming, cutoff)});
        }

        // 5. Nasty / out-of-depth SINGLE foe the fight model rates a likely loss.
        //    FEATURE-9: a curated scary monster (qw scary_monsters) AMPLIFIES the
        //    nasty evaluation -- an out-of-depth / under-resisted foe whose elemental
        //    burst the raw DPR model can't see shrinks the effective die margin, so a
        //    fight the model would call winnable can still flip to a handoff. amp==1.0
        //    (not on the list, or out-levelled / resisted) reproduces !fe.winnable.
        if (_handoff_on("AP_HANDOFF_NASTY") && fe.pack <= 1)
        {
            string sreason;
            const double amp = _ap_scary_amp(nm, &sreason);
            const double eff_die = fe.die_rounds / amp;
            const bool winnable_eff = fe.clear_rounds * 1.5 < eff_die;
            if (!winnable_eff)
            {
                string txt = make_stringf("nasty foe: %s",
                                          nm->name(DESC_PLAIN).c_str());
                if (amp > 1.0 && !sreason.empty())
                    txt += " (" + sreason + ")";
                reasons.push_back({"AP_HANDOFF_NASTY", txt});
            }
        }
    }

    // 6. FEATURE-3: invisible enemy. A hostile we CANNOT see but the engine has SENSED
    //    nearby -- an invisible monster adjacent/attacking marks its cell with
    //    MAP_INVISIBLE_MONSTER (the same engine signal i_feel_safe / can_rest_here use).
    //    Fighting blind is the human's call. Read-only + RNG-free, so it lives here and
    //    the resume re-eval / dashboard still_blocking pick it up automatically.
    //    (AP_HANDOFF_INVIS, default ON.)
    if (_handoff_on("AP_HANDOFF_INVIS"))
    {
        for (monster_near_iterator mi(you.pos(), LOS_NO_TRANS); mi; ++mi)
        {
            monster *m = *mi;
            if (!m || m->attitude != ATT_HOSTILE || _ap_harmless(m))
                continue;
            if (!m->visible_to(&you)
                && (env.map_knowledge(m->pos()).flags & MAP_INVISIBLE_MONSTER))
            {
                reasons.push_back({"AP_HANDOFF_INVIS",
                                   "invisible enemy sensed nearby"});
                break;
            }
        }
    }
}

// The central danger gate. Returns true + sets *reason (the FIRST active trigger) when
// any enabled trigger fires; the control loop then performs the handoff. Covers the
// unique / low-HP / status / tough-pack / nasty-foe triggers. The stuck/no-progress
// trigger (AP_HANDOFF_STUCK) is wired separately into _decide()'s watchdog (it owns the
// per-level no-progress state) but routes through the SAME handoff path. Thin wrapper
// over _ap_danger_all so the gate and the FEATURE-8 "safe to resume?" read agree.
// QA-7: optionally also reports the structured trigger code of the first reason.
static bool _ap_danger(string *reason, string *code = nullptr)
{
    vector<ap_danger> reasons;
    _ap_danger_all(reasons);
    if (reasons.empty())
        return false;
    if (reason) *reason = reasons.front().text;
    if (code)   *code   = reasons.front().code;
    return true;
}

// ===========================================================================
// SKILL-BENEFIT PROJECTION + 100%-FOCUS AUTO-SWITCHER
// (spec: docs/superpowers/specs/2026-06-04-skill-investment-projection-design.md)
// Uses REAL engine math throughout (damage_rating / attack_delay().expected() /
// armour_class_scaled / evasion_scaled / player_shield_class(random=false) /
// get_real_hp), all RNG-free, by temporarily overriding you.skill_points/skills.
// ===========================================================================

// Expected per-swing damage (pre-AC). Same real engine multipliers as the in-game
// "Damage rating" (describe.cc damage_rating): stat_modify_damage / apply_weapon_skill
// / apply_fighting_skill, all random=false -> exact means -- but kept at x100 precision
// so a sub-level skill projection still moves the number (damage_rating truncates to
// int and would show no change). Responds to a skill override.
// FEATURE-11: projection-only base-damage multiplier. The live combat model leaves this 1.0;
// the WEAPON-domain content-swap sets it to a brand's base-damage factor (heavy = 9/5, mirroring
// fight.cc brand_adjust_weapon_damage applied to weapon_damage() pre-skill) so heavy's damage
// gain is captured in killR/dpr -- otherwise the swap captures only heavy's delay SLOWDOWN
// (weapon_adjust_delay) and mis-rates a heavy axe as strictly worse than plain.
static double s_proj_base_dmg_mult = 1.0;
static double _our_perhit_damage()
{
    const item_def *w = you.weapon();
    const skill_type sk = w ? item_attack_skill(*w) : SK_UNARMED_COMBAT;
    int base = w ? property(*w, PWPN_DAMAGE) : 3;
    if (s_proj_base_dmg_mult != 1.0)
        base = (int) (base * s_proj_base_dmg_mult + 0.5);
    int s = base * 100;
    s = stat_modify_damage(s, sk);
    if (w)
        s = apply_weapon_skill(s, sk, false);
    s = apply_fighting_skill(s, false, false);
    double dmg = s / 100.0;
    if (w && w->base_type == OBJ_WEAPONS)
        dmg += w->plus;
    dmg += you.slaying(false, false);
    return max(0.0, dmg);
}

// Our pre-AC expected DPR = per-swing damage x swings/round (10 / real attack delay,
// which includes the shield delay-penalty so Shields' speed effect is captured).
static double _our_raw_dpr()
{
    const double swings = 10.0 / max(0.1, you.melee_attack_delay().expected());
    return _our_perhit_damage() * swings;
}

// Our expected DPR against a target of given AC/EV (post-AC, post hit-chance).
static double _our_dpr_vs(int ac, int ev)
{
    const double swings = 10.0 / max(0.1, you.melee_attack_delay().expected());
    const double hit = _hit_chance_pool_vs_ev(_our_to_hit_pool(), ev);
    return swings * hit * _post_ac(_our_perhit_damage(), ac);
}

// Per-hit damage with HYPOTHETICAL stat/slaying deltas -- mirrors _our_perhit_damage
// EXACTLY (fight.cc stat_modify_damage / apply_weapon_skill / apply_fighting_skill), but
// with the attack attribute (str for str-weapons, dex for dex-weapons) and slaying shifted,
// so a ring of strength/dexterity/slaying can be projected onto our offense WITHOUT being
// equipped (its stat effect is otherwise baked in at equip time). RNG-free.
static double _perhit_damage_adj(int dstr, int ddex, int dslay)
{
    const item_def *w = you.weapon();
    const skill_type sk = w ? item_attack_skill(*w) : SK_UNARMED_COMBAT;
    const int base = w ? property(*w, PWPN_DAMAGE) : 3;
    const bool use_str = weapon_uses_strength(sk);
    const int attr = (use_str ? you.strength() : you.dex()) + (use_str ? dstr : ddex);
    int s = base * 100;
    s = (int)(s * max(1.0, 75 + 2.5 * attr)); s /= 100;     // stat_modify_damage, adjusted attr
    if (w) s = apply_weapon_skill(s, sk, false);
    s = apply_fighting_skill(s, false, false);
    double dmg = s / 100.0;
    if (w && w->base_type == OBJ_WEAPONS) dmg += w->plus;
    dmg += you.slaying(false, false) + dslay;               // slaying also adds flat damage
    return max(0.0, dmg);
}
// As _our_dpr_vs, with stat/slaying deltas (slaying also raises the to-hit pool).
static double _our_dpr_vs_adj(int ac, int ev, int dstr, int ddex, int dslay)
{
    const double swings = 10.0 / max(0.1, you.melee_attack_delay().expected());
    const double hit = _hit_chance_pool_vs_ev(_our_to_hit_pool() + dslay, ev);
    return swings * hit * _post_ac(_perhit_damage_adj(dstr, ddex, dslay), ac);
}

// FEATURE-6: a per-monster combat profile (the building block of the spawn-weighted
// whole-level metric -- see _spawn_population below). One spawnable monster's class-data
// stats; the metric sums these over the level's spawn population weighted by spawn chance.
struct archetype_info
{
    monster_type mt = MONS_PROGRAM_BUG;
    int hp = 1, ac = 0, ev = 0, speed = 10, to_hit = 0;
};

// Expected AC from the BODY ARMOUR a monster actually spawns wearing (mon-gear.cc
// make_mons_armour). The class-data AC (me->AC) is 0 for armour-deriving humanoids
// -- e.g. orc warrior, AC 0 in mon-data but it always spawns in chain mail/plate --
// so without this bump the metric is unrealistically soft: monster::armour_bonus
// adds property(armour, PARM_AC)+plus to AC, and with target AC~=0 the _post_ac term
// gives big-base-damage weapons no advantage, over-rating fast/accurate low-damage
// weapons (a +N hand axe out-scoring a war axe). Only types that DO spawn armoured
// get a bump; natural animals (wolf/troll/yak/gnoll) return 0 -- their class AC is
// already real. AC read from engine data; enchant left at +0 (random, ~0 at depth).
static int _archetype_worn_ac(monster_type mt)
{
    switch (mt)
    {
    // make_mons_armour: random_choose(ARM_CHAIN_MAIL, ARM_PLATE_ARMOUR) -> mean AC
    case MONS_ORC_WARRIOR:
    case MONS_ORC_KNIGHT:
    case MONS_ORC_WARLORD:
        return (armour_prop(ARM_CHAIN_MAIL, PARM_AC)
                + armour_prop(ARM_PLATE_ARMOUR, PARM_AC)) / 2;
    default:
        return 0;
    }
}

static archetype_info _mon_profile(monster_type mt)
{
    archetype_info a;
    a.mt = mt;
    const monsterentry *me = get_monster_data(mt);
    a.hp     = max(1, mons_avg_hp(mt));
    a.ac     = (me ? me->AC : 0) + _archetype_worn_ac(mt);
    a.ev     = me ? me->ev : 0;
    a.speed  = (me && me->speed > 0) ? me->speed : 10;
    a.to_hit = mon_to_hit_base(mons_class_hit_dice(mt),
                               mons_class_flag(mt, M_FIGHTER));
    return a;
}

// Archetype's expected incoming melee DPR against US (per-attack post our-AC, x our
// hit-avoidance via EV, x (1-block) via SH, x its action cadence). Class data only.
// Defence-parameterised core: my_ac in PLAIN points, my_ev SCALED x100 (mon_to_hit_pct
// units), raw_sh = player_shield_class(1,false) (block-formula units). The armour-
// projection path feeds PROJECTED defences here so its math is identical to the live
// path by construction.
static double _archetype_incoming_dpr_def(const archetype_info &a, int my_ac,
                                          int my_ev_scaled, int raw_sh)
{
    const monsterentry *me = get_monster_data(a.mt);
    if (!me)
        return 0.0;
    double per_round = 0.0;
    for (int s = 0; s < MAX_NUM_ATTACKS; ++s)
    {
        const mon_attack_def &at = me->attack[s];
        if (at.type == AT_NONE)
            continue;
        per_round += _post_ac((at.damage + 1) / 2.0, my_ac);   // per-attack AC roll
    }
    const double hit   = mon_to_hit_pct(a.to_hit, my_ev_scaled) / 100.0;
    // block: pro_block mean vs the attacker's to-hit (mirrors _player_block_chance,
    // but parameterised by a hypothetical SH for the empty-slot projection).
    double block = 0.0;
    if (raw_sh > 2)
    {
        const int pro_mult = (raw_sh - 1) / 2;
        const double pro = (double)(pro_mult * (raw_sh - pro_mult - 1)) / (double) raw_sh;
        const double con = 15 + a.to_hit / 2.0;
        if (con > 0.0)
            block = min(1.0, max(0.0, pro / con));
    }
    const double cadence = a.speed / 10.0;
    return cadence * hit * (1.0 - block) * per_round;
}
// =====================  FEATURE-6: SPAWN-WEIGHTED METRIC  ==================
// killR/dieR are EXPECTED VALUES over the level's spawn population, not a single curated
// archetype: for every monster that can spawn at the current branch:depth (the engine
// mon-pick spawn_weights_at table) we compute our per-monster killR_m / dieR_m with the
// same RNG-free fight model, multiply by its normalized spawn probability p_m, and SUM:
//     killR = Σ p_m * killR_m      dieR = Σ p_m * dieR_m
// "how do I stand against this whole level". This drives _proj_score for ALL domains
// (skills / armour / weapon / jewellery). MONOTONIC DEPTH is preserved (the population is
// keyed to the DEEPEST level reached in the branch, not the momentary one) so stairdancing
// across a depth band does not flip the projected-best gear -- exactly as the old archetype.
struct spawn_pop
{
    branch_type branch = NUM_BRANCHES;
    int    depth = 0;
    string place;                      // "D:8" etc -- the table header label
    vector<archetype_info> mons;       // each spawnable monster's combat profile
    vector<double>         p;          // normalized spawn probability, parallel to mons (Σ=1)
    bool   valid = false;
};

// PERF CAP: the spawn table has a long rare tail that barely moves an expectation but adds
// a per-candidate inner-loop iteration. Keep the smallest prefix (the table is sorted most-
// likely-first) covering >= SPAWN_COVER of the total weight, with a hard SPAWN_MAX backstop;
// the dropped tail's mass is redistributed proportionally by renormalizing the kept prefix.
static const double SPAWN_COVER = 0.95;
static const size_t SPAWN_MAX   = 24;

// The cached spawn population at the branch's deepest-reached depth. Rebuilt only when the
// (branch, deepest-depth) key changes -- the per-monster class-data stat blocks are constant
// per level, so we cache them and only our-side offense/defence varies per candidate.
static const spawn_pop &_spawn_population()
{
    static spawn_pop cache;
    static int high[NUM_BRANCHES] = {0};
    static unsigned int gen = ~0u;          // B1: drop the prior game's deepest-depth marks
    if (gen != s_game_gen)
    { gen = s_game_gen; cache = spawn_pop(); for (int i = 0; i < NUM_BRANCHES; ++i) high[i] = 0; }
    const level_id here = level_id::current();
    if (here.branch >= 0 && here.branch < NUM_BRANCHES && here.depth > high[here.branch])
        high[here.branch] = here.depth;
    const int d = (here.branch >= 0 && here.branch < NUM_BRANCHES)
                ? high[here.branch] : here.depth;

    if (cache.valid && cache.branch == here.branch && cache.depth == d)
        return cache;

    cache = spawn_pop();
    cache.branch = here.branch;
    cache.depth  = d;
    level_id key = here; key.depth = d;
    cache.place  = key.describe();

    const vector<spawn_weight_entry> sp = spawn_weights_at(key);   // sorted most-likely-first
    long total_w = 0;
    for (const spawn_weight_entry &s : sp) total_w += s.weight;
    if (sp.empty() || total_w <= 0)
    {
        // No population data (e.g. a portal/vault with no core spawn list) -- fall back to a
        // single baseline monster so the metric never divides by an empty set.
        cache.mons.push_back(_mon_profile(MONS_GNOLL));
        cache.p.push_back(1.0);
        cache.valid = true;
        return cache;
    }
    const long cover_w = (long) (SPAWN_COVER * total_w);
    long kept_w = 0;
    for (size_t i = 0; i < sp.size() && cache.mons.size() < SPAWN_MAX; ++i)
    {
        cache.mons.push_back(_mon_profile(sp[i].mons));
        cache.p.push_back((double) sp[i].weight);    // un-normalized; renormalized below
        kept_w += sp[i].weight;
        if (kept_w >= cover_w)
            break;
    }
    for (double &pv : cache.p) pv /= (double) kept_w;   // renormalize kept prefix so Σp == 1
    cache.valid = true;
    return cache;
}

// Spawn-weighted dieR: Σ p_m * (hp / incoming_dpr_m at our defences). Per-monster dieR_m is
// capped at 999 (a foe that effectively cannot hurt us). The cap is applied MONOTONICALLY via
// min() -- NOT the old `inc>eps ? hp/inc : 999` branch, which is discontinuous (just above the
// threshold hp/inc is ~1700, just below it snaps DOWN to 999). With one substantial archetype
// that cliff was never near; averaged over a whole spawn population it isn't: a near-harmless
// monster hovering at the threshold made an EV/AC gain flip it across the cliff -> a phantom
// identical dieR jump that tied unrelated skills. min() keeps dieR_m non-decreasing in our
// defences, so capped-harmless monsters are a constant offset (zero delta) and only the foes
// that can actually hurt us drive the score.
static double _pop_dieR(const spawn_pop &P, int hp, int my_ac, int my_ev_scaled, int raw_sh)
{
    double dieR = 0.0;
    for (size_t i = 0; i < P.mons.size(); ++i)
    {
        const double inc = _archetype_incoming_dpr_def(P.mons[i], my_ac, my_ev_scaled, raw_sh);
        dieR += P.p[i] * (inc > 0.01 ? min(999.0, (double) hp / inc) : 999.0);
    }
    return dieR;
}
// Spawn-weighted killR via our EXACT engine offense (skills / weapon / armour paths):
// Σ p_m * (hp_m / our_dpr_vs(ac_m, ev_m)). Reads live you state, varying only target AC/EV.
static double _pop_killR(const spawn_pop &P)
{
    double killR = 0.0;
    for (size_t i = 0; i < P.mons.size(); ++i)
    {
        const double od = _our_dpr_vs(P.mons[i].ac, P.mons[i].ev);
        killR += P.p[i] * (od > 0.01 ? min(999.0, (double) P.mons[i].hp / od) : 999.0);
    }
    return killR;
}
// As _pop_killR, with hypothetical stat/slaying deltas (the jewellery projection path, which
// mirrors the old _our_dpr_vs_adj usage: str/dex come through a base_stats bump, slaying here).
static double _pop_killR_adj(const spawn_pop &P, int dstr, int ddex, int dslay)
{
    double killR = 0.0;
    for (size_t i = 0; i < P.mons.size(); ++i)
    {
        const double od = _our_dpr_vs_adj(P.mons[i].ac, P.mons[i].ev, dstr, ddex, dslay);
        killR += P.p[i] * (od > 0.01 ? min(999.0, (double) P.mons[i].hp / od) : 999.0);
    }
    return killR;
}

// One projected skill's before/after stats (raw + survivability vs the spawn population).
struct skill_benefit
{
    skill_type sk = SK_NONE;
    double cur_level = 0, proj_level = 0;
    double dpr_cur = 0, dpr_proj = 0;
    int    acc_cur = 0, acc_proj = 0;
    int    hp_cur = 0,  hp_proj = 0;
    int    ac_cur = 0,  ac_proj = 0, ev_cur = 0, ev_proj = 0, sh_cur = 0, sh_proj = 0;
    double die_cur = 0, die_proj = 0, kill_cur = 0, kill_proj = 0;
};

// Shared stat vector (current OR projected) vs the depth archetype. dieR = rounds the
// archetype needs to kill us at our defences; killR = rounds we need to kill it.
struct proj_stats
{
    double dpr = 0;        // our raw DPR (display)
    int    acc = 0;        // our to-hit pool (display)
    int    hp = 0, ac = 0, ev = 0, sh = 0;
    double dieR = 0, killR = 0;
};
static proj_stats _read_stats(const spawn_pop &P)
{
    proj_stats s;
    s.dpr = _our_raw_dpr();
    s.acc = _our_to_hit_pool();
    s.hp  = get_real_hp(true, false);
    s.ac  = you.armour_class_scaled(100) / 100;
    s.ev  = you.evasion_scaled(100) / 100;
    s.sh  = player_displayed_shield_class();
    s.dieR  = _pop_dieR(P, s.hp, s.ac, you.evasion_scaled(100),
                        player_shield_class(1, false));   // spawn-weighted, LIVE defences
    s.killR = _pop_killR(P);
    return s;
}

// Full proj_stats for a HYPOTHETICAL stat/AC/EV/slaying shift -- the exact, all-effects-
// captured projection for a jewellery piece. Stat deltas (dstr/ddex) are applied to
// you.base_stats so the REAL engine getters recompute every downstream effect: strength
// lowers the body-armour EV penalty (adjusted_body_armour_penalty divides by str+3) AND
// raises melee damage; dexterity raises EV and dex-weapon damage. Flat AC/EV (rings of
// protection/evasion -- not stats) and slaying (+dam & +to-hit) are added as deltas. The
// base-stat bump is restored before returning. RNG-free (evasion_scaled(100) is exact).
static proj_stats _stats_with_jewel(const spawn_pop &P,
        int dstr, int ddex, int dac, int dev, int dslay)
{
    const int8_t s0 = you.base_stats[STAT_STR];
    const int8_t d0 = you.base_stats[STAT_DEX];
    you.base_stats[STAT_STR] = (int8_t) min((int) MAX_STAT_VALUE, s0 + dstr);
    you.base_stats[STAT_DEX] = (int8_t) min((int) MAX_STAT_VALUE, d0 + ddex);

    proj_stats s;
    s.dpr = _our_raw_dpr();
    s.acc = _our_to_hit_pool() + dslay;
    s.hp  = get_real_hp(true, false);
    s.ac  = you.armour_class_scaled(100) / 100 + dac;
    // EV at x100 precision for dieR -- strength's EV gain (a reduced body-armour penalty)
    // is often sub-integer and would vanish if truncated before the incoming-DPR roll.
    const int ev_scaled = you.evasion_scaled(100) + dev * 100;
    s.ev  = ev_scaled / 100;            // integer EV for display
    s.sh  = player_displayed_shield_class();
    const int sh_raw = player_shield_class(1, false);
    s.dieR  = _pop_dieR(P, s.hp, s.ac, ev_scaled, sh_raw);
    s.killR = _pop_killR_adj(P, 0, 0, dslay);   // str/dex via the base_stats bump above

    you.base_stats[STAT_STR] = s0;
    you.base_stats[STAT_DEX] = d0;
    return s;
}

// A jewel's combat-relevant deltas: flat AC/EV (protection/evasion), stat (strength/dex),
// slaying. Returns true if the piece has any -> it gets the REAL combat projection
// (_proj_score over dieR+killR); false (resist/utility/unid) -> the _jewellery_score heuristic.
static bool _jewel_combat_deltas(const item_def &it, int &dstr, int &ddex,
                                 int &dac, int &dev, int &dslay)
{
    dstr=ddex=dac=dev=dslay=0;
    if (it.base_type != OBJ_JEWELLERY || !it.is_identified())
        return false;
    switch (it.sub_type)
    {
    case RING_PROTECTION: dac   = it.plus; break;
    case RING_EVASION:    dev   = it.plus; break;
    case RING_STRENGTH:   dstr  = it.plus; break;
    case RING_DEXTERITY:  ddex  = it.plus; break;
    case RING_SLAYING:    dslay = it.plus; break;
    default: return false;
    }
    return (dstr || ddex || dac || dev || dslay);
}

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

// Constant N (skill-points) ~ the level-1->2 cost; AP_SKILL_PROJECT_XP overrides.
static unsigned int _project_xp_n()
{
    if (const char *e = getenv("AP_SKILL_PROJECT_XP"))
    {
        const int v = atoi(e);
        if (v > 0)
            return (unsigned int) v;
    }
    const unsigned int l2 = skill_exp_needed(2, SK_FIGHTING, you.species);
    const unsigned int l1 = skill_exp_needed(1, SK_FIGHTING, you.species);
    return l2 > l1 ? l2 - l1 : 100u;
}

// Project +N skill-points into ONE skill: recompute every stat via real engine
// getters, then RESTORE skill_points + cached level. Read-only net effect.
static skill_benefit _project_skill(skill_type sk, const spawn_pop &P,
                                    unsigned int N)
{
    skill_benefit b;
    b.sk = sk;
    b.cur_level = you.skill(sk, 10, true) / 10.0;
    {
        const proj_stats sc = _read_stats(P);
        b.dpr_cur=sc.dpr; b.acc_cur=sc.acc; b.hp_cur=sc.hp; b.ac_cur=sc.ac;
        b.ev_cur=sc.ev; b.sh_cur=sc.sh; b.die_cur=sc.dieR; b.kill_cur=sc.killR;
    }

    const unsigned int saved_pts = you.skill_points[sk];
    const auto saved_lvl = you.skills[sk];
    you.skill_points[sk] = saved_pts + N;
    you.skills[sk] = calc_skill_level_change(sk, saved_lvl, you.skill_points[sk]);

    b.proj_level = you.skill(sk, 10, true) / 10.0;
    {
        const proj_stats sp = _read_stats(P);
        b.dpr_proj=sp.dpr; b.acc_proj=sp.acc; b.hp_proj=sp.hp; b.ac_proj=sp.ac;
        b.ev_proj=sp.ev; b.sh_proj=sp.sh; b.die_proj=sp.dieR; b.kill_proj=sp.killR;
    }

    you.skill_points[sk] = saved_pts;     // restore
    you.skills[sk] = saved_lvl;
    return b;
}

// Allowed set: Fighting, wielded-weapon skill, Dodging, Armour, Shields-if-equipped.
static vector<skill_type> _allowed_skills()
{
    vector<skill_type> v;
    auto add = [&](skill_type s)
    {
        if (s != SK_NONE && !is_useless_skill(s)
            && find(v.begin(), v.end(), s) == v.end())
        {
            v.push_back(s);
        }
    };
    add(SK_FIGHTING);
    const item_def *w = you.weapon();
    add(w ? item_attack_skill(*w) : SK_UNARMED_COMBAT);
    add(SK_DODGING);
    add(SK_ARMOUR);
    if (you.shield())
        add(SK_SHIELDS);
    return v;
}

// Comparable score: value of surviving longer + value of killing faster, both in
// rounds vs the archetype. AC/EV/SH/HP auto-weight via die_rounds; weapon via kill.
// Default w_kill=20 >> w_survive=1: a fixed point-chunk moves killR (~0.1-0.3 rounds)
// far less than dieR (~1-4 rounds), so killR must be weighted up to let offense
// compete -- a MiFi should value ending fights faster. NOTE: this ratio is calibrated
// to current magnitudes, not depth-stable (relative %-deltas would be). Tune via
// AP_SKW_KILL / AP_SKW_SURVIVE.
static double _skill_score(const skill_benefit &b)
{
    proj_stats cur, proj;
    cur.dieR = b.die_cur;   cur.killR = b.kill_cur;
    proj.dieR = b.die_proj; proj.killR = b.kill_proj;
    return _proj_score(cur, proj, 0);
}

// The skill currently receiving the most training (the 100% focus, or the top
// auto-training share) -- the dump's NOW marker.
static skill_type _current_trained_skill()
{
    skill_type best = SK_NONE;
    unsigned int bestw = 0;
    for (int i = 0; i < NUM_SKILLS; ++i)
    {
        const skill_type s = (skill_type) i;
        if (you.training[s] > bestw) { bestw = you.training[s]; best = s; }
    }
    return best;
}

// AUTO-SWITCHER (default ON; AP_NO_AUTO_SKILLS disables). Pick the single
// highest-scoring allowed skill and train it at 100%. The recompute cadence/gate is
// owned by autopilot_recompute_projections; this just re-picks + sets training.
static void _maybe_switch_skill()
{
    if (getenv("AP_NO_AUTO_SKILLS") || !you.on_current_level)
        return;
    const spawn_pop &P = _spawn_population();
    const unsigned int N = _project_xp_n();
    static skill_type s_last_focus = SK_NONE;
    static unsigned int gen = ~0u;          // B1: clear hysteresis on a new game
    if (gen != s_game_gen) { gen = s_game_gen; s_last_focus = SK_NONE; }
    skill_type best = SK_NONE;
    double bestscore = -1e18, cur_score = -1e18;
    for (skill_type s : _allowed_skills())
    {
        const double sc = _skill_score(_project_skill(s, P, N));
        if (sc > bestscore) { bestscore = sc; best = s; }
        if (s == s_last_focus) cur_score = sc;
    }
    if (best == SK_NONE)
        return;
    // HYSTERESIS: keep training the current focus unless another skill beats it by a clear
    // MARGIN. The raw best flips every recompute between the near-tied top skills (Axes /
    // Fighting / Dodging scores sit within ~1-2 of each other and re-order as we level), so
    // training "the best" thrashed across all three (9 switches in 2000 turns) and split XP
    // so NONE reached its breakpoint -- the bot then could not land hits and missed a 16-HP
    // iguana to death at D:3 XL4. Committing until genuinely dominated concentrates XP so a
    // skill actually reaches its accuracy/DPR payoff. AP_SKILL_MARGIN overrides the default.
    static const double margin = []{
        const char *e = getenv("AP_SKILL_MARGIN"); double v = e ? atof(e) : 1.5;
        return v > 0 ? v : 1.5;
    }();
    skill_type focus = best;
    if (s_last_focus != SK_NONE && best != s_last_focus
        && bestscore < cur_score + margin)
    {
        focus = s_last_focus;          // not clearly better -> stay, don't split XP
    }
    you.auto_training = false;
    for (int i = 0; i < NUM_SKILLS; ++i)
        you.train[(skill_type) i] = TRAINING_DISABLED;
    you.train[focus] = TRAINING_ENABLED;
    reset_training();
    if (focus != s_last_focus)
    {
        _runlog("SKILL", "train 100%% %s (was %s)",
                skill_name(focus),
                s_last_focus == SK_NONE ? "engine" : skill_name(s_last_focus));
        s_last_focus = focus;
    }
}

// ===========================================================================
// ARMOR-BENEFIT PROJECTION + AUTO-FETCH/EQUIP
// (spec: docs/superpowers/specs/2026-06-04-armor-benefit-projection-design.md)
// Same spawn-weighted metric + dieR survivability translation as the skill projection. For
// every armour slot, enumerate the realistic candidate pieces we KNOW exist
// anywhere in the dungeon (stash tracker, minus shop stock + inventory), project
// equipping each (AC/EV/SH via the engine getters), pick a per-slot winner, render
// the table, and (when safe) fetch + equip the best. Recomputed only on real
// triggers (new identified armour seen / branch change / cadence) and CACHED.
// ===========================================================================

struct arm_res { int rf = 0, rc = 0, re = 0, rp = 0; };
static arm_res _arm_res(const item_def &it)
{
    arm_res r;
    r.rf = max(0, get_armour_res_fire(it, true));
    r.rc = max(0, get_armour_res_cold(it, true));
    r.re = max(0, get_armour_res_elec(it, true));
    r.rp = get_armour_res_poison(it, true) > 0 ? 1 : 0;
    return r;
}

// --- analytic deltas for the EMPTY-slot case (the occupied case uses the exact
//     content-swap below). All replicate the player.cc formulas verbatim. ---

// AC (plain points) a piece adds: base skill-scaled AC + enchant (+ protection ego).
// Shields add SH, not AC -- except the protection ego.
static int _proj_ac_contrib(const item_def &it)
{
    if (get_armour_slot(it) == SLOT_OFFHAND)
        return it.brand == SPARM_PROTECTION ? 3 : 0;
    int ac = (you.base_ac_from(it, 100) + it.plus * 100) / 100;
    if (it.brand == SPARM_PROTECTION)
        ac += 3;
    return ac;
}
// Shield SH (raw = player_shield_class(1,false) units) of a shield: _sh_from_shield.
static int _proj_shield_raw_sh(const item_def &sh)
{
    const int base_shield = property(sh, PARM_AC) * 2;
    int s = base_shield * 50;
    s += base_shield * you.skill(SK_SHIELDS, 5) / 2;
    s += sh.plus * 200;
    s += you.skill(SK_SHIELDS, 38);
    s += 3 * 38;
    s += you.dex() * 38 * (base_shield + 13) / 26;
    return s / 100;
}
// EV penalty (scaled x100) of wearing a shield: adjusted_shield_penalty(scale=100).
static int _proj_shield_ev_pen(const item_def &sh)
{
    const int base = -property(sh, PARM_EVASION) / 10;
    return 2 * base * base * (270 - you.skill(SK_SHIELDS, 10)) * 100
           / (25 + 5 * you.strength()) / 270;
}
// EV penalty (scaled x100) of wearing a body armour: adjusted_body_armour_penalty(100).
static int _proj_body_ev_pen(const item_def &body)
{
    const int base = max(0, -property(body, PARM_EVASION) / 10
                            - (int) you.get_mutation_level(MUT_STURDY_FRAME) * 2);
    return 2 * base * base * (450 - you.skill(SK_ARMOUR, 10)) * 100
           / (5 * (you.strength() + 3)) / 450;
}

// Projected stats + survivability of equipping `cand` into `slot`. `worn` = the
// piece currently in that slot (nullptr if empty).
struct arm_proj
{
    int ac = 0, ev = 0, sh = 0;          // projected, for display (plain points)
    int ac_cur = 0, ev_cur = 0, sh_cur = 0;
    double dieR_cur = 0, dieR_proj = 0;
    arm_res rnew;                        // net-new resist pips vs the worn piece
    double score = 0;
};
static arm_proj _project_armour(const item_def &cand, equipment_slot slot,
                                const spawn_pop &P, item_def *worn)
{
    arm_proj p;
    const int hp = get_real_hp(true, false);
    p.ac_cur = you.armour_class_scaled(100) / 100;
    p.ev_cur = you.evasion_scaled(100) / 100;
    p.sh_cur = player_displayed_shield_class();
    // spawn-weighted dieR at our LIVE defences (the current loadout's whole-level survival)
    p.dieR_cur = _pop_dieR(P, hp, p.ac_cur, you.evasion_scaled(100),
                           player_shield_class(1, false));
    const arm_res rw = worn ? _arm_res(*worn) : arm_res();

    if (worn)
    {
        // Borrow the worn slot: overwrite its contents with the candidate, keeping
        // the equip-state fields so you.equipment stays consistent, read the engine
        // getters (which read the worn item LIVE -- exact AC/EV/SH/block), restore.
        // No equip events / messages / cache rebuild -> safe & RNG-free.
        const item_def saved = *worn;
        item_def tmp = cand;
        tmp.pos = saved.pos; tmp.link = saved.link;
        tmp.slot = saved.slot; tmp.quantity = saved.quantity;
        *worn = tmp;
        p.ac = you.armour_class_scaled(100) / 100;
        p.ev = you.evasion_scaled(100) / 100;
        p.sh = player_displayed_shield_class();
        p.dieR_proj = _pop_dieR(P, hp, p.ac, you.evasion_scaled(100),
                                player_shield_class(1, false));   // swapped item is live
        *worn = saved;
    }
    else
    {
        int ac_plain = p.ac_cur + _proj_ac_contrib(cand);
        int ev_scaled = you.evasion_scaled(100);
        int raw_sh = player_shield_class(1, false);
        if (slot == SLOT_BODY_ARMOUR)
            ev_scaled -= _proj_body_ev_pen(cand);
        else if (slot == SLOT_OFFHAND)
        {
            raw_sh += _proj_shield_raw_sh(cand);
            ev_scaled -= _proj_shield_ev_pen(cand);
        }
        ev_scaled = max(0, ev_scaled);
        p.ac = ac_plain;
        p.ev = ev_scaled / 100;
        p.sh = raw_sh / 2;                                 // displayed SH
        p.dieR_proj = _pop_dieR(P, hp, ac_plain, ev_scaled, raw_sh);
    }

    const arm_res rc = _arm_res(cand);
    p.rnew.rf = max(0, rc.rf - rw.rf); p.rnew.rc = max(0, rc.rc - rw.rc);
    p.rnew.re = max(0, rc.re - rw.re); p.rnew.rp = max(0, rc.rp - rw.rp);
    const int net = p.rnew.rf + p.rnew.rc + p.rnew.re + p.rnew.rp;
    proj_stats cur, proj;
    cur.dieR = p.dieR_cur;   proj.dieR = p.dieR_proj;
    cur.killR = proj.killR = 0;                 // armour does not change our DPR
    p.score = _proj_score(cur, proj, net);
    return p;
}

// Project wielding `cand` (a melee weapon): content-swap the wielded item, read our
// offense via the live getters, restore. A TWO-HANDER drops the offhand, so when a shield
// is worn we analytically zero its SH and add back its EV penalty before computing dieR.
static proj_stats _project_weapon_stats(const item_def &cand, const spawn_pop &P,
                                        item_def *wielded)
{
    proj_stats s;
    s.hp = get_real_hp(true, false);
    const bool two = (you.hands_reqd(cand) == HANDS_TWO);
    const item_def *off = you.shield();
    const bool lose_shield = two && off;

    // FEATURE-11: capture a base-damage-multiplying brand (heavy x9/5) in the projected DPR;
    // 1.0 for every other brand. weapon_adjust_delay (speed/heavy) is already captured by the
    // live you.melee_attack_delay() the swap reads.
    s_proj_base_dmg_mult = (get_weapon_brand(cand) == SPWPN_HEAVY) ? 9.0 / 5.0 : 1.0;
    if (wielded)
    {
        const item_def saved = *wielded;
        item_def tmp = cand;
        tmp.pos = saved.pos; tmp.link = saved.link;
        tmp.slot = saved.slot; tmp.quantity = saved.quantity;
        *wielded = tmp;
        s.dpr = _our_raw_dpr();
        s.acc = _our_to_hit_pool();
        s.killR = _pop_killR(P);          // spawn-weighted, with the candidate weapon live
        *wielded = saved;
    }
    else
    {
        // Currently unarmed: no item_def to swap. Leave DPR/killR at current (no exact
        // projection) -- rare for our MiFi; the act-policy will still wield via fallback.
        s.dpr = _our_raw_dpr();
        s.killR = _pop_killR(P);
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
    s.dieR = _pop_dieR(P, s.hp, ac, ev_scaled, raw_sh);
    s_proj_base_dmg_mult = 1.0;             // FEATURE-11: never leak the brand mult to live combat
    return s;
}

// FEATURE-11: WEAPON BRAND SUITABILITY GATES (qw equipment-compare.lua weapon_value brand
// block, l.534-642), adapted to FEATURE-6 spawn-weighted scoring. Our content-swap projection
// reads the engine DPR getters, which capture base damage / enchant / slaying AND the SPEED &
// HEAVY *delay* multipliers (weapon_adjust_delay) -- but NOT brand-conditional damage / lifesteal /
// banish / smite-style effects (_our_perhit_damage uses property(PWPN_DAMAGE) raw, no
// brand_adjust_weapon_damage), so those brands are INVISIBLE to killR/dieR. This adds a per-brand
// score delta in _proj_score units (~one gear-swap point ≈ 1.0), weighting the population-dependent
// brands by the SHARE of susceptible spawns at the current branch:depth (Σ p_m over susceptible
// monsters via get_monster_data holiness/resists -- strictly better than qw's branch heuristic).
// Returns the score delta; sets *excluded for distortion (never auto-wielded) and *note (chip).
struct _brand_pop_shares { double undead_demon=0, living=0, pois_immune=0, drain_immune=0,
                                  fire_res=0, cold_res=0, elec_immune=0; };
static _brand_pop_shares _brand_shares(const spawn_pop &P)
{
    _brand_pop_shares s;
    for (size_t i = 0; i < P.mons.size(); ++i)
    {
        const monster_type mt = P.mons[i].mt;
        const double p = P.p[i];
        const mon_holy_type h = mons_class_holiness(mt);
        const bool undead = bool(h & MH_UNDEAD);
        const bool demonic = bool(h & MH_DEMONIC);
        const bool nonliving = bool(h & MH_NONLIVING);
        const bool plant = bool(h & MH_PLANT);
        const resists_t r = get_mons_class_resists(mt);
        if (undead || demonic)            s.undead_demon += p;
        // vampirizable (lifesteal): living blood -- not undead/demon/nonliving/plant (qw: not
        // undead_demon, we additionally exclude bloodless constructs/plants).
        if (!(undead || demonic || nonliving || plant)) s.living += p;
        // poison-immune: holiness undead/demon/nonliving OR intrinsic rPois>=3 (immunity).
        if (undead || demonic || nonliving || get_resist(r, MR_RES_POISON) >= 3)
            s.pois_immune += p;
        // negative-energy (draining) immune: undead/demon/nonliving (no living essence).
        if (undead || demonic || nonliving) s.drain_immune += p;
        if (get_resist(r, MR_RES_FIRE) >= 1)   s.fire_res += p;   // partial+ rF -> brand fire shaved
        if (get_resist(r, MR_RES_COLD) >= 1)   s.cold_res += p;
        if (get_resist(r, MR_RES_ELEC) >= 3)   s.elec_immune += p;
    }
    return s;
}
static double _weapon_brand_score(const item_def &it, const _brand_pop_shares &sh,
                                  bool *excluded, string *note)
{
    if (excluded) *excluded = false;
    if (note) *note = "";
    if (it.base_type != OBJ_WEAPONS)
        return 0.0;
    const brand_type b = get_weapon_brand(it);
    auto pct = [](double f){ return (int) (f * 100 + 0.5); };
    switch (b)
    {
    case SPWPN_DISTORTION:
        // qw returns -1,-1 (never auto-wield): unwield/hit self-banish & teleport risk.
        if (excluded) *excluded = true;
        if (note) *note = "distortion: excluded";
        return 0.0;
    case SPWPN_HOLY_WRATH:
        // Useless vs living; bonus only ∝ undead+demon share at depth (≈0 on early D).
        if (note) *note = make_stringf("holy: x%.2f (undead+demon %d%%)",
                                       sh.undead_demon, pct(sh.undead_demon));
        return 5.0 * sh.undead_demon;
    case SPWPN_VAMPIRISM:
        // Survival lifesteal ∝ living (vampirizable) share; zero vs undead/demon/construct.
        if (note) *note = make_stringf("vampiric: x%.2f (living %d%%)",
                                       sh.living, pct(sh.living));
        return 5.0 * sh.living;
    case SPWPN_DRAINING:
        if (note) *note = make_stringf("draining: x%.2f (drainable %d%%)",
                                       1.0 - sh.drain_immune, pct(1.0 - sh.drain_immune));
        return 0.75 * (1.0 - sh.drain_immune);
    case SPWPN_VENOM:
        if (note) *note = make_stringf("venom: x%.2f (poisonable %d%%)",
                                       1.0 - sh.pois_immune, pct(1.0 - sh.pois_immune));
        return 0.5 * (1.0 - sh.pois_immune);
    case SPWPN_PAIN:
        // Scales with Necromancy spell power -- a Trog MiFi has none, so no extra value.
        if (note) *note = "pain: no necromancy (x0)";
        return 0.0;
    case SPWPN_ANTIMAGIC:
        // Neutral for a no-MP Trog MiFi (no god MP to starve); small intel value vs casters.
        if (note) *note = "antimagic: neutral (no MP)";
        return 0.0;
    case SPWPN_FLAMING:
        if (note) *note = make_stringf("flaming: x%.2f (rF spawns %d%%)",
                                       1.0 - sh.fire_res, pct(sh.fire_res));
        return 0.75 * (1.0 - sh.fire_res);
    case SPWPN_FREEZING:
        if (note) *note = make_stringf("freezing: x%.2f (rC spawns %d%%)",
                                       1.0 - sh.cold_res, pct(sh.cold_res));
        return 0.75 * (1.0 - sh.cold_res);
    case SPWPN_ELECTROCUTION:
        if (note) *note = make_stringf("electrocution: x%.2f", 1.0 - sh.elec_immune);
        return 0.75 * (1.0 - sh.elec_immune);
    case SPWPN_HEAVY:
        // Both halves now captured in killR: the x3/2 delay via you.melee_attack_delay AND the
        // x9/5 base damage via s_proj_base_dmg_mult in _project_weapon_stats -> no flat bonus.
        if (note) *note = "heavy: x1.8 dmg (in DPR)";
        return 0.0;
    case SPWPN_SPEED:
        // The 2/3 attack-delay IS captured by the content-swap (you.melee_attack_delay).
        if (note) *note = "speed: in DPR";
        return 0.0;
    case SPWPN_PROTECTION:
        if (note) *note = "protection: +AC on hit";
        return 0.5;
    case SPWPN_SPECTRAL:
        if (note) *note = "spectral: twin";
        return 4.0;
    case SPWPN_PENETRATION:
        if (note) *note = "penetration";
        return 1.5;
    case SPWPN_ACID:
        if (note) *note = "acid";
        return 1.5;
    default:
        return 0.0;
    }
}

// =====================  UNIFIED PROJECTION MODEL  =========================
// One renderer for every benefit domain (skills, each armour slot, weapon,
// jewellery). A `proj_domain` is one table with one winner; `proj_cand` is one
// option (a skill, or a known gear piece); `proj_winner` is what the act-policy
// fetches/equips/trains. Skills inject +N skill-points (_project_skill); gear uses
// the content-swap / analytic projection (armour/weapon); jewellery uses the
// _jewellery_score heuristic (its stat effects are invisible to a content-swap).
// =========================================================================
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
    bool       worn = false;         // currently equipped -> shown as a baseline row, never a winner
    equipment_slot slot = SLOT_UNUSED;
    // projection results
    proj_stats cur, proj;
    arm_res    rnew;                 // net-new resist pips (armour)
    int        net_res = 0;
    double     heur = 0;             // jewellery heuristic value
    double     score = 0;
    // FEATURE-11: weapon-brand suitability gate. ego_note is a short chip describing the
    // brand adjustment applied to `score` ("distortion: excluded", "holy: x0.05 here", ...);
    // excluded hard-bars a brand from ever being the winner (distortion: self-banish risk).
    string     ego_note;
    bool        excluded = false;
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

// A domain = one table with one winner. Gear domains carry their equipment slot. NOTE:
// plain aggregate (no default member initializers) so the AP_DOMAINS[] brace-init works
// under -std=c++11; a missing `slot` value-initializes to SLOT_UNUSED (enum value 0).
struct proj_domain
{
    proj_kind      kind;
    const char    *title;            // "SKILLS", "ARMOUR / Body", "WEAPON", "JEWELLERY / Ring"
    equipment_slot slot;             // SLOT_UNUSED for non-slot domains (skills, weapon)
};

// All domains, render order. Offhand (shield) is an armour slot. Weapon excludes ranged
// + magic staves. Two jewellery slot-types: Ring, Amulet.
static const int AP_NDOM = 10;       // skills + 6 armour slots + weapon + ring + amulet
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
static_assert(sizeof(AP_DOMAINS)/sizeof(AP_DOMAINS[0]) == AP_NDOM,
              "AP_DOMAINS size != AP_NDOM");

// One cached rendered table string + winner per domain, recomputed on real triggers
// (see autopilot_recompute_projections) and concatenated by the dump.
static string       s_dom_table[AP_NDOM];
static proj_winner  s_dom_winner[AP_NDOM];
static bool         s_dom_has_winner[AP_NDOM];

// FEATURE-2: a STRUCTURED mirror of each rendered domain table, filled by _render_domain
// in the SAME pass (so the numbers/marks match the text table exactly) and serialized into
// state.json by _ap_write_handoff_state. One dom_json per AP domain.
struct dom_row
{
    string name;
    string loc;                 // "worn"/"pack"/level id, or "" for skills
    bool   worn = false;        // currently equipped/wielded -> baseline row
    bool   ided = true;         // false => unid floor piece (info only, no numbers)
    double dieR = 0, killR = 0; // PROJECTED values (the WITH-this-option numbers)
    double score = 0;
    string mark;                // "would_train"/"would_wear"/"would_wield"/"worn"/""
    string ego_note;            // FEATURE-11: weapon-brand suitability chip ("" if none)
};
struct dom_json
{
    string domain;              // dom.title, e.g. "SKILLS" / "ARMOUR / Body"
    string kind;                // "skill"/"armour"/"weapon"/"jewel"
    vector<dom_row> rows;
};
static dom_json     s_dom_json[AP_NDOM];

// FEATURE-7: the handoff reason carried from _ap_handoff into the next state.json
// write (empty for a plain Ctrl-D/Ctrl-V refresh, which is not a handoff). The
// dashboard no longer reads latest.txt verbatim -- the decision is emitted as a
// structured "decision" key instead -- so the latest.txt body is no longer cached here.
static string       s_pending_handoff_reason;
// QA-7: the structured trigger code (AP_HANDOFF_*) of the pending handoff, carried
// alongside s_pending_handoff_reason so handoff.trigger / advice / resume read the
// stable code instead of re-parsing the prose. Empty for a plain Ctrl-D/Ctrl-V refresh.
static string       s_pending_handoff_trigger;

// FEATURE-7: session handoff-history. One record appended at EACH handoff (in
// _ap_handoff), serialized into state.json's "history" key (newest-first) and mirrored
// into you.props so the timeline survives a save/reload (like the nav-memory). Capped to
// the last AP_HISTORY_CAP to bound memory.
struct handoff_record
{
    int    turn = 0;
    string place;
    string reason;
    string trigger;
    int    hp = 0, mhp = 0, hp_pct = 0;
    string top_threat;
};
static vector<handoff_record> s_handoff_history;
static const size_t AP_HISTORY_CAP = 200;

// A known gear item, from inventory or the whole-dungeon stash search.
// `where` is the physical location (level + coord) so the true-move can fetch it;
// for inventory items `where` is just our position (never materialised).
struct known_item { item_def it; level_pos where; bool in_inv; };

// Everything ever seen + inventory: the SAME query the Ctrl-F ".." search uses
// (StashTrack.get_matching_stashes over all levels), which is robust where
// ST_ItemIterator dies early. Match-all pattern; shop stock excluded.
static void _all_known_items(vector<known_item> &out)
{
    for (int i = 0; i < ENDOFPACK; ++i)
        if (you.inv[i].defined())
            out.push_back({ you.inv[i], level_pos(level_id::current(), you.pos()), true });

    text_pattern matchall(".", true);                 // matches every (non-empty) name
    vector<stash_search_result> res;
    StashTrack.get_matching_stashes(matchall, res);    // all levels, "everything seen"
    for (const stash_search_result &r : res)
        if (r.item.defined() && !r.shop)               // skip shop stock + features
            out.push_back({ r.item, r.pos, false });   // r.pos = level_pos (level + coord)
}

static bool _melee_weapon_cand(const item_def &it)
{
    return it.base_type == OBJ_WEAPONS && is_melee_weapon(it) && !is_range_weapon(it);
}

// Build the candidate list for a domain (identity + dedup; projection done in
// _project_cand). Skills: the _allowed_skills() set. Gear: filter the known set by base
// type / slot / melee-ness, then dedup (artefacts each; else one per dedup-key keeping
// highest enchant; identified supersedes unid). Includes UN-identified floor pieces (at
// +0/no-ego, INFO ONLY -- never acted on) so the table shows everything ever seen.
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

    // The `matches` predicate skips equipped items, so the currently-worn/wielded piece(s)
    // would otherwise never get a row. Add them explicitly (flagged `worn`) so the table
    // lists the baseline being compared against as a row instead of only naming it in the
    // header. Worn rows are excluded from winner selection in _render_domain.
    {
        vector<item_def*> wornv;
        if (dom.kind == PK_WEAPON)
        {
            if (item_def *w = you.weapon())
                wornv.push_back(w);
        }
        else if (dom.kind == PK_ARMOUR || dom.kind == PK_JEWEL)
        {
            for (item_def *w : you.equipment.get_slot_items(dom.slot))
                if (w)
                    wornv.push_back(w);
        }
        for (item_def *w : wornv)
        {
            proj_cand c; c.kind = dom.kind; c.slot = dom.slot;
            c.disp = *w; c.real = *w; c.in_inv = true; c.worn = true;
            c.where = level_pos(level_id::current(), you.pos());
            c.ided = w->is_identified();
            out.push_back(c);
        }
    }
    return out;
}

static int _jewellery_score(const item_def &it);   // defined below (~2884); heuristic
static double _jewel_value(const item_def &it);     // hybrid: real proj_score, else heuristic
static double _jewel_worn_value(const item_def &it); // value LOST removing a worn jewel
static double _jewel_swap_gain(const item_def &cand, equipment_slot slot); // true resulting-loadout gain
static bool _jewel_actionable(equipment_slot slot, const item_def &it);  // defined below
static item_def *_weakest_worn_jewel(equipment_slot slot);              // defined below
static bool _same_piece(const item_def &x, const item_def &w);          // defined below

// Kind-dispatched projection filling cur/proj/score for one candidate. PK_SKILL injects
// +N skill-points; PK_ARMOUR uses the content-swap/analytic _project_armour. PK_WEAPON
// uses the content-swap _project_weapon_stats; PK_JEWEL uses the _jewellery_score heuristic.
static void _project_cand(const proj_domain &dom, proj_cand &c,
                          const spawn_pop &P, unsigned int N, item_def *worn)
{
    if (c.kind == PK_SKILL)
    {
        const skill_benefit b = _project_skill(c.sk, P, N);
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
        // Most ring/amulet effects (slaying/str/resist) are baked into you.stat[] at equip
        // time, invisible to a content-swap -> ranked by the heuristic (the score column).
        // BUT rings of protection/evasion give a flat AC/EV we CAN apply analytically, so
        // the table can show their real SURVIVAL value (dieR) alongside str/other rings
        // (which correctly show no dieR change). Marginal model: this ring's AC/EV added on
        // top of current defences (worn rows skipped -- already included in cur).
        c.cur  = _read_stats(P);   // live state (with everything currently worn)
        c.proj = c.cur;
        int dstr=0, ddex=0, dac=0, dev=0, dslay=0;
        const bool combat = _jewel_combat_deltas(c.real, dstr, ddex, dac, dev, dslay);
        if (combat)
        {
            // Columns = this ring's marginal effect, WITHOUT it -> WITH it. Candidate
            // (live excludes it): without=live, with=live+ring. Worn (live includes it):
            // without=live-ring, with=live -- so a worn ring's row shows what it is currently
            // buying. _stats_with_jewel reads the REAL getters under the stat shift, so
            // strength's EV-penalty effect (-> dieR) AND damage (-> killR) are both exact.
            const int mWo = c.worn ? -1 : 0;
            const int mWi = c.worn ?  0 : 1;
            c.cur  = _stats_with_jewel(P, mWo*dstr, mWo*ddex, mWo*dac, mWo*dev, mWo*dslay);
            c.proj = _stats_with_jewel(P, mWi*dstr, mWi*ddex, mWi*dac, mWi*dev, mWi*dslay);
        }
        c.heur = _jewellery_score(c.real);
        // HYBRID score: combat rings by the real projection (same dieR+killR units as the
        // armour/weapon domains); resist/utility rings (rPois/rF/willpower/reflection/...) by
        // the heuristic. _jewel_value mirrors this for the actionability / weakest-worn checks.
        c.score = combat ? _proj_score(c.cur, c.proj, 0) : c.heur;
        return;
    }
    if (c.kind == PK_WEAPON)
    {
        c.cur  = _read_stats(P);
        c.proj = _project_weapon_stats(c.disp, P, worn /* = you.weapon() */);
        c.score = _proj_score(c.cur, c.proj, 0);
        // FEATURE-11: brand suitability gate. The content-swap above misses brands whose
        // effect isn't raw melee DPR (distortion/holy/vampiric/venom/draining/heavy/...).
        // Adjust score by the candidate's brand value MINUS the worn weapon's (marginal model,
        // same as armour/jewel deltas: keeping a vampiric axe shouldn't be undone by a plain
        // higher-base axe's tiny killR edge), and stamp the ego_note chip + exclusion flag.
        const _brand_pop_shares sh = _brand_shares(P);
        bool excl = false; string note;
        const double cand_b = _weapon_brand_score(c.real, sh, &excl, &note);
        c.ego_note = note; c.excluded = excl;
        if (!c.worn)
        {
            double worn_b = 0.0;
            if (worn) worn_b = _weapon_brand_score(*worn, sh, nullptr, nullptr);
            c.score += cand_b - worn_b;
        }
        return;
    }
    // PK_ARMOUR: content-swap projection (exact occupied-slot swap; analytic if empty).
    c.cur = _read_stats(P);
    const arm_proj p = _project_armour(c.disp, dom.slot, P, worn);
    c.proj = c.cur;
    c.proj.ac = p.ac; c.proj.ev = p.ev; c.proj.sh = p.sh; c.proj.dieR = p.dieR_proj;
    c.cur.ac = p.ac_cur; c.cur.ev = p.ev_cur; c.cur.sh = p.sh_cur; c.cur.dieR = p.dieR_cur;
    c.rnew = p.rnew;
    c.net_res = p.rnew.rf + p.rnew.rc + p.rnew.re + p.rnew.rp;
    c.score = p.score;          // _project_armour already scored it via _proj_score
}

// Render ONE domain block: a slot/weapon header line, a column header, one row per
// candidate, the winner marked. Fills `winner` (identified, beats baseline). The shared
// metric line is emitted ONCE by the dump driver, not here.
static string _render_domain(const proj_domain &dom, vector<proj_cand> &cands,
                             const spawn_pop &P, bool &have_winner, proj_winner &winner,
                             dom_json *jout = nullptr)
{
    (void) P;
    have_winner = false;
    // FEATURE-2: reset the structured mirror; rows pushed alongside each text row below
    // so the JSON carries the SAME numbers/marks the table prints.
    if (jout)
    {
        jout->domain = dom.title;
        jout->kind = dom.kind == PK_SKILL  ? "skill"
                   : dom.kind == PK_WEAPON ? "weapon"
                   : dom.kind == PK_JEWEL  ? "jewel" : "armour";
        jout->rows.clear();
    }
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
            if (jout)
            {
                dom_row r;
                r.name = skill_name(c.sk);
                r.dieR = c.proj.dieR; r.killR = c.proj.killR; r.score = c.score;
                r.mark = (int) i==wi ? "would_train" : "";
                jout->rows.push_back(r);
            }
        }
        if (wi >= 0)
        {
            have_winner = true; winner.kind = PK_SKILL; winner.sk = cands[wi].sk;
            winner.gain = cands[wi].score;
        }
        return body;
    }

    // --- gear domains --- the currently-worn/wielded piece(s) are listed as `[worn]` rows
    // (added in _enumerate_domain), not named in the header.
    body += make_stringf("\n%s\n", dom.title);

    if (dom.kind == PK_JEWEL)
    {
        body += make_stringf("  %-26s %-10s %-8s %-8s %-12s %-12s %8s\n",
                    "option", "loc", "AC", "EV", "dieR", "killR", "score");
        // Winner = highest-scoring non-worn IDED candidate that is ACTUALLY wearable (slot
        // free or it out-scores the weakest worn jewel). Without the actionability gate a
        // ring behind a full, higher-scoring slot (e.g. +6 ring of strength behind worn
        // protection+evasion) was falsely marked "would wear" though it never gets equipped.
        // Winner = the non-worn IDED candidate with the highest TRUE swap gain (resulting loadout
        // vs current). Antisymmetric, so it never ping-pongs; gain is comparable to armour/weapon.
        int wi=-1; double wbest=0.0001;
        for (size_t i=0;i<cands.size();++i)
            if (!cands[i].worn && cands[i].ided)
            {
                const double g = _jewel_swap_gain(cands[i].real, dom.slot);
                if (g > wbest) { wbest=g; wi=(int) i; }
            }
        for (size_t i=0;i<cands.size();++i)
        {
            const proj_cand &c = cands[i];
            const string loc = c.worn ? "worn" : c.in_inv ? "pack" : c.where.id.describe();
            if (!c.ided) { body += make_stringf("  %-26s %-10s [unid -- grabbed on explore]\n",
                                c.disp.name(DESC_PLAIN).c_str(), loc.c_str());
                if (jout) { dom_row r; r.name = c.disp.name(DESC_PLAIN); r.loc = loc;
                            r.ided = false; jout->rows.push_back(r); }
                continue; }
            const char *mark = c.worn ? "  [worn]"
                             : ((int) i==wi ? "  <- would wear" : "");
            body += make_stringf("  %-26s %-10s %-8s %-8s %-12s %-12s %8.0f%s\n",
                        c.real.name(DESC_PLAIN).c_str(), loc.c_str(),
                        fI(c.cur.ac,c.proj.ac).c_str(), fI(c.cur.ev,c.proj.ev).c_str(),
                        fL(c.cur.dieR,c.proj.dieR).c_str(), fL(c.cur.killR,c.proj.killR).c_str(),
                        c.score, mark);
            if (jout)
            {
                dom_row r;
                r.name = c.real.name(DESC_PLAIN); r.loc = loc; r.worn = c.worn;
                r.dieR = c.proj.dieR; r.killR = c.proj.killR; r.score = c.score;
                r.mark = c.worn ? "worn" : ((int) i==wi ? "would_wear" : "");
                jout->rows.push_back(r);
            }
        }
        if (wi>=0){ have_winner=true; winner.kind=PK_JEWEL; winner.slot=dom.slot;
                    winner.it=cands[wi].real; winner.where=cands[wi].where; winner.gain=wbest; }
        if (getenv("AP_EQUIP_DIAG"))
        {
            const item_def *weak = _weakest_worn_jewel(dom.slot);
            for (size_t i=0;i<cands.size();++i)
            {
                const proj_cand &c = cands[i];
                if (!c.ided) continue;
                _runlog("EQDIAG", "%s | %s add=%.3f worn=%.3f c.score=%.3f%s%s",
                    dom.title, c.real.name(DESC_PLAIN).c_str(),
                    _jewel_value(c.real), _jewel_worn_value(c.real), c.score,
                    c.worn?" [worn]":((int)i==wi?" <-WIN":""),
                    (weak && _same_piece(*weak, c.real)) ? " {weakest-worn}" : "");
            }
        }
        return body;
    }

    // PK_ARMOUR / PK_WEAPON numeric blocks.
    const bool wpn = (dom.kind == PK_WEAPON);
    body += wpn
        ? make_stringf("  %-26s %-7s %-7s %-12s %8s\n","option","DPR","acc","killR","score")
        : make_stringf("  %-26s %-8s %-8s %-8s %-12s %8s\n","option","AC","EV","SH","dieR","score");
    // FEATURE-11: `excluded` (distortion) candidates never win, however high their raw DPR.
    int wi=-1; double wbest=0.0001;
    for (size_t i=0;i<cands.size();++i)
        if (!cands[i].worn && cands[i].ided && !cands[i].excluded
            && cands[i].score > wbest) { wbest=cands[i].score; wi=(int) i; }
    for (size_t i=0;i<cands.size();++i)
    {
        const proj_cand &c = cands[i];
        const string loc = c.worn ? "worn" : c.in_inv ? "pack" : c.where.id.describe();
        if (!c.ided){ body += make_stringf("  %-26s [%s, unid -- assume +0; grabbed on explore]\n",
                            c.disp.name(DESC_PLAIN).c_str(), loc.c_str());
            if (jout) { dom_row r; r.name = c.disp.name(DESC_PLAIN); r.loc = loc;
                        r.ided = false; jout->rows.push_back(r); }
            continue; }
        const char *mark = c.worn ? "  [worn]"
                         : ((int) i==wi ? (wpn ? "  <- would wield" : "  <- would wear") : "");
        // FEATURE-11: weapon-brand chip ("excluded: distortion" / "vampiric: x0.90 (living 90%)").
        const string egotag = (wpn && !c.ego_note.empty())
                            ? (string("  [") + c.ego_note + "]") : string();
        if (wpn)
            body += make_stringf("  %-26s %-7s %-7s %-12s %+8.2f%s%s\n",
                        c.real.name(DESC_PLAIN).c_str(),
                        fL(c.cur.dpr,c.proj.dpr).c_str(), fI(c.cur.acc,c.proj.acc).c_str(),
                        fL(c.cur.killR,c.proj.killR).c_str(), c.score, mark, egotag.c_str());
        else
        {
            string res;
            if (c.rnew.rf) res+="rF+";
            if (c.rnew.rc) res+="rC+";
            if (c.rnew.re) res+="rE+";
            if (c.rnew.rp) res+="rP+";
            body += make_stringf("  %-26s %-8s %-8s %-8s %-12s %+8.2f %s%s\n",
                        c.real.name(DESC_PLAIN).c_str(),
                        fI(c.cur.ac,c.proj.ac).c_str(), fI(c.cur.ev,c.proj.ev).c_str(),
                        fI(c.cur.sh,c.proj.sh).c_str(), fL(c.cur.dieR,c.proj.dieR).c_str(),
                        c.score, res.c_str(), mark);
        }
        if (jout)
        {
            dom_row r;
            r.name = c.real.name(DESC_PLAIN); r.loc = loc; r.worn = c.worn;
            r.dieR = c.proj.dieR; r.killR = c.proj.killR; r.score = c.score;
            r.mark = c.worn ? "worn"
                   : ((int) i==wi ? (wpn ? "would_wield" : "would_wear") : "");
            if (wpn) r.ego_note = c.ego_note;       // FEATURE-11 weapon-brand chip
            jout->rows.push_back(r);
        }
    }
    if (wi>=0){ have_winner=true; winner.kind=dom.kind; winner.slot=dom.slot;
                winner.it=cands[wi].real; winner.where=cands[wi].where; winner.gain=cands[wi].score; }
    if (getenv("AP_EQUIP_DIAG") && wpn)
        for (size_t i=0;i<cands.size();++i)
        {
            const proj_cand &c = cands[i];
            if (!c.ided) continue;
            _runlog("EQDIAG", "%s | %s dpr %.2f->%.2f killR %.3f->%.3f score %+.3f [%s]%s berserk=%d",
                dom.title, c.real.name(DESC_PLAIN).c_str(),
                c.cur.dpr, c.proj.dpr, c.cur.killR, c.proj.killR, c.score,
                c.ego_note.empty()?"-":c.ego_note.c_str(),
                c.worn?" [worn]":((int)i==wi?(c.excluded?" <-EXCL":" <-WIN"):""), (int) you.berserk());
        }
    if (getenv("AP_EQUIP_DIAG") && !wpn)
        for (size_t i=0;i<cands.size();++i)
        {
            const proj_cand &c = cands[i];
            if (!c.ided) continue;
            _runlog("EQDIAG", "%s | %s AC %d->%d EV %d->%d dieR %.3f->%.3f resNEW(%s%s%s%s) score %+.3f%s",
                dom.title, c.real.name(DESC_PLAIN).c_str(),
                c.cur.ac, c.proj.ac, c.cur.ev, c.proj.ev, c.cur.dieR, c.proj.dieR,
                c.rnew.rf?"F":"", c.rnew.rc?"C":"", c.rnew.re?"E":"", c.rnew.rp?"P":"",
                c.score, c.worn?" [worn]":((int)i==wi?" <-WIN":""));
        }
    return body;
}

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

// Recompute every domain's cached table + winner. All domains (skills, the 6 armour slots,
// weapon, ring, amulet) are live; each candidate is projected by its kind in _project_cand.
static void _recompute_all_domains()
{
    if (!you.on_current_level)
        return;
    const spawn_pop &P = _spawn_population();
    const unsigned int N = _project_xp_n();
    vector<known_item> known; _all_known_items(known);
    for (int di=0; di<AP_NDOM; ++di)
    {
        const proj_domain &dom = AP_DOMAINS[di];
        vector<proj_cand> cands = _enumerate_domain(dom, known);
        item_def *worn = dom.kind==PK_SKILL  ? nullptr
                       : dom.kind==PK_WEAPON ? you.weapon()
                       : you.equipment.get_first_slot_item(dom.slot);
        for (proj_cand &c : cands)
            if (c.kind==PK_SKILL || c.ided)
                _project_cand(dom, c, P, N, worn);
        proj_winner w; bool hw=false;
        s_dom_table[di] = _render_domain(dom, cands, P, hw, w, &s_dom_json[di]);
        s_dom_has_winner[di] = hw; if (hw) s_dom_winner[di] = w;
    }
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

// Total identified potions of a type held (for reserve-aware spending).
static int _count_potion(potion_type pt)
{
    int n = 0;
    for (int i = 0; i < ENDOFPACK; ++i)
    {
        const item_def &it = you.inv[i];
        if (it.defined() && it.base_type == OBJ_POTIONS && it.is_identified()
            && it.sub_type == pt)
        {
            n += it.quantity;
        }
    }
    return n;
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

// A scroll whose BLIND read needs NO interactive menu/targeter -- so reading it unattended
// can never stall. The engine routes a blind read of enchant/brand/identify/amnesia (an
// uncancel item-menu, no c_choose_* Lua hook in this build) and BLINKING (a blink targeter)
// into a synchronous input loop that hangs headless/hand-driven play (item-use.cc SCR_*
// blind branches -> run_uncancel / controlled_blink). The autopilot reads the TRUE sub_type
// even while unidentified, so we just skip those. Teleport/fear/fog/noise/etc. stay readable
// -- which is what both the read-to-ID routine and the emergency gamble actually want.
static bool _unid_scroll_blind_safe(const item_def &it)
{
    switch (it.sub_type)
    {
    // The engine's interactive-scroll set (item-use.cc ~2590): each opens a targeter / item
    // menu on read, which stalls headless/hand-driven play. SCR_POISON additionally gases a
    // POISON CLOUD on us -- a blind read of it on D:1 self-poisoned and left the level
    // "partially explored" (autoexplore won't path through the lingering cloud). Never
    // blind-read any of these (teleport/fear/fog/noise/etc. stay readable).
    case SCR_ENCHANT_WEAPON:
    case SCR_BRAND_WEAPON:
    case SCR_ENCHANT_ARMOUR:
    case SCR_IDENTIFY:
    case SCR_AMNESIA:
    case SCR_BLINKING:
    case SCR_ACQUIREMENT:
    case SCR_POISON:
        return false;
    default:
        return true;
    }
}

static item_def *_find_unid_scroll()
{
    for (int i = 0; i < ENDOFPACK; ++i)
    {
        item_def &it = you.inv[i];
        if (it.defined() && it.base_type == OBJ_SCROLLS && !it.is_identified()
            && _unid_scroll_blind_safe(it))
        {
            return &it;
        }
    }
    return nullptr;
}

// The blind-safe unidentified scroll with the SMALLEST stack, or nullptr. The safe read-to-ID
// policy reads singletons first (a one-off utility is more useful identified than a
// duplicate of a big stack); reading any one IDs the whole type anyway.
static item_def *_find_smallest_unid_scroll()
{
    item_def *best = nullptr;
    for (int i = 0; i < ENDOFPACK; ++i)
    {
        item_def &it = you.inv[i];
        if (it.defined() && it.base_type == OBJ_SCROLLS && !it.is_identified()
            && _unid_scroll_blind_safe(it)
            && (!best || it.quantity < best->quantity))
        {
            best = &it;
        }
    }
    return best;
}

// FEATURE-5 (qw c_choose_identify): the best UNIDENTIFIED item to spend a scroll of IDENTIFY
// on, or nullptr. Priority mirrors qw's get_unidentified_item with our FEATURE-3 twist:
//   1. unid POTIONS first -- FEATURE-3 forbids blind-quaffing, so a scroll of identify is the
//      ONLY way an unknown potion ever becomes a KNOWN/usable item for the player (smallest
//      stack first: a singleton utility is worth more identified than a duplicate of a big
//      stack, and IDing one reveals the whole type anyway);
//   2. then unid scrolls we CANNOT safely BLIND-read (enchant/brand/poison/blinking/amnesia/
//      acquirement per _unid_scroll_blind_safe) -- those would stall an interactive menu /
//      gas a cloud if blind-read, so an identify scroll is the only safe reveal.
// Blind-SAFE unid scrolls are deliberately NOT targeted here: the blind-read step IDs them for
// free, so we never burn a finite identify scroll on something a free read already reveals.
static item_def *_find_identify_target()
{
    item_def *pot = nullptr, *scr = nullptr;
    for (int i = 0; i < ENDOFPACK; ++i)
    {
        item_def &it = you.inv[i];
        if (!it.defined() || it.is_identified())
            continue;
        if (it.base_type == OBJ_POTIONS)
        {
            if (!pot || it.quantity < pot->quantity)
                pot = &it;
        }
        else if (it.base_type == OBJ_SCROLLS && !_unid_scroll_blind_safe(it))
        {
            if (!scr || it.quantity < scr->quantity)
                scr = &it;
        }
    }
    return pot ? pot : scr;        // potions strictly before dangerous-to-blind-read scrolls
}

// One step toward target along the travel pathfinder, or CMD_NO_CMD if there
// is no reachable next step. Moving into a hostile resolves as an attack.
// Convert a UNIT step delta (from you.pos()) to a movement command, avoiding an ILLEGAL
// door diagonal: DCSS forbids a diagonal move INTO or OUT of a door tile (a door sits in a
// wall gap, so the two orthogonally-shared cells are walls -- the "squeeze" the LEGAL-BFS
// notes). Issuing the raw diagonal is silently refused (0 game turns), so the bot re-decides
// the same step forever and the spin watchdog suicides (peel_herd marched diagonally at an
// open door on a Lair:3 up-stair). When the diagonal is door-blocked, step ORTHOGONALLY
// toward the waypoint along whichever axis is open -- which lines us up to enter/leave the
// door orthogonally on the next step. Plain wall-corner diagonals stay legal (no guard).
static command_type _dir_cmd(const coord_def &d)
{
    if (d.x != 0 && d.y != 0
        && (feat_is_door(env.grid(you.pos() + d)) || feat_is_door(env.grid(you.pos()))))
    {
        auto open = [](const coord_def &c) {
            if (!in_bounds(c))
                return false;
            const dungeon_feature_type f = env.grid(c);
            return !feat_is_solid(f) && !feat_is_door(f)
                && f != DNGN_DEEP_WATER && f != DNGN_LAVA;
        };
        if (open(you.pos() + coord_def(d.x, 0))) return direction_to_command(d.x, 0);
        if (open(you.pos() + coord_def(0, d.y))) return direction_to_command(0, d.y);
        return CMD_NO_CMD;                  // both orthogonal approaches blocked -> yield
    }
    return direction_to_command(d.x, d.y);
}

static command_type _step_toward(const coord_def &target)
{
    if (target == you.pos())
        return CMD_NO_CMD;          // already here: a (0,0) "step" ASSERTs in
                                    // direction_to_command (crashed seed 4 when
                                    // _nearest_down_avoiding probed the stair we stood on)
    if (grid_distance(you.pos(), target) <= 1)
    {
        // Adjacent: step straight there. Diagonal moves between two wall corners are
        // LEGAL in DCSS (no orthogonal-blocking rule for the player), so there is no
        // "squeeze" to guard against -- trust the engine's own move legality. (A door
        // diagonal IS refused, though, so _dir_cmd reroutes that orthogonally.)
        return _dir_cmd(target - you.pos());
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
    // pathfind(RMODE_TRAVEL) usually returns the next ADJACENT step, but for some
    // far / awkward-to-reach targets it returns a non-adjacent waypoint; feeding that
    // to direction_to_command ASSERTs (travel.cc:1280) and crashes the game (seed 4
    // crashed routing to a far down-stair once _nearest_down_avoiding probed every
    // stair). Treat a non-unit step as "can't step there" instead of asserting.
    if (abs(d.x) > 1 || abs(d.y) > 1)
        return CMD_NO_CMD;
    return _dir_cmd(d);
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

// FEATURE-3: would _invoke(abil) actually fire right now? (Same guard, no action.) Lets a
// policy detect that it WOULD use a buff/escape ability and escalate to a handoff instead.
static bool _can_invoke(ability_type abil)
{
    return player_has_ability(abil) && check_ability_possible(abil, true);
}

// FEATURE-3: quaff / read / invoke -- OR, when AP_HANDOFF_CONSUMABLE is ON (default),
// escalate to a handoff instead of self-using the consumable/escape/buff. The three return
// CMD_NEXT_CMD both when they ACTED and when they requested a handoff (both cases short-
// circuit the dispatch chain, so the caller just `return`s the result), and CMD_NO_CMD when
// the action was refused with the knob OFF (caller falls through to its next option -- the
// exact pre-FEATURE-3 behaviour). The would-act site must already hold a valid item / have
// passed _can_invoke() before calling these.
static command_type _drink_or_handoff(item_def *p)
{
    if (_consumable_handoff_on())
        return _request_consumable_handoff(
            make_stringf("would quaff %s — handing off", p->name(DESC_PLAIN).c_str()));
    return drink(p) ? CMD_NEXT_CMD : CMD_NO_CMD;
}
static command_type _read_or_handoff(item_def *s)
{
    if (_consumable_handoff_on())
        return _request_consumable_handoff(
            make_stringf("would read %s — handing off", s->name(DESC_PLAIN).c_str()));
    return read(s) ? CMD_NEXT_CMD : CMD_NO_CMD;
}
static command_type _invoke_or_handoff(ability_type a, const char *what)
{
    if (_consumable_handoff_on())
        return _request_consumable_handoff(make_stringf("would %s — handing off", what));
    return _invoke(a) ? CMD_NEXT_CMD : CMD_NO_CMD;
}

static bool _wants_god(god_type g) { return g == GOD_TROG || g == GOD_OKAWARU; }

// Defined later (explore frontier); the god policy explores the Temple fully first.
static coord_def _explore_target();

// Whether we've already visited the Ecumenical Temple (so we don't loop back to
// it if it had no melee-god altar). Reset per game when we re-enter D:1.
static bool s_temple_done = false;

// HP lost during the previously-completed game turn (set in _decide). Lets the buff
// policy rage on OBSERVED bleed-out, covering the damage model's blind spots (evasive
// monsters we keep missing, smiters, inner flame).
static int s_hp_drop_last_turn = 0;

// STANDOFF flag (set in _decide once per game turn): true when a hostile is in view
// but for many turns we've made NO combat progress -- not closing on it, dealing it no
// damage, taking none, and never adjacent. That means the in-view foes are effectively
// UNREACHABLE (walled off / across terrain we can't path; a troll behind a wall on D:8,
// a zombie across a gap on D:4). Such foes can neither be attacked nor reach us, so the
// bot must STOP staring at them: explore/clear/descend treat them as non-blocking and
// finish the level. Visible in telemetry (pol becomes explore/descend), not a hidden
// reroute -- the OLD watchdog masked exactly this as 20k "alive" turns.
static bool s_standoff = false;

// Join a melee god, per the user's rule: prefer **Okawaru over Trog** when BOTH
// are available; otherwise join whichever is seen FIRST. At the Ecumenical Temple,
// explore the WHOLE temple before deciding (so all altars are known, then apply the
// preference). NO god switching once joined (this only runs while godless). Okawaru
// Heroism is rank-1 (piety 30, reachable); Trog's Hand is rank-2 (piety 50).
static command_type _policy_god()
{
    if (!you_worship(GOD_NO_GOD) || _nearest_hostile())
        return CMD_NO_CMD;

    // Join a wanted altar we are standing on (first-seen).
    if (_wants_god(feat_altar_god(env.grid(you.pos()))))
    {
        join_religion(feat_altar_god(env.grid(you.pos())));
        return CMD_NEXT_CMD;
    }
    // Prefer the configured melee god's altar if KNOWN, else any wanted altar. We
    // deliberately do NOT force a full Temple sweep before choosing: for a temple
    // without the preferred god it gives no benefit and only forks the RNG into a
    // worse path (it regressed seed 30 to D:7). Travelling to the preferred altar
    // when it's known already realises the Okawaru>Trog preference in practice.
    const god_type pref = cfg().prefer_okawaru ? GOD_OKAWARU : GOD_TROG;
    coord_def t = _nearest_feat([pref](dungeon_feature_type f)
                                { return feat_altar_god(f) == pref; });
    if (t.origin())
        t = _nearest_feat([](dungeon_feature_type f)
                          { return _wants_god(feat_altar_god(f)); });
    if (!t.origin())
        return _travel_to(t);

    // No altar here: detour into the Temple (its altars are guaranteed).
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
static bool _berserk_reachable_foe();   // FEATURE-13: defined below (after _is_kiter)
static command_type _policy_survival()
{
    // Cure CONFUSION immediately if we can (curing removes it): being confused in a
    // fight is lethal -- every move randomizes -- so a curing potion is well spent
    // even at high HP. Checked before the HP gate.
    if (you.confused())
        if (item_def *p = _find_potion(POT_CURING))
        {
            const command_type r = _drink_or_handoff(p);
            if (r != CMD_NO_CMD) return r;
        }
    // Cure serious poison before it ticks us to death -- this can happen from a
    // high HP bar (killer bees, adders), so it is checked before the HP gate.
    // poison_survival() is the HP we'd be left with after all queued poison.
    if (get_player_poisoning() > 0 && poison_survival() <= you.hp_max / 3)
        if (item_def *p = _find_potion(POT_CURING))
        {
            const command_type r = _drink_or_handoff(p);
            if (r != CMD_NO_CMD) return r;
        }

    // Heal at <40% normally, but earlier (<50%) vs a hostile UNIQUE or a ranged/smiter foe:
    // their AC-ignoring burst (Jeremiah's smite ~12-14) outruns reactive healing from 40%,
    // so top up sooner to survive the next hit while we grind the kiter down (issue 3).
    const bool danger_foe = _hostile_unique_near(2) || _survey().ranged;
    const bool hurt = you.hp * 100 < you.hp_max * (danger_foe ? 50 : 40);
    const bool crit = you.hp * 100 < you.hp_max * 30;
    if (!hurt)
        return CMD_NO_CMD;

    // Don't burn heal/curing with NO hostile present (issue 1): at <40% HP and safe, the
    // rest policy heals for free, so reserve the potions for actual fights. Confusion /
    // serious-poison cures above are unconditional (handled before this gate). Off-switch
    // AP_NO_HEAL_GATE restores the old unconditional heal.
    if (_nearest_hostile() || getenv("AP_NO_HEAL_GATE"))
    {
        if (item_def *p = _find_potion(POT_HEAL_WOUNDS))
        {
            const command_type r = _drink_or_handoff(p);
            if (r != CMD_NO_CMD) return r;
        }
        if (item_def *p = _find_potion(POT_CURING))
        {
            const command_type r = _drink_or_handoff(p);
            if (r != CMD_NO_CMD) return r;
        }
    }

    // Surrounded and losing: summon Brothers in Arms to split the pack's attacks
    // off us, then Trog's Hand to sustain. Both are huge for surviving a burst.
    if (_nearest_hostile() && _survey().adjacent >= 2
        && _can_invoke(ABIL_TROG_BROTHERS_IN_ARMS))
    {
        const command_type r = _invoke_or_handoff(ABIL_TROG_BROTHERS_IN_ARMS,
                                                  "summon Brothers in Arms");
        if (r != CMD_NO_CMD) return r;
    }
    // Trog's Hand: strong regeneration to sustain a fight we're losing (after
    // instant heals, which a burst needs more). Guard the re-cast -- re-invoking while
    // it is already up leaks piety AND wastes the (highest-priority) survival turn
    // re-buffing instead of acting; if it's already up, fall through to escapes/combat.
    if (_nearest_hostile() && !you.duration[DUR_TROGS_HAND]
        && _can_invoke(ABIL_TROG_HAND))
    {
        const command_type r = _invoke_or_handoff(ABIL_TROG_HAND, "invoke Trog's Hand");
        if (r != CMD_NO_CMD) return r;
    }

    // BERSERK as a survival tool, EVEN below the buff policy's 60%-HP threshold: when
    // a pack has us surrounded the buff gate has already shut off, but Trog's Berserk
    // (+50% max HP, +damage, haste) is exactly what ends the fight before it ends us.
    // Fire it when >=2 are adjacent (or a tough one is) and it's ready + we're not
    // exhausted -- it rescued surrounded gnoll/gnoll-bouda/Jeremiah deaths in tests.
    // FEATURE-13 (qw finding 13): only berserk when a foe will actually meet us in melee
    // (_berserk_reachable_foe) AND the buff materially helps -- i.e. it is NOT already a
    // comfortable win. Two adjacent kobolds we one-shot don't warrant the rage (and its
    // exhaustion cooldown); a genuinely tough/non-comfortable surround does. qw "does this
    // buff change the fight" test, replacing the bare adjacent-count trigger.
    if (!you.berserk() && !you.duration[DUR_EXHAUSTED] && _berserk_reachable_foe())
    {
        const threat_survey ss = _survey();
        monster *bp = _nearest_hostile();
        const fight_eval fe = bp ? _eval_fight(bp) : fight_eval{};
        const bool material = !fe.winnable || ss.max_threat >= MTHRT_TOUGH
                           || fe.die_rounds < fe.clear_rounds * 2.0;
        if (material
            && (ss.adjacent >= 2 || (ss.adjacent >= 1 && ss.max_threat >= MTHRT_TOUGH)))
            if (_can_invoke(ABIL_TROG_BERSERK))
            {
                const command_type r = _invoke_or_handoff(ABIL_TROG_BERSERK,
                                                          "berserk (Trog)");
                if (r != CMD_NO_CMD) return r;
            }
    }

    // Surrounded and hurt with a KNOWN crowd-breaker: read FEAR (whole herd flees) or
    // FOG (breaks LOS to foot-flee) before gambling an unidentified scroll. _escape_value
    // already rates fear #1; this actually USES it from inventory (issue 2). read()
    // self-targets fear/fog (LOS radius) -- no manual targeting / menu. Gated on being
    // surrounded so it never fires on a winnable fight. Off-switch AP_NO_ACTIVE_ESCAPE.
    if (!getenv("AP_NO_ACTIVE_ESCAPE") && !you.confused() && _survey().adjacent >= 2)
    {
        if (item_def *s = _find_scroll(SCR_FEAR))
        {
            const command_type r = _read_or_handoff(s);
            if (r != CMD_NO_CMD) return r;
        }
        if (item_def *s = _find_scroll(SCR_FOG))
        {
            const command_type r = _read_or_handoff(s);
            if (r != CMD_NO_CMD) return r;
        }
    }

    // Losing a fight with no known escape: gamble an unidentified scroll (~1/3 of
    // early scrolls escape: teleport/blink/fear/fog). Fires while merely HURT (not
    // only when surrounded/crit) when the damage model says we are NOT winning this
    // safely, OR poison will kill us and we have no cure -- a lone tough poisoner is
    // as lethal as a pack. seed 30 died to one cane toad at Lair:3 with 13 unread
    // scrolls because the previous gate required >=2 adjacent AND crit.
    // Lair ZONE (Lair + sub-branches), where the bot is carrying a fat unid-scroll
    // hoard and faces lethal packs. Deliberately NOT the Dungeon: a blind unid read
    // there can hit IMMOLATION (inner-flames an adjacent monster / fire-clouds us) and
    // that genuinely killed seed 30 -- a real gameplay hazard, not a byte-identity
    // guard. Known teleport reads (below) already work everywhere.
    {
        const branch_type b = level_id::current().branch;
        const bool in_lair = b == BRANCH_LAIR || parent_branch(b) == BRANCH_LAIR;
        monster *lm = in_lair ? _nearest_hostile() : nullptr;
        const bool pois_lethal = get_player_poisoning() > 0
            && poison_survival() <= you.hp_max / 3 && !_find_potion(POT_CURING);
        if (lm && !you.confused() && !you.duration[DUR_TELEPORT]
            && !_find_scroll(SCR_TELEPORTATION))
        {
            const fight_eval fe = _eval_fight(lm);
            if (!fe.winnable || pois_lethal)
                if (item_def *s = _find_unid_scroll())
                {
                    const command_type r = _read_or_handoff(s);
                    if (r != CMD_NO_CMD) return r;
                }
        }
    }

    if (!crit)
        return CMD_NO_CMD;

    // No known healing left and critically wounded.
    monster *m = _nearest_hostile();
    if (m && !you.duration[DUR_TELEPORT])
        if (item_def *s = _find_scroll(SCR_TELEPORTATION))
        {
            const command_type r = _read_or_handoff(s);
            if (r != CMD_NO_CMD) return r;
        }

    // Cornered with no known escape: read an unidentified scroll as a last resort.
    // ~1/3 of early scrolls escape (teleport/blink/fear/fog); at <30% HP next to a
    // hostile the gamble's EV is strongly positive. Normally requires a pack (>=2
    // adjacent) so we don't burn scrolls on a winnable fight -- BUT in the Lair zone
    // a LONE hard-hitter is just as lethal and the damage model can be blind to it
    // (it rated the cane-toad fight that killed seed 30 at Lair:2 "winnable", not
    // seeing the toad's inner-flame DEATH blast), so a single adjacent hostile at
    // crit is enough here. With 5 unread scrolls in hand at hp7, one read might be
    // the teleport that saves the run.
    const branch_type cb = level_id::current().branch;
    const bool crit_lair = cb == BRANCH_LAIR || parent_branch(cb) == BRANCH_LAIR;
    if (m && !you.confused() && (_survey().adjacent >= 2 || crit_lair)
        && !_find_scroll(SCR_TELEPORTATION))
    {
        if (item_def *s = _find_unid_scroll())
        {
            const command_type r = _read_or_handoff(s);
            if (r != CMD_NO_CMD) return r;
        }
    }

    if (item_def *p = _find_unid_potion())
    {
        const command_type r = _drink_or_handoff(p);
        if (r != CMD_NO_CMD) return r;
    }

    return CMD_NO_CMD;
}

// CONFUSED: do not MOVE. The engine randomizes every move/attack direction while
// confused (_adjust_confused_movement), so trying to reposition, flee, or close
// distance staggers us into more enemies / hazards -- exactly how an orc wizard's
// confusion ground seed 2 (D:4) and seed 1 (D:5) to death. The right play is to STAND:
// if a foe is adjacent, swing (a confused war-axe swing still lands on a random
// adjacent tile, and CLEAVE hits the rest); otherwise WAIT the confusion out (it is
// short) while regen ticks. A SPECIFIC matcher gated on you.confused(): fires in zero
// already-passing cases. Runs just below survival (which can quaff curing to cure it)
// and ABOVE every repositioning policy (all of which move = lethal while confused).
static command_type _mode_confused_hold()
{
    if (!you.confused())
        return CMD_NO_CMD;
    monster *nm = _nearest_hostile();
    if (!nm)
    {
        // FEATURE-4: confused with NO hostile in view. Under AP_CONFUSED_REST (default
        // ON) this is NOT a handoff (_ap_danger_all suppresses the status reason) -- so
        // WAIT/REST the confusion out in place. We must NOT fall through to explore: the
        // engine refuses confused movement ("You're confused, stopping explore.") for a
        // 0-turn no-op -> spin/watchdog. Resting (RestDelay::want_move()==false) is exempt
        // from that confused-move stop, so it sleeps through the confusion safely. Long-rest
        // when hurt (heals AND ticks down confusion); else a single safe wait per decision
        // until it wears off, then normal play resumes autonomously next decision. The
        // s_cf_rest_turn observe-guard mirrors _policy_rest: if a CMD_REST just no-op'd
        // (a lingering damaging cloud aborts rest with 0 turns even when can_rest_here is
        // true), don't re-issue it -> spin; fall to CMD_WAIT, which always elapses a turn
        // (and any cloud damage then trips the low-HP handoff -- correct, not a spin).
        if (_confused_rest_on())
        {
            static int s_cf_rest_turn = -1;
            if (you.hp < you.hp_max && can_rest_here(false)
                && you.num_turns != s_cf_rest_turn)
            {
                s_cf_rest_turn = you.num_turns;
                return CMD_REST;        // long-rest: heal + tick confusion (multi-turn)
            }
            return CMD_WAIT;            // full HP, or rest just no-op'd: single safe tick
        }
        return CMD_NO_CMD;              // knob off: legacy passthrough (the danger gate
                                        // has already handed off on the status trigger)
    }
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || _ap_harmless(m))
        {
            continue;
        }
        if (grid_distance(you.pos(), m->pos()) <= 1)
        {
            const coord_def d = m->pos() - you.pos();
            return direction_to_command(d.x, d.y);   // swing (randomized, but cleaves)
        }
    }
    return CMD_WAIT;                     // foe near but not adjacent: hold, don't stagger
}

// MESMERISE: a merfolk siren's song BEHOLDS us -- the engine then REFUSES every move that
// increases distance to the beholder ("You cannot move away from the merfolk siren!"). The
// navigation / peel / retreat policies keep issuing away-steps that are silently refused (0
// game turns), so the bot re-decides forever and the spin watchdog suicides (seed 1 Lair:3:
// beheld by a siren across water, full HP). When beheld and no foe is adjacent: step straight
// TOWARD the nearest beholder if the tile that way is open and shrinks the gap (closing is
// allowed); else it is unreachable (aquatic, across water) -> WAIT, which elapses a turn
// (resetting the spin) and lets the song lapse once the siren submerges or leaves our LOS.
// Yields when a foe is ADJACENT (combat attacks it in place -- an attack is allowed while
// beheld) and when nothing is beholding us. Runs high, beside confused_hold, so no lower
// policy issues a refused away-move.
static command_type _mode_beheld()
{
    if (!you.beheld())
        return CMD_NO_CMD;
    // Take FULL control while beheld: the away-policies (peel/stairdance/stair_lure) sit
    // ABOVE combat, so yielding would just hand them control to issue another refused
    // away-move. Always return a command -- attack / close / wait -- so none of them runs.
    monster *beholder = nullptr, *adj = nullptr;
    int nd = INT_MAX, adjd = INT_MAX;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE || _ap_harmless(m))
            continue;
        const int d = grid_distance(you.pos(), m->pos());
        if (d <= 1 && d < adjd) { adjd = d; adj = m; }
        if (you.beheld_by(*m) && d < nd) { nd = d; beholder = m; }
    }
    // An ADJACENT foe can be ATTACKED in place: the engine processes the melee BEFORE the
    // "can't move away" check, so the swing always lands (and kills the beholder if it is the
    // adjacent one, breaking the hold). Prefer hitting the beholder itself.
    if (adj)
    {
        const monster *tgt = (beholder && nd <= 1) ? beholder : adj;
        _ap_why("beheld: attack the adjacent foe (kills the beholder -> breaks the hold)");
        return direction_to_command(tgt->pos().x - you.pos().x,
                                    tgt->pos().y - you.pos().y);
    }
    // No foe adjacent: step straight TOWARD the nearest beholder if that tile is open and
    // shrinks the gap (closing is allowed). Otherwise it is unreachable (aquatic siren across
    // water) -> WAIT, which elapses a turn (resets the spin) and lets the song lapse once the
    // siren submerges or leaves LOS. WAIT (never NO_CMD) so no away-policy spins meanwhile.
    if (beholder)
    {
        const coord_def dir(
            (beholder->pos().x > you.pos().x) - (beholder->pos().x < you.pos().x),
            (beholder->pos().y > you.pos().y) - (beholder->pos().y < you.pos().y));
        const coord_def cand = you.pos() + dir;
        if (in_bounds(cand) && !feat_is_solid(env.grid(cand))
            && env.grid(cand) != DNGN_DEEP_WATER && env.grid(cand) != DNGN_LAVA
            && grid_distance(cand, beholder->pos()) < nd && !monster_at(cand))
        {
            _ap_why("beheld: close on the beholder to break its hold");
            return _dir_cmd(dir);
        }
    }
    _ap_why("beheld: beholder unreachable -- wait for the song to lapse");
    return CMD_WAIT;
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

// A swarm dominated by blink frogs. Peeling to a stair or backing into a choke is
// FUTILE against teleporters -- they blink straight to us regardless of corners or
// stairs -- so those repositioning matchers just burn turns we should spend
// attacking (seed 30 thrashed peel_herd<->reach_choke<->combat against a 4-7 blink
// frog swarm at Lair:2 and bled out). When this holds, the repositioning modes
// stand down and let combat (with the buff policy's berserk) cleave them in place.
static bool _blinker_swarm()
{
    int blink = 0, tot = 0;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || _ap_harmless(m) || grid_distance(you.pos(), m->pos()) > 5)
        {
            continue;
        }
        ++tot;
        if (m->type == MONS_BLINK_FROG)
            ++blink;
    }
    return tot > 0 && blink * 2 >= tot;     // half or more are blinkers
}

// A foe not worth CHASING: it out-paces us so pursuit is futile and just feeds it free
// hits while we never close. Combat skips it at RANGE (still cleaves it when it ends up
// adjacent); the repositioning + navigation policies treat it as a non-blocker. blink
// frog: teleports away each time we approach (Lair) -- the bot chased one across Lair:2
// and waited beside the flickering pack on Lair:1 until the watchdog suicided at full HP.
// swamp dragon / spriggan druid: kiting Swamp casters (poison gas / angry forest), the
// pre-existing skip this generalises. These appear in the Lair/Swamp only, so the Dungeon
// path stays byte-identical (no RNG fork).
static bool _is_kiter(const monster *m)
{
    return m && (m->type == MONS_BLINK_FROG
              || m->type == MONS_SWAMP_DRAGON
              || m->type == MONS_SPRIGGAN_DRUID);
}

// FEATURE-13 (qw finding 13 / plans-emergency check_berserkable_enemies): Trog's Berserk
// is a MELEE buff (+HP/+damage/+speed, no ranged answer, and it forbids stopping mid-rage).
// Burning it -- then sitting EXHAUSTED -- against foes we cannot actually meet in melee is
// strictly wasteful: a kiter out-paces us, a stationary/ranged-only foe never closes, and a
// fleeing foe is leaving. So gate autonomous berserk on "a foe will actually trade blows":
// a hostile adjacent NOW, or a mobile non-kiter that will close. Read-only, RNG-free.
static bool _berserk_reachable_foe()
{
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || _ap_harmless(m))
        {
            continue;
        }
        if (grid_distance(you.pos(), m->pos()) <= 1)
            return true;                       // already in melee -> berserk meets it
        if (mons_is_fleeing(*m) || _is_kiter(m) || mons_class_is_stationary(m->type))
            continue;                          // can't / won't be met in melee
        return true;                           // a mobile foe that will close on us
    }
    return false;
}

// Should explore / clear / descend HOLD because of a hostile? Only for one the combat
// policies will actually engage now: an ADJACENT foe, or a reachable non-kiting foe at
// range. A kiting foe we deliberately skip in combat (blink frog / swamp caster -- chasing
// is futile) or an unreachable standoff foe (no progress for many turns) must NOT freeze
// navigation -- otherwise the bot stares at a flickering blink frog forever (seed 1 Lair:1,
// full HP -> watchdog suicide). This mirrors the combat skip + the s_standoff release the
// standoff comment promised but never wired into explore/descend, so the policies agree.
static bool _nav_blocked_by_hostile()
{
    if (s_standoff)
        return false;                       // stalemate vs unreachable foes -> navigate on
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE || _ap_harmless(m))
            continue;
        if (grid_distance(you.pos(), m->pos()) <= 1)
            return true;                    // adjacent: deal with it before wandering off
        if (_is_kiter(m))
            continue;                       // can't catch it -> explore/descend past it
        return true;                        // a normal foe at range: combat/peel own it first
    }
    return false;
}

// True if every hostile within striking range is a TRIVIAL monster we kill without
// help. Used to CONSERVE berserk: spending it (and its exhaustion cooldown) on
// swamp worms leaves us unable to re-berserk when the real Swamp burst threat
// (bunyip / goliath frog / bog body) lands a few turns later -- which is how seed 30
// keeps dying on Swamp:1. This is a per-MONSTER-TYPE list, NOT the damage model
// (which mis-gated berserk in BOTH directions: clear_rounds<2 suppressed a needed
// berserk vs Edmund+gnolls, incoming-DPR<10 vs a komodo dragon). The Lair has no
// swamp worms, so this never disturbs the tuned Lair fights.
static bool _only_trivial_near()
{
    int n = 0;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || _ap_harmless(m) || grid_distance(you.pos(), m->pos()) > 2)
        {
            continue;
        }
        ++n;
        if (m->type != MONS_SWAMP_WORM)
            return false;
    }
    return n > 0;
}

static bool _is_do_not_melee(const monster *m);   // fwd (defined below, ~_mode_avoid_hydra)

// ===========================================================================
// FEATURE-12: principled fight-positioning (qw findings 5, 6, 7).
//  (qw move-retreat.lua attacking_monster_count_at l.110-129; player.lua
//   want_to_be_surrounded l.610-630; move-tactics.lua cleave guard l.180;
//   monster-class.lua los_danger l.276-290.)
// ===========================================================================

// (A) RNG-free, read-only: how many LOS hostiles could SIMULTANEOUSLY melee tile `c`.
// qw's attacking_monster_count_at assigns each enemy ONE distinct "attack slot" (a tile
// within its reach of c that it can stand on and reach) -- body-blocking is modelled by
// the distinct-slot constraint, so a 1-wide corridor caps the count at ~2 while an open
// tile admits up to 8. We greedily assign the nearest standable in-reach slot to each
// hostile (closest hostiles claim first), counting distinct occupied slots. This is the
// principled version of the _open_neighbors corridor heuristic the positioning policies
// used, and the number the dashboard shows to justify a reposition.
static int _max_attackers_at(const coord_def &c)
{
    vector<monster *> hs;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (m && m->visible_to(&you) && m->attitude == ATT_HOSTILE && !_ap_harmless(m))
            hs.push_back(m);
    }
    if (hs.empty())
        return 0;
    // Closest-first so the nearest foes take the prime adjacent slots (deterministic).
    sort(hs.begin(), hs.end(), [&c](const monster *a, const monster *b)
         { return grid_distance(a->pos(), c) < grid_distance(b->pos(), c); });

    set<coord_def> claimed;
    int count = 0;
    for (monster *m : hs)
    {
        const int reach = max(1, m->reach_range());
        coord_def pick;
        bool got = false;
        int bestd = 9999;
        for (int dy = -reach; dy <= reach; ++dy)
            for (int dx = -reach; dx <= reach; ++dx)
            {
                if (!dx && !dy)
                    continue;
                const coord_def s = c + coord_def(dx, dy);
                if (!in_bounds(s) || grid_distance(s, c) > reach || claimed.count(s))
                    continue;
                // Standable for THIS monster: its own tile, or an empty passable cell
                // (a real monster on it body-blocks; ram-through a harmless one is fine).
                if (s != m->pos())
                {
                    if (cell_is_solid(s) || !m->can_pass_through(s))
                        continue;
                    if (monster *o = monster_at(s))
                        if (o != m && !_ap_harmless(o))
                            continue;
                }
                // A reach-2 (reaching-weapon) slot needs a clear line: the intermediate
                // cell must not be a wall (a reach attack cannot pass through solid).
                if (grid_distance(s, c) == 2)
                {
                    const coord_def mid(c.x + (dx > 0 ? 1 : dx < 0 ? -1 : 0),
                                        c.y + (dy > 0 ? 1 : dy < 0 ? -1 : 0));
                    if (in_bounds(mid) && cell_is_solid(mid))
                        continue;
                }
                const int d = grid_distance(m->pos(), s);
                if (d < bestd) { bestd = d; pick = s; got = true; }
            }
        if (got) { claimed.insert(pick); ++count; }
    }
    return count;
}

// The reachable step (incl. staying put) that MINIMIZES simultaneous attackers; returns
// that minimum and (optionally) the step direction toward it. Used for the dashboard
// "best nearby" intel and to score the funnel policies' candidate tiles.
static int _best_attackers_nearby(coord_def *dir_out)
{
    int best = _max_attackers_at(you.pos());
    coord_def bestdir(0, 0);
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
        const int a = _max_attackers_at(p);
        if (a < best) { best = a; bestdir = p - you.pos(); }
    }
    if (dir_out)
        *dir_out = bestdir;
    return best;
}

// Compass label for a unit step vector (DCSS: -y is north), "here" if no move. Used
// only for dashboard intel (the direction of the lowest-attacker tile nearby).
static const char *_dir_label(const coord_def &d)
{
    if (!d.x && !d.y)
        return "here";
    static char buf[4];
    const char *ns = d.y < 0 ? "N" : d.y > 0 ? "S" : "";
    const char *ew = d.x < 0 ? "W" : d.x > 0 ? "E" : "";
    snprintf(buf, sizeof buf, "%s%s", ns, ew);
    return buf;
}

// True if we wield a CLEAVING weapon (any Axe): cleave hits the whole arc, so being
// surrounded by individually-weak foes is an ADVANTAGE, not a reason to peel.
static bool _has_cleave_weapon()
{
    const item_def *w = you.weapon();
    return w && w->base_type == OBJ_WEAPONS && item_attack_skill(*w) == SK_AXES;
}

// (B) CLEAVE-HOLD (qw finding 6: want_to_be_surrounded + the move-tactics cleave guard
// "never step away merely for being outnumbered when cleaving"). _should_funnel() returns
// FALSE -- "stand and cleave, positioning policies stand down" -- only when ALL of:
//   * we wield an Axe (cleave),
//   * a real pack is present (>=2 LOS hostiles within ~6),
//   * EVERY pack foe is an individual comfortable 'win' AND none is ranged/caster/kiter/
//     unique/do-not-melee (those want cover/handoff, not a cleave brawl),
//   * the LOS-aggregate is comfortably safe (turns-to-die vs the COMBINED incoming clears
//     the cleave-aware turns-to-clear by >2x -- well beyond _eval_fight's 1.5 margin).
// Otherwise it returns TRUE (funnel/peel as before). Read-only; cached per turn (several
// positioning policies consult it each tick). Decision why: "cleave-hold (pack weak)".
static bool _should_funnel_compute()
{
    if (getenv("AP_NO_CLEAVE_HOLD"))
        return true;                       // A/B: always funnel/peel (legacy behaviour)
    if (!_has_cleave_weapon())
        return true;
    vector<monster *> hs;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (m && m->visible_to(&you) && m->attitude == ATT_HOSTILE && !_ap_harmless(m)
            && grid_distance(you.pos(), m->pos()) <= 6)
        {
            hs.push_back(m);
        }
    }
    if (hs.size() < 2)
        return true;                       // not a pack -> normal handling
    double agg_inc = 0.0;
    for (monster *m : hs)
    {
        // A foe better met behind cover / handed off -> funnel, never cleave-brawl it.
        if (_ranged_threat(m) || _is_kiter(m) || mons_is_unique(m->type)
            || _is_hand_caster(m->type) || _is_do_not_melee(m))
        {
            return true;
        }
        // Single-target verdict, the SAME primitives _ap_collect_monsters/_eval_fight use.
        const double our_dpr = _our_swings_per_round()
            * _post_ac(_our_swing_damage(), m->armour_class()) * _our_hit_chance(m);
        const incoming_magic mag = _incoming_magic_dpr(m);
        const double inc = _incoming_melee_dpr(m) + mag.unavoidable + mag.avoidable;
        const double cr = our_dpr > 0.01 ? m->hit_points / our_dpr : 999.0;
        const double dr = inc > 0.01 ? you.hp / inc : 999.0;
        if (!(cr * 1.5 < dr))              // not an individual comfortable win
            return true;
        agg_inc += inc;
    }
    const double dieR = agg_inc > 0.01 ? you.hp / agg_inc : 999.0;
    const fight_eval e = _eval_fight(_nearest_hostile());   // cleave-aware clear estimate
    if (!e.winnable)
        return true;
    if (dieR < 2.0 * max(1.0, e.clear_rounds))
        return true;                       // not comfortably safe -> funnel
    return false;                          // cleave-hold
}
static bool _should_funnel()
{
    static int  s_turn   = -1;
    static bool s_cached = true;
    if (you.num_turns != s_turn)
    {
        s_cached = _should_funnel_compute();
        s_turn   = you.num_turns;
    }
    return s_cached;
}

// (C) qw monster-class.lua los_danger (l.276-290): LOS-effect foes (slow/torpor/howl/
// confuse/petrify auras) a melee build should kill FIRST. Ported to engine types present
// in 0.34 (doom hound has no 0.34 type, so omitted). Drives the combat target comparator
// and a monsters[] flag.
static bool _is_los_danger(monster_type t)
{
    switch (t)
    {
    case MONS_DREAM_SHEEP:       case MONS_GLASS_EYE:
    case MONS_GUARDIAN_SERPENT:  case MONS_HELLION:
    case MONS_MOTH_OF_WRATH:     case MONS_TORPOR_SNAIL:
    case MONS_DRACONIAN_SHIFTER: case MONS_ENTROPY_WEAVER:
        return true;
    default:
        return false;
    }
}

// qw is_orc_priest_wizard: the orc band's SMITER / buffer, bumped over plain orcs in the
// melee target order (kill the force-multiplier before the rank-and-file).
static bool _is_orc_caster(monster_type t)
{
    switch (t)
    {
    case MONS_ORC_PRIEST:     case MONS_ORC_HIGH_PRIEST:
    case MONS_ORC_WIZARD:     case MONS_ORC_SORCERER:
        return true;
    default:
        return false;
    }
}

// Reach a choke against a herd we can't out-trade in the open. In open Lair terrain
// a fast herd (wolves) closes before `position`'s within-2 trigger reacts, so the bot
// gets enveloped and worn down (open-terrain attrition killed seed 30 at Lair:2 even
// after the pack-merge fix). This widens the trigger to a herd CLOSING within ~6 tiles
// and walks to the lowest-exposure tile that isn't toward the herd -- a corridor mouth
// / wall corner where only 1-2 reach us, instead of being enveloped. Runs BELOW
// peel_herd (which still peels genuinely tough herds via stairs first) and above the
// narrower `position`. Non-Dungeon only: in the Dungeon's corridors/rooms,
// repositioning is counterproductive (stairdance + corridor fighting already handle
// packs) -- firing it there made seed 30 dance around a winnable D:6 gnoll and die.
// VS A SUMMONER: when summoned monsters are in view, a summoner (Eustachio etc.) is
// flooding the field; fighting in the OPEN lets the summons surround us faster than we
// can kill them (Eustachio's imps swarmed xl5 seed 6 at D:4). Back to a 1-wide
// chokepoint so the summons funnel single-file (we cleave them as they arrive) and the
// summoner can only be reached through the same throat. Fires EVEN once a summon is
// adjacent (unlike reach_choke), because against an ever-replenishing flood the choke
// matters more than the one adjacent minion. SPECIFIC: gated on a summon being present,
// so it never disturbs an ordinary fight.

// Last turn _mode_break_los stepped to / held cover, so we can keep holding the corner a
// few turns for a ranged foe to round it even after it drops out of our own LOS (else
// explore would walk us back into the open).
static int s_los_break_turn = -1;
static coord_def s_los_break_prev;          // tile we last stepped FROM (anti-flip-flop)
static int s_los_break_run = 0, s_los_break_last = -1;  // consecutive cover-step run + turn

// BREAK LINE OF SIGHT vs a far ranged/caster (issue 7). A melee character charging an
// archer/caster over open ground eats its AC-ignoring burst the whole way. Instead, step
// to an adjacent tile that breaks the foe's LOS (a wall/corner) and is not next to any
// hostile, then WAIT there: the foe must approach into melee, where a MiFi wins. Pure
// RNG-free engine LOS (cell_see_cell / see_cell_no_trans). Runs ABOVE vs_summoner so it
// pre-empts the focus_ranged charge, but BELOW the stair/herd/rune modes. Melee-only
// (a launcher build would rather keep LOS and shoot). Off-switch AP_NO_LOS_BREAK.
static command_type _mode_break_los()
{
    if (getenv("AP_NO_LOS_BREAK"))
        return CMD_NO_CMD;
    if (you.hp * 100 < you.hp_max * 40)
        return CMD_NO_CMD;                  // too hurt; survival/retreat own it
    if (you.weapon() && is_range_weapon(*you.weapon()))
        return CMD_NO_CMD;                  // we shoot -> keep LOS, don't hide
    if (_blinker_swarm())
        return CMD_NO_CMD;                  // teleporters ignore cover
    if (s_standoff)
        return CMD_NO_CMD;                  // unreachable/kiting foe -> let the standoff
                                            // escape valve (explore/descend) run, don't
                                            // pillar-dance until the watchdog suicides

    vector<monster *> ranged;
    int adj = 0;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || _ap_harmless(m))
        {
            continue;
        }
        const int d = grid_distance(you.pos(), m->pos());
        if (d <= 1)
            ++adj;
        // EXCLUDE a hostile UNIQUE or any BLINK_RANGE foe (e.g. Jeremiah): it kites to keep
        // range+LOS and will NEVER walk into our cover, so hiding is futile and only starves
        // the buff (Might) + combat (ram-through) that are SUPPOSED to engage it (issue 3).
        // Let those own it. Ordinary ranged foes (archers/priests that approach) still hide.
        // B3: also require the foe to actually DEAL us damage at range (_ranged_focus) --
        // a "ranged" foe whose modeled incoming is 0 cannot hurt us from afar, so breaking
        // LOS from it is pure wasted motion (seed 2 D:1, 48 dithered decisions); engage it.
        else if (_ranged_focus(m) && you.see_cell_no_trans(m->pos())
                 && !mons_is_unique(m->type) && !m->has_spell(SPELL_BLINK_RANGE))
        {
            ranged.push_back(m);
        }
    }
    if (adj > 0)
        return CMD_NO_CMD;                  // already in melee -> combat/buff own it

    if (ranged.empty())
    {
        // No ranged foe visible right now. If we JUST broke LOS, HOLD the corner a few
        // turns so the foe rounds it into our melee, instead of explore walking us back
        // into the open. Abort the hold if we took damage (something unseen still hits us).
        if (s_los_break_turn >= 0 && you.num_turns - s_los_break_turn <= 6
            && s_hp_drop_last_turn == 0)
        {
            _ap_why("break_los: hold cover, wait for the ranged foe to approach");
            return CMD_WAIT;
        }
        return CMD_NO_CMD;
    }

    // Step to the adjacent tile breaking LOS to the MOST ranged foes without putting us
    // next to ANY hostile (one step/turn -- pillar-dance toward cover). Our current tile
    // sees all of them (that's why they're in `ranged`), so any reduction is an improvement.
    int best_seen = (int) ranged.size();
    coord_def best;
    bool found = false;
    for (adjacent_iterator ai(you.pos()); ai; ++ai)
    {
        const coord_def p = *ai;
        if (!in_bounds(p) || p == s_los_break_prev)
            continue;                       // never step straight back where we came from
        const dungeon_feature_type f = env.grid(p);
        if (!you.can_pass_through_feat(f) || !you.is_habitable_feat(f)
            || is_feat_dangerous(f) || feat_is_trap(f) || monster_at(p))
        {
            continue;
        }
        bool adj_here = false;
        for (monster_near_iterator mi(&you); mi; ++mi)
        {
            monster *mm = *mi;
            if (mm && mm->attitude == ATT_HOSTILE && !_ap_harmless(mm)
                && grid_distance(p, mm->pos()) <= 1)
            {
                adj_here = true;
                break;
            }
        }
        if (adj_here)
            continue;                       // don't hide INTO a monster's reach
        int seen = 0;
        for (const monster *m : ranged)
            if (cell_see_cell(p, m->pos(), LOS_NO_TRANS))
                ++seen;
        if (seen < best_seen)
        {
            best_seen = seen;
            best = p;
            found = true;
        }
    }
    if (found)
    {
        // Cap consecutive cover-steps: after 4, stop dancing and fall through to combat
        // (a re-rounding caster could otherwise reproduce exposure and loop us forever).
        if (you.num_turns == s_los_break_last + 1) ++s_los_break_run; else s_los_break_run = 1;
        s_los_break_last = you.num_turns;
        if (s_los_break_run > 4)
            return CMD_NO_CMD;
        s_los_break_prev = you.pos();        // remember where we left (anti-flip-flop)
        s_los_break_turn = you.num_turns;
        _ap_why(make_stringf("break_los: step to cover (then-sees %d/%d ranged)",
                             best_seen, (int) ranged.size()));
        const coord_def d = best - you.pos();
        return direction_to_command(d.x, d.y);
    }
    return CMD_NO_CMD;                       // no cover reachable -> fall through to combat
}

// HUNT A HOSTILE UNIQUE TO THE DEATH (goal: KILL Jeremiah, not just survive it). A unique
// that kites via SPELL_BLINK_RANGE keeps leaving our LOS; the bot would then explore/descend
// away and never finish it. While a hostile unique we've engaged is still ALIVE on THIS
// level, PURSUE it -- travel to its engine-tracked position (monster_by_mid works even out
// of our LOS) to re-acquire, so combat+buff keep meleeing it (we are not slower than
// Jeremiah, so we corner it against the level geometry where its blink can't open distance,
// then Might-burst its 45 HP). Runs BELOW survival/retreat/combat/positioning (threats and
// attacking come first; when the unique is visible this yields so combat owns it) but ABOVE
// explore/descend/seek_lair (don't leave the level with it alive). Bounded so a truly
// un-cornerable kiter can't chase us into the per-level doomed-turn cap. Off: AP_NO_HUNT.
static int s_hunt_mid = 0;          // mid of the unique we're hunting (0 = none)
static int s_hunt_start = -1;       // turn we acquired it (pursuit budget)
static command_type _mode_hunt_unique()
{
    // DEMOTED (FEATURE-6): off by default; a hostile unique hands off. Re-enable with AP_HUNT=1.
    if (!_legacy_tactic_on("AP_HUNT"))
        return CMD_NO_CMD;
    // Acquire / refresh: any hostile unique in view becomes (or stays) the hunt target.
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (m && m->visible_to(&you) && m->attitude == ATT_HOSTILE
            && !_ap_harmless(m) && mons_is_unique(m->type))
        {
            if (m->mid != (mid_t) s_hunt_mid)
            {
                s_hunt_mid   = m->mid;
                s_hunt_start = you.num_turns;
            }
            break;
        }
    }
    if (!s_hunt_mid)
        return CMD_NO_CMD;
    monster *j = monster_by_mid((mid_t) s_hunt_mid);
    if (!j || !j->alive() || j->attitude != ATT_HOSTILE || _ap_harmless(j))
    {
        s_hunt_mid = 0;                     // dead / left this level / pacified -> done
        return CMD_NO_CMD;
    }
    if (j->visible_to(&you))
        return CMD_NO_CMD;                  // in view -> combat/buff engage it; don't override
    if (you.num_turns - s_hunt_start > 400)
    {
        s_hunt_mid = 0;                     // un-cornerable kiter -> give up (avoid doomed cap)
        return CMD_NO_CMD;
    }
    if (you.hp * 100 < you.hp_max * 50)
        return CMD_NO_CMD;                  // hurt -> survival/retreat/rest own it, not a chase
    // Out of view but alive on this level: pursue to re-acquire, and stay on the level
    // instead of descending away from a live unique.
    const command_type c = _travel_to(j->pos());
    if (c != CMD_NO_CMD)
        _ap_why(make_stringf("hunt unique: pursue %s @(%d,%d)",
                             j->name(DESC_PLAIN, true).c_str(), j->pos().x, j->pos().y));
    return c;
}

static command_type _mode_vs_summoner()
{
    if (you.hp * 100 < you.hp_max * 45)
        return CMD_NO_CMD;                  // too hurt; survival/retreat own it
    bool any_summoned = false;
    int cnt = 0, ranged = 0, priests = 0;
    coord_def sum;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || _ap_harmless(m))
        {
            continue;
        }
        if (m->is_summoned())
            any_summoned = true;
        const int d = grid_distance(you.pos(), m->pos());
        if (d <= 7 && _ranged_threat(m)) ++ranged;
        if (d <= 7 && m->is_priest())    ++priests;   // SMITER (AC-ignoring)
        if (d <= 6) { sum += m->pos(); ++cnt; }
    }
    // Funnel to a 1-wide choke against EITHER a summon-flood OR a SMITER pack (a priest
    // present AND >=2 ranged threats): 2 orc priests SMITE (~12 each, AC-ignoring) at
    // once in the open and grind a godless MiFi down (s5_D-4, s1_D-5). A corridor lets
    // only ONE priest hold LOS+front at a time and funnels the melee into our cleave.
    // Requiring a PRIEST (not just any caster) keeps this off the lone-orc-wizard fight
    // (s2_D-4), which _mode_confused_hold already handles -- so no regression there.
    const bool smiter_pack = priests >= 1 && ranged >= 2;
    if ((!any_summoned && !smiter_pack) || cnt == 0)
        return CMD_NO_CMD;                  // no summon-flood / smiter pack in play
    if (_open_neighbors(you.pos()) <= 2)
        return CMD_NO_CMD;                  // already in a 1-wide choke; hold and cleave
    const coord_def cen(sum.x / cnt, sum.y / cnt);
    const int here_cen = grid_distance(you.pos(), cen);
    int best_exp = _open_neighbors(you.pos());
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
            continue;                       // never step toward the flood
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

static command_type _mode_reach_choke()
{
    // Runs EVERYWHERE now (was non-Dungeon): a real pack (>=3 within 6) in the open
    // is the dominant death even in the Dungeon (gnoll/orc packs surround a low-XL
    // MiFi before any god/berserk is available). The near>=3 gate keeps it from
    // dancing around a lone winnable foe. (Disable with AP_NO_CHOKE for A/B.)
    if (getenv("AP_NO_CHOKE"))
        return CMD_NO_CMD;
    if (_blinker_swarm())
        return CMD_NO_CMD;                  // can't choke teleporters; fight in place
    if (you.hp * 100 < you.hp_max * 40)
        return CMD_NO_CMD;                  // too hurt; survival/retreat own it
    if (!_should_funnel())
        return CMD_NO_CMD;                  // FEATURE-12 cleave-hold: weak pack -> cleave
    if (_open_neighbors(you.pos()) <= 3)
        return CMD_NO_CMD;                  // already in a choke; hold and fight

    // A herd CLOSING within ~6 tiles (LOS-ish): we must start backing toward a
    // choke before they arrive. Fast monsters (wolves) jump from distance ~4 to
    // adjacent in one turn, so a within-2 / not-yet-adjacent trigger is too late;
    // we fire while still 3+ away and keep firing until truly surrounded (adj>=3).
    int near = 0, adj = 0, cnt = 0;
    coord_def sum;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || _ap_harmless(m))
        {
            continue;
        }
        const int d = grid_distance(you.pos(), m->pos());
        if (d <= 6) { ++near; sum += m->pos(); ++cnt; }
        if (d <= 1) ++adj;
    }
    if (near < 3 || adj >= 1)
        return CMD_NO_CMD;                  // not a closing herd, or already in contact
        // (once ANY monster is adjacent we're engaged -- fight, don't oscillate away
        //  from a stuck foe while the rest of the pack closes, which lost s14 D:7)

    const coord_def cen(sum.x / cnt, sum.y / cnt);
    const int here_cen = grid_distance(you.pos(), cen);
    // FEATURE-12: pick the reachable tile MINIMIZING simultaneous attackers (qw's
    // principled metric), tie-break the more enclosed tile (fewer open neighbours).
    int best_att = _max_attackers_at(you.pos());
    int best_open = _open_neighbors(you.pos());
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
            continue;                       // never step toward the pack
        const int a = _max_attackers_at(p);
        const int o = _open_neighbors(p);
        if (a < best_att || (a == best_att && o < best_open))
        {
            best_att = a; best_open = o; best = p; found = true;
        }
    }
    if (found)
    {
        const coord_def d = best - you.pos();
        return direction_to_command(d.x, d.y);
    }
    return CMD_NO_CMD;                       // nothing better reachable: fall through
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
    if (!_should_funnel())
        return CMD_NO_CMD; // FEATURE-12 cleave-hold: weak pack -> stand and cleave

    int within2 = 0, adj = 0, cnt = 0;
    coord_def sum;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || _ap_harmless(m))
        {
            continue;
        }
        const int d = grid_distance(you.pos(), m->pos());
        if (d <= 2) { ++within2; sum += m->pos(); ++cnt; }
        if (d <= 1) ++adj;
    }
    if (within2 < 3 || adj >= 2)
        return CMD_NO_CMD; // need a real pack (3+ within 2); a 1-2 monster fight is
                           // just fought (repositioning vs 2 foes oscillated with
                           // combat and bled seed 4 out vs a vampiric gnoll sergeant)
    const int here_exp = _open_neighbors(you.pos());
    if (here_exp <= 3)
        return CMD_NO_CMD; // already in a choke; stand and fight

    const coord_def cen(sum.x / cnt, sum.y / cnt);
    const int here_cen = grid_distance(you.pos(), cen);
    // FEATURE-12: minimize simultaneous attackers (qw metric), tie-break more enclosed.
    int best_att = _max_attackers_at(you.pos());
    int best_open = here_exp;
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
        const int a = _max_attackers_at(p);
        const int o = _open_neighbors(p);
        if (a < best_att || (a == best_att && o < best_open))
        {
            best_att = a; best_open = o; best = p; found = true;
        }
    }
    if (found)
    {
        const coord_def d = best - you.pos();
        return direction_to_command(d.x, d.y);
    }
    return CMD_NO_CMD;
}

// ----------------------------------------------------------------------------
// Forward decls for telemetry helpers used by the explore policy above (defined
// far below with the rest of the telemetry code).
static FILE *_telem_file();
static string _json_str(const string &s);

// Strategy / mode layer: specific, composable, multi-turn situation handlers
// that sit ABOVE the general tactical policies. Each mode is a precise matcher +
// a multi-turn action; a mode stays in control while its situation persists. New
// matchers should be SPECIFIC (this monster/HP/terrain/place) so they compose
// without disturbing already-tuned situations -- the rule library grows
// monotonically. Driven by the damage model (_eval_fight). See CLAUDE.md.
// ----------------------------------------------------------------------------

// Levels we have fully explored with no hostile left -- i.e. CLEARED and safe to
// retreat onto. Peeling a herd UP into an *uncleared* level merges the two levels'
// packs into a lethal surround (the 9-monster yak+wolf+mamba pile that killed
// seed 30 at Lair:2 when it danced up into an uncleared Lair:1). Updated by
// _policy_explore the moment a level runs out of reachable frontier while safe.
static set<level_id> s_cleared_levels;

// The EASIEST rune sub-branch entrance (Swamp/Snake/Shoals/Spider) seen so far (by
// _subbranch_difficulty), recorded as a level_pos so we can interlevel-travel back to
// it. The entrance can sit on an upper Lair level (seed 30's Swamp entry is on Lair:2)
// while we descend PAST it to clear the Lair for XP; once strong / the Lair is
// exhausted we translevel-travel back here and dive. s_subbranch_diff caches its score
// so a later, easier entrance replaces it. Empty until an entry is seen.
static level_pos s_subbranch;
static int       s_subbranch_diff = 999;

// The Dungeon's Lair entrance, recorded when first seen so we can DEFER it (grind
// the deeper Dungeon to AP_LAIR_XL first, then translevel-travel back and enter).
static level_pos s_lair_pos;

// True if ASCENDING from the current level lands us somewhere safe to fight: either
// we leave the branch (depth<=1, onto the already-explored parent level) or the
// level directly above has been CLEARED. Ascending into an UNCLEARED level merges
// its resident pack with whatever is chasing us -- the 9-monster yak+wolf+mamba
// surround that repeatedly killed seed 30 at Lair:2 when peel_herd / stairdance
// danced up into an uncleared Lair:1. Used to suppress every "flee/peel UP" path.
static bool _safe_to_ascend()
{
    const level_id cur = level_id::current();
    if (cur.depth <= 1)
        return true;
    return s_cleared_levels.count(level_id(cur.branch, cur.depth - 1)) > 0;
}

// MODE unique-reset (user strategy for Jeremiah): on MEETING a hostile unique, don't grind
// it down where we stand (it kites via blink, summons a butterfly screen, and any local pack
// piles on). Instead RESET the encounter: walk to the nearest up-stair and ascend to the
// cleared level above WITHOUT the unique following (take the stair only when it is NOT
// adjacent, grid_distance>=2 -- followers must be adjacent), rest to full + (on return) quaff
// Might, then descend back. The unique is slow and lingers near the stair, so we re-engage it
// fresh -- full HP, buffed, isolated from any pack, with the stair right there to bail. ONE
// reset per unique (s_reset_done_mid) so we then COMMIT to the fight (no ascend/descend
// oscillation; survival/retreat still own a genuine crit). Off-switch AP_NO_UNIQUE_RESET.
static int s_reset_done_mid = 0;
static command_type _mode_unique_reset()
{
    // DEMOTED (FEATURE-6): off by default; a hostile unique hands off. Re-enable with AP_UNIQUE_RESET=1.
    if (!_legacy_tactic_on("AP_UNIQUE_RESET"))
        return CMD_NO_CMD;
    if (!_safe_to_ascend())
        return CMD_NO_CMD;                  // no cleared level above to prep on -> fight here
    monster *u = nullptr;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (m && m->visible_to(&you) && m->attitude == ATT_HOSTILE
            && !_ap_harmless(m) && mons_is_unique(m->type))
        {
            u = m;
            break;
        }
    }
    if (!u)
        return CMD_NO_CMD;
    if ((int) u->mid == s_reset_done_mid)
        return CMD_NO_CMD;                  // already reset this unique -> commit, fight it
    const dungeon_feature_type hf = env.grid(you.pos());
    if (_is_up_stair(hf))
    {
        if (grid_distance(you.pos(), u->pos()) >= 2)
        {
            s_reset_done_mid = u->mid;      // commit: never reset this unique again
            _ap_why("unique-reset: ascend to heal+Might, then return to fight the unique fresh");
            return CMD_GO_UPSTAIRS;
        }
        return CMD_NO_CMD;                  // unique adjacent -> don't drag it up; combat/wait
    }
    const coord_def up = _nearest_feat(_is_up_stair);
    if (up.origin())
        return CMD_NO_CMD;                  // no up-stair reachable -> fight / hunt instead
    if (grid_distance(u->pos(), up) < grid_distance(you.pos(), up))
        return CMD_NO_CMD;                  // stair is past the unique -> don't walk into it
    _ap_why("unique-reset: head to the up-stair to reset the encounter");
    return _step_toward(up);
}

// MODE stair_lure -- DON'T OPEN-CHARGE A DANGEROUS PACK; PEEL IT ONE AT A TIME.
// The death this fixes: seed 30 descends to D:7 at full HP onto a two-headed ogre
// (NASTY) + a hornet, in the OPEN, on the arrival up-stair. The greedy combat
// policy walked toward the ogre, both monsters reached it at once, and it was
// bursted 72->dead in 4 turns (the hornet's poison sealed it). A human in that
// spot does NOT charge: stand on the up-stair, let the fastest enemy come close,
// lure it UP onto the already-cleared level above, kill it 1v1, rest to full, then
// come back down to face a thinned pack. Repeat. (Trog's Hand regen too, if piety
// has reached rank 2 -- at the D:7 death piety was only 34, one short of 50.)
//
// Fires only for a genuine overmatch: a NASTY-tier monster present AND >=2
// hostiles (a lone monster -> normal berserk-combat), we can SAFELY ascend (the
// level above is cleared -- else luring up just merges packs), and we're healthy
// (survival/retreat own the low-HP case). Pure-melee packs: hold the stair and
// peel. If a ranged attacker is in the pack, waiting just eats its shots, so we
// fall through to combat (which rushes/kills casters). Below retreat/rune_rush so
// it never disturbs the rune dive; converges because each peel removes >=1 from
// the pack until normal combat can finish it.
// Down-stairs (level + coord) that lead straight into a known nasty pack: after a
// lure-bail we mark the descent we fled through so the descend policy reroutes to a
// DIFFERENT stair and lands us elsewhere, away from the pack ("go down the OTHER
// stairs" -- the part the first attempt missed, which made it oscillate back into
// the same ogre+hornet). s_lure_fled bridges the two decisions (ascend, then arrive
// above on the down-stair to mark).
static set<level_pos> s_avoid_down;
static bool           s_lure_fled = false;

// STAIR-FIRST sweep (issue 4): downstairs already routed-to / charted on each level, so
// the sweep terminates and survives a reload (persisted alongside s_avoid_down).
static set<level_pos> s_visited_down;
// Arrival shout/wait state (issue 4): set when we just DESCENDED to a new level.
static bool      s_pending_arrival = false;
static bool      s_arrival_shouted = false;
static int       s_arrival_waits   = 0;

static command_type _mode_stair_lure()
{
    if (getenv("AP_NO_LURE"))
        return CMD_NO_CMD;
    if (_peel_fight_stance())
        return CMD_NO_CMD;   // R3: the peeled followers are the chosen fight
    if (_blinker_swarm())
        return CMD_NO_CMD;                       // can't lure teleporters to a stair -- combat
                                                 // cleaves them in place / we navigate past
    const threat_survey s = _survey();
    if (you.hp * 100 < you.hp_max * 40)
        return CMD_NO_CMD;                       // hurt -> survival/retreat handle it
    if (!_should_funnel())
        return CMD_NO_CMD;                       // FEATURE-12 cleave-hold: weak pack -> cleave
    if (!_safe_to_ascend())
        return CMD_NO_CMD;                       // no cleared level above to bail to

    int hostiles = 0;
    monster *nearest = nullptr;
    int nd = INT_MAX;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || _ap_harmless(m))
        {
            continue;
        }
        ++hostiles;
        const int d = grid_distance(you.pos(), m->pos());
        if (d < nd) { nd = d; nearest = m; }
    }
    if (!nearest)
        return CMD_NO_CMD;

    // A genuine overmatch to bail from rather than open-charge:
    //  - NASTY group: a NASTY-tier monster with backup (two-headed ogre + hornet) --
    //    bail whenever it isn't yet adjacent.
    //  - TOUGH group seen at RANGE: >=2 tough monsters still >=4 tiles off (a 6-wight
    //    + kobold-brigand pack ground seed 30 to death at D:7 -- each wight only
    //    "tough", but the open pack is a kill). Only while FAR: that's a clean bail
    //    with no follower, and a reroute lands us away from the nest. Once they're
    //    close we're committed (stairdance/position/combat own it) -- bailing then
    //    just bleeds HP on the way to the stair.
    // A lone monster, or a small distant easy group, -> normal berserk-combat.
    const bool nasty_grp = s.max_threat >= MTHRT_NASTY && hostiles >= 2 && nd > 1;
    const bool tough_grp = s.max_threat >= MTHRT_TOUGH  && hostiles >= 2 && nd >= 4;
    if (!nasty_grp && !tough_grp)
        return CMD_NO_CMD;

    // Sustain with Trog's Hand regen if it's unlocked (piety >= 50; was 34 at the
    // D:7 death -- inert there, correct once piety climbs).
    if (!you.duration[DUR_TROGS_HAND] && _can_invoke(ABIL_TROG_HAND))
    {
        const command_type r = _invoke_or_handoff(ABIL_TROG_HAND, "invoke Trog's Hand");
        if (r != CMD_NO_CMD) return r;
    }

    // Bail to the cleared level above BEFORE the pack reaches us (no follower comes
    // with us since none is adjacent), then reroute down a different stair.
    const dungeon_feature_type hf = env.grid(you.pos());
    if (_is_up_or_exit(hf))
    {
        s_lure_fled = true;                       // mark the descent we flee through
        return CMD_GO_UPSTAIRS;
    }

    // Not on a stair: retreat to an up-stair we can reach WITHOUT marching through
    // the pack -- the nearest up-stair/exit we are strictly closer to than the
    // nearest hostile is. (The single nearest stair may sit right by the pack;
    // a farther one behind us is the safe bail -- this is how we back out of a
    // wight nest we explored into rather than charging it.) None safe -> fight.
    coord_def up;
    int upd = INT_MAX;
    for (rectangle_iterator ri(1); ri; ++ri)
    {
        if (!env.map_knowledge(*ri).known()
            || !_is_up_or_exit(env.map_knowledge(*ri).feat()))
        {
            continue;
        }
        const int myd = grid_distance(you.pos(), *ri);
        if (grid_distance(nearest->pos(), *ri) <= myd)
            continue;                            // stair is by/behind the pack
        if (myd < upd) { upd = myd; up = *ri; }
    }
    if (up.origin())
        return CMD_NO_CMD;                        // no safe up-stair -> fight here
    return _step_toward(up);                      // CMD_NO_CMD falls through to combat
}

// MODE peel_herd -- OPEN-TERRAIN HERD DISCIPLINE.
// Matcher: a real herd (>= AP_HERD, default 4, hostiles within 3 tiles) closing in
// OPEN terrain (no corridor walls to limit how many reach us), we're healthy
// enough to maneuver, and the fight is NOT a clean model win (a big melee herd
// spikes well above its mean -- see _eval_fight's variance margin). This is
// exactly how seed 30 died: it walked into a 6-yak herd in the open at Lair:1 and
// got spiked 88->dead while the greedy combat policy kept trading blows.
// Action: get onto the nearest up-stair and ascend to PEEL the herd -- only the
// 1-2 adjacent followers come with us onto the level above, where the war-axe
// cleave shreds them; descend to re-engage a thinned herd. Preempts the combat
// policy's lethal walk into the open. Falls through (to stairdance/position/
// combat) when no up-stair is reachable.
static command_type _mode_peel_herd()
{
    static const int herd_min = []{
        const char *e = getenv("AP_HERD"); int v = e ? atoi(e) : 4;
        return v > 0 ? v : 4;
    }();

    // SPECIFIC to open herd branches (Lair and its sub-branches): the Dungeon is
    // corridors/rooms where stairdance + corridor positioning already handle packs
    // and got us this far -- firing here regressed seed 30 (D:7). Keep this matcher
    // out of the Dungeon so it composes instead of disturbing tuned situations.
    if (level_id::current().branch == BRANCH_DUNGEON)
        return CMD_NO_CMD;
    if (const char *t = getenv("AP_T"))     // A/B knob: "nopeel" disables peeling
        if (string(t).find("nopeel") != string::npos)
            return CMD_NO_CMD;
    if (_peel_fight_stance())
        return CMD_NO_CMD;   // R3: kill the peeled followers in place
    if (_blinker_swarm())
        return CMD_NO_CMD;                  // can't peel teleporters; fight in place

    monster *prim = _nearest_hostile();
    if (!prim)
        return CMD_NO_CMD;
    if (you.hp * 100 < you.hp_max * 35)
        return CMD_NO_CMD;                 // too hurt to maneuver; survival owns it
    if (!_should_funnel())
        return CMD_NO_CMD;                 // FEATURE-12 cleave-hold: weak pack -> cleave
    if (_open_neighbors(you.pos()) <= 3)
        return CMD_NO_CMD;                 // already in a choke: stand and fight

    const threat_survey s = _survey();
    // A serious herd only: a TOUGH/NASTY pack (relative to our XL). We must NOT
    // gate on _eval_fight's winnable here -- pre-contact the herd is at distance 2-3
    // so incoming==0 and the fight looks "winnable", which is exactly the trap that
    // walked seed 30 into a 6-yak herd. Threat level anticipates the surround.
    if (s.max_threat < MTHRT_TOUGH)
        return CMD_NO_CMD;
    // Count the herd within LOS-ish range (<=6), NOT just adjacent: we must start
    // for the exit BEFORE we're surrounded in the open, or the retreat path runs
    // through the herd (which is how seed 30 died -- it explored away from the exit
    // and got caught far from it).
    int herd = 0;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (m && m->visible_to(&you) && m->attitude == ATT_HOSTILE
            && !_ap_harmless(m) && grid_distance(you.pos(), m->pos()) <= 6)
        {
            ++herd;
        }
    }
    if (herd < herd_min)
        return CMD_NO_CMD;                 // not a herd: let normal combat handle it

    // Prefer peeling DOWN to a fresh, deeper level: it splits the herd AND
    // progresses toward the rune, and AVOIDS peeling UP into an uncleared level --
    // which MERGES the two levels' packs (a 9-monster surround killed seed 30 at
    // Lair:2 when it danced up into an uncleared Lair:1). Fall back to the up/exit
    // only if no down stair is reachable. HOLD on the stair and take it the instant
    // 1-2 are adjacent so only those few follow.
    const coord_def dn = _nearest_reachable_feat(_is_down_stair);
    const coord_def up = _nearest_reachable_feat(_is_up_or_exit);
    const bool go_down = !dn.origin();
    // Only an UP/exit stair is reachable but ascending would MERGE this herd with
    // an uncleared level above (see _safe_to_ascend): do NOT peel up. Fall through
    // to position/combat and fight in place -- a choke beats two merged packs.
    if (!go_down && !_safe_to_ascend())
        return CMD_NO_CMD;
    const coord_def t = go_down ? dn : up;
    if (t.origin())
        return CMD_NO_CMD;                  // no reachable stair: fall through
    if (you.pos() == t)
    {
        if (s.adjacent < 1)
            return CMD_WAIT;                // hold; let the herd come to the stair
        return go_down ? CMD_GO_DOWNSTAIRS : CMD_GO_UPSTAIRS;
    }
    const command_type step = _step_toward(t);
    if (step != CMD_NO_CMD)
        return step;                       // move to the chosen stair
    return CMD_NO_CMD;                      // unreachable: fall through
}

// True stairdancing: against a pack too big to fight head-on at a dangerous depth,
// dance on an up-stair. Ascending takes only the 1-2 *adjacent* followers up with
// us onto the (already-cleared, safe) level above, where we kill them and rest;
// descending re-engages a pack now thinned by those kills. Repeating peels a
// deadly pack apart a couple monsters at a time -- the canonical melee answer to
// being surrounded, and the thing flat flee-to-stairs (late, unproductive) lacked.
// Fires only at depth, for a real pack, while healthy enough to reach the stair.
// STAIRDANCE -- the core anti-surround tactic: vs a PACK, retreat to an up-stair
// BEFORE we're enveloped, lure the (melee) pack onto us there, then ascend so only
// the 1-2 adjacent followers come onto the CLEARED level above; kill them, descend
// the same stair, repeat against a thinned pack. Works at ALL depths now that the
// cleared-levels memory survives reload (persisted in the save) so _safe_to_ascend
// is accurate. The user's directive: the pilot must never fight surrounded -- always
// keep a stair to lure enemies to.
static command_type _policy_stairdance()
{
    if (getenv("AP_NO_STAIRDANCE"))
        return CMD_NO_CMD;
    if (_peel_fight_stance())
        return CMD_NO_CMD;   // R3: we PEELED these few up here -- kill them, don't re-flee
    if (you.hp * 100 < you.hp_max * 35)
        return CMD_NO_CMD; // too hurt to reach the stair; survival/retreat own it
    if (!_should_funnel())
        return CMD_NO_CMD; // FEATURE-12 cleave-hold: weak pack -> stand and cleave
    if (!_safe_to_ascend())
        return CMD_NO_CMD; // no CLEARED level above to peel onto (else packs merge)
    if (_blinker_swarm())
        return CMD_NO_CMD; // teleporters can't be peeled; fight in place

    // Count the pack within LOS-ish range (<=5) -- start for the stair while they're
    // still CLOSING, not once they've surrounded us. Note ranged attackers (waiting
    // on the stair under fire is futile).
    int pack = 0, adj = 0;
    bool ranged = false;   // a real CASTER (spell/smite) -- walking to a stair past it
                           // is futile; a mundane thrower (dart slug) doesn't count.
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || _ap_harmless(m))
        {
            continue;
        }
        const int d = grid_distance(you.pos(), m->pos());
        if (d <= 5) ++pack;
        if (d <= 1) ++adj;
        if (m->has_spells() || m->is_actual_spellcaster() || m->is_priest())
            ranged = true;
    }
    if (pack < 3)
        return CMD_NO_CMD; // not a pressing pack -- let combat/position handle it

    const dungeon_feature_type hf = env.grid(you.pos());
    if (_is_up_stair(hf))
    {
        if (adj >= 1)
            return CMD_GO_UPSTAIRS;      // followers adjacent -> peel them up
        if (ranged)
            return CMD_NO_CMD;           // don't stall on the stair under ranged fire
        return CMD_WAIT;                 // melee pack closing -> lure them to the stair
                                         // (CMD_WAIT, not CMD_SAFE_WAIT: the latter is a
                                         //  NO-OP with a monster in view -> busy-loop)
    }
    // Not on a stair, and already engaged (adj>=1): walking to a far stair only
    // helps vs a MELEE pack (they follow single-file -> peel). Vs a CASTER warband it
    // is futile -- they blast/confuse us the whole walk -- and wobbling toward a stair
    // dithered seed 4 to death on D:8. So when engaged AND a caster is present, stop:
    // fight in place (buff + combat focus-kill the casters). Melee packs still peel.
    if (adj >= 1 && ranged)
        return CMD_NO_CMD;
    const coord_def t = _nearest_feat(_is_up_stair);
    if (t.origin())
        return CMD_NO_CMD;
    if (_nearest_hostile()
        && grid_distance(_nearest_hostile()->pos(), t)
           < grid_distance(you.pos(), t))
    {
        return CMD_NO_CMD;              // stair is past the pack -> fight/position
    }
    return _step_toward(t);
}

// ===========================================================================
// STAIR-LURE KILL LOOP (ROUND-3 R3)
//
// The point of luring 2 of a 10-pack up a stair and killing them is LOST if we then
// wander to a DIFFERENT stair -- the 8 survivors regroup below and we meet them later
// at full strength somewhere worse. With the R2 monster memory we now KNOW how many
// remain below and roughly where (they gather around the stair they watched us leave
// by). So: after a peel-ascend with survivors below, run a CYCLE -- kill the followers,
// top off, re-descend the SAME stair, lure the next 1-2 up, repeat -- until the
// remembered count near that stair reaches zero (or a round cap / a fight the model
// calls hopeless ends the cycle). While the cycle is live the tough-pack handoff is
// SOFTENED when we stand ON the below-stair tile at decent HP: the gathered pack at a
// stair is exactly the fight the cycle exists to take (escape is one keypress away).
// ===========================================================================

struct lure_cycle
{
    bool      active = false;
    level_id  above, below;
    coord_def above_stair;   // the down-stair tile we land on (and re-descend by)
    coord_def below_stair;   // the up-stair tile below (where the pack gathers)
    int       rounds = 0;
};
static lure_cycle s_lure_cycle;

// Remembered (not-yet-killed) hostiles on `lev` last seen within `r` of `near_pos`.
static int _mem_count_near(const level_id &lev, const coord_def &near_pos, int r)
{
    int n = 0;
    for (const auto &kv : s_mon_mem)
    {
        const mon_mem &e = kv.second;
        if (e.level == lev && grid_distance(near_pos, e.last_pos) <= r)
            ++n;
    }
    return n;
}

// Σ of the top-3 remembered incoming DPRs near the below stair -- the at-the-stair
// simultaneous attackers bound (a 1-tile stair fight caps how many can hit us).
static double _mem_top3_incoming(const level_id &lev, const coord_def &near_pos, int r)
{
    vector<double> inc;
    for (const auto &kv : s_mon_mem)
    {
        const mon_mem &e = kv.second;
        if (e.level == lev && grid_distance(near_pos, e.last_pos) <= r)
            inc.push_back(e.incoming_dpr);
    }
    sort(inc.begin(), inc.end(), std::greater<double>());
    double s3 = 0.0;
    for (size_t i = 0; i < inc.size() && i < 3; ++i)
        s3 += inc[i];
    return s3;
}

static void _lure_cycle_end(const char *why)
{
    if (!s_lure_cycle.active)
        return;
    _runlog("DECISION", "lure_cycle: END (%s) below=%s rounds=%d", why,
            s_lure_cycle.below.describe().c_str(), s_lure_cycle.rounds);
    s_lure_cycle = lure_cycle();
}

// Called from _decide when a DELIBERATE ascend lands us one level up: if remembered
// survivors are gathered near the stair we left by, open (or continue) the cycle.
static void _lure_cycle_on_ascend(const level_id &below, const coord_def &below_pos)
{
    if (!_mem_on() || getenv("AP_NO_LURE_CYCLE"))
        return;
    const int remaining = _mem_count_near(below, below_pos, 12);
    if (remaining < 1)
    {
        _lure_cycle_end("ascended with nothing left below");
        return;
    }
    if (s_lure_cycle.active && s_lure_cycle.below_stair == below_pos
        && s_lure_cycle.below == below)
    {
        s_lure_cycle.rounds++;
        s_lure_cycle.above_stair = you.pos();   // re-anchor (same stair, fresh landing)
    }
    else
    {
        s_lure_cycle = lure_cycle();
        s_lure_cycle.active = true;
        s_lure_cycle.above = level_id::current();
        s_lure_cycle.below = below;
        s_lure_cycle.above_stair = you.pos();
        s_lure_cycle.below_stair = below_pos;
        s_lure_cycle.rounds = 1;
    }
    _runlog("DECISION", "lure_cycle: round %d, %d remembered below near stair",
            s_lure_cycle.rounds, remaining);
}

// STAIR-FIGHT STANCE: we stand ON an up-stair with a CLEARED level above, healthy, and
// no caster/archer in view (those hit us on the stair, ruining the dance). A melee pack
// closing on this tile is the fight stairdance exists to take -- ascend peels 1-2
// followers, escape is one keypress away. _ap_danger_all softens the tough-pack
// trigger in this stance so the copilot RUNS the lure loop (initial descend AND every
// lure-cycle round) instead of pausing on the very pack it deliberately engaged.
static bool _stair_fight_stance()
{
    if (getenv("AP_NO_LURE_CYCLE"))
        return false;
    if (getenv("AP_STANCE_DIAG"))
        _runlog("DECISION", "stance-diag: feat_up=%d safe_asc=%d hp_ok=%d",
                (int) _is_up_or_exit(env.grid(you.pos())), (int) _safe_to_ascend(),
                (int) (you.hp * 100 >= you.hp_max * 60));
    if (!_is_up_or_exit(env.grid(you.pos())))
        return false;
    if (!_safe_to_ascend())
        return false;
    if (you.hp * 100 < you.hp_max * 60)
        return false;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || _ap_harmless(m))
        {
            continue;
        }
        // Only SUSTAINED ranged pressure disqualifies the stance -- a caster/priest
        // (blasts/smites us on the stair) or a launcher/archer (shoots every turn).
        // A mere throwable-carrier (gnoll with a spear) tosses once and then closes
        // into exactly the melee stair fight we want -- same line stairdance draws.
        if (m->has_spells() || m->is_actual_spellcaster() || m->is_priest()
            || m->is_archer() || m->launcher())
        {
            return false;                 // it shoots us ON the stair: keep the handoff
        }
    }
    return true;
}

// PEEL-FIGHT STANCE: the symmetric upper-level half of the stair fight. We just peeled
// 1-3 followers up onto the CLEARED level (the lure cycle is live and we are near its
// down-stair) -- killing those few IS the plan; pausing on "tough pack" here would hand
// the human every round of the loop. Soften the tough-pack trigger while the follower
// count stays small and HP is workable (the 40% HP trigger + survival still guard).
static bool _peel_fight_stance()
{
    if (!s_lure_cycle.active || getenv("AP_NO_LURE_CYCLE"))
        return false;
    if (level_id::current() != s_lure_cycle.above)
        return false;
    if (grid_distance(you.pos(), s_lure_cycle.above_stair) > 3)
        return false;
    if (you.hp * 100 < you.hp_max * 45)
        return false;
    int pack = 0;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (m && m->visible_to(&you) && m->attitude == ATT_HOSTILE
            && !_ap_harmless(m))
        {
            ++pack;
            // Sustained-ranged followers void the stance, same as the stair side.
            if (m->has_spells() || m->is_actual_spellcaster() || m->is_priest()
                || m->is_archer() || m->launcher())
            {
                return false;
            }
        }
    }
    return pack >= 1 && pack <= 3;
}

// The cycle policy: acts only on the (cleared) level ABOVE, between fights -- kill
// followers first (combat pre-empts), top off (rest pre-empts), then re-descend the
// SAME stair into the thinned pack. Ends when memory says the stair is clear, a round
// cap trips, or the remembered fight is hopeless even at a stair.
static command_type _mode_lure_cycle()
{
    if (!s_lure_cycle.active)
        return CMD_NO_CMD;
    const level_id here = level_id::current();
    if (here == s_lure_cycle.below)
        return CMD_NO_CMD;                    // down fighting: combat/stairdance own it
    if (here != s_lure_cycle.above)
    {
        _lure_cycle_end("left the cycle levels");
        return CMD_NO_CMD;
    }
    if (_nearest_hostile())
        return CMD_NO_CMD;                    // followers up here: combat owns them
    const int remaining = _mem_count_near(s_lure_cycle.below,
                                          s_lure_cycle.below_stair, 12);
    if (remaining < 1)
    {
        // Pack cleared: the stair is safe again -- unmark any lure-flee avoidance so
        // the descend policy may take it normally.
        s_avoid_down.erase(level_pos(here, s_lure_cycle.above_stair));
        _lure_cycle_end("pack cleared");
        return CMD_NO_CMD;
    }
    if (s_lure_cycle.rounds > 8)
    {
        _lure_cycle_end("round cap");
        return CMD_NO_CMD;
    }
    if (you.hp * 100 < you.hp_max * 85)
        return CMD_NO_CMD;                    // rest (above this policy) tops us off
    // The at-the-stair fight check: can we take >=3 rounds from the 3 hardest
    // remembered survivors? (At a stair at most ~3 hit simultaneously; one keypress
    // retreats.) Hopeless -> end the cycle (the stair stays avoided; descend reroutes).
    const double top3 = _mem_top3_incoming(s_lure_cycle.below,
                                           s_lure_cycle.below_stair, 12);
    if (top3 > 0.01 && you.hp / top3 < 3.0)
    {
        _lure_cycle_end("remembered pack too hot even at the stair");
        return CMD_NO_CMD;
    }
    if (you.pos() == s_lure_cycle.above_stair)
    {
        _ap_why(make_stringf("lure-cycle: re-descend (round %d, %d remain below)",
                             s_lure_cycle.rounds, remaining));
        return CMD_GO_DOWNSTAIRS;
    }
    const command_type step = _step_toward(s_lure_cycle.above_stair);
    if (step != CMD_NO_CMD)
    {
        _ap_why(make_stringf("lure-cycle: back to the stair (%d remain below)",
                             remaining));
        return step;
    }
    _lure_cycle_end("cycle stair unreachable");
    return CMD_NO_CMD;
}

// Buff into a tough melee fight while still healthy. Minotaurs hit very hard
// under Might/Berserk, so ending a dangerous fight faster both prevents
// attrition deaths and accelerates leveling (the other dominant death factor).
// Only fires at high HP against an imminent (<=2 tiles) tough/nasty hostile so a
// buffed kill, not a buffed retreat, is the plan.
static command_type _policy_buff()
{
    if (you.berserk() || you.duration[DUR_EXHAUSTED] || you.duration[DUR_MIGHT])
        return CMD_NO_CMD;

    const threat_survey s = _survey();
    // R3: never buff (or escalate a buff-want) against a pack that is entirely ASLEEP/
    // unaware -- we strike first with stab multipliers and the "fight" may be over
    // before it starts. Buffing pre-stab burned the test wolves' Might and, worse,
    // PAUSED the session on the consumable escalation while nothing was even awake.
    {
        bool awake = false;
        for (monster_near_iterator mi(&you); mi; ++mi)
        {
            monster *m = *mi;
            if (m && m->visible_to(&you) && m->attitude == ATT_HOSTILE
                && !_ap_harmless(m) && !m->asleep())
            {
                awake = true;
                break;
            }
        }
        if (!awake)
            return CMD_NO_CMD;
    }
    // DEMOTED (FEATURE-6): the aggressive Might/Haste-on-a-unique spend (lower HP gate,
    // unique-only buff trigger, zero-reserve Might, berserk-potion vs a unique) is OFF
    // by default -- a hostile unique hands off now, so we never autonomously burn scarce
    // resources to win a unique fight. It returns only when a legacy unique-fighting
    // tactic is explicitly re-enabled (AP_HUNT / AP_UNIQUE_RESET); the Berserk / Finesse
    // / Heroism behaviour for bearable fights is UNCHANGED.
    const bool legacy_unique = _legacy_tactic_on("AP_HUNT")
                            || _legacy_tactic_on("AP_UNIQUE_RESET");
    // Buff at >=60% HP normally, but down to >=40% vs a hostile UNIQUE (legacy only) or a
    // ranged/smiter foe: those burst fast (AC-ignoring smite) and a BUFFED fast kill is the
    // survival play, so don't wait for a 60%-HP window the fight may never give us (issue 3:
    // Might/Berserk vs Jeremiah, who we engage already chipped by its butterfly screen + smite).
    const bool danger_foe = (legacy_unique && _hostile_unique_near(3)) || s.ranged;
    if (you.hp * 100 < you.hp_max * (danger_foe ? 40 : 60))
        return CMD_NO_CMD;
    // Worth a buff: an imminent pack (>= buff_pack hostiles within 2 tiles) or a
    // single genuinely tough/nasty monster within striking range.
    const bool pack  = s.within2 >= cfg().buff_pack;
    const bool tough = s.adjacent >= 1 && s.max_threat >= MTHRT_TOUGH;
    // A hostile UNIQUE within striking range is buff-worthy even when its (possibly
    // harmless) summon screen keeps adjacency/pack counts low -- this lets Might be
    // quaffed BEFORE engaging Jeremiah (issue 3). DEMOTED (FEATURE-6): legacy-only.
    const bool unique = legacy_unique && _hostile_unique_near(2);
    if (!pack && !tough && !unique)
        return CMD_NO_CMD;

    // Conserve berserk vs a trivial-only fight (swamp worms) so it is off cooldown
    // for the Swamp's real burst threats (bunyip/goliath frog/bog body). See
    // _only_trivial_near -- per-monster-type, so the Lair is untouched.
    if (_only_trivial_near())
        return CMD_NO_CMD;

    // Okawaru's Heroism (rank 1, piety>=30) is a flat skill boost -- +to-hit, AC,
    // EV and damage on every swing -- and is reachable at the piety we actually
    // reach, unlike Trog's higher-rank payload. _invoke no-ops if not worshipped
    // or below rank, so both gods' buff paths are safe to list unconditionally.
    // Heroism/Finesse (Okawaru) cost no exhaustion -- always fine. Guard the re-cast:
    // re-invoking while already active just leaks piety (2/5 per turn) and starves the
    // higher-rank abilities. (Neutral on seed 30, which worships Trog -> _invoke no-op.)
    if (!you.duration[DUR_HEROISM] && _can_invoke(ABIL_OKAWARU_HEROISM))
    {
        const command_type r = _invoke_or_handoff(ABIL_OKAWARU_HEROISM,
                                                  "invoke Heroism");
        if (r != CMD_NO_CMD) return r;
    }
    if (s.max_threat >= MTHRT_TOUGH && !you.duration[DUR_FINESSE]
        && _can_invoke(ABIL_OKAWARU_FINESSE))
    {
        const command_type r = _invoke_or_handoff(ABIL_OKAWARU_FINESSE,
                                                  "invoke Finesse");
        if (r != CMD_NO_CMD) return r;
    }

    // BERSERK math (user guidance) -- applied ONLY in Lair sub-branches (Swamp etc.),
    // where back-to-back hard monsters + the post-berserk exhaustion is the killer.
    // Outside sub-branches we berserk unconditionally as before, so the (fragile,
    // deterministic) D:1->Lair path that reliably reaches the Swamp is UNCHANGED --
    // gating berserk in the Dungeon/Lair forks that path to an earlier death.
    // In a sub-branch: berserk only for a DECISIVE kill (berserking a fight we won't
    // surely win just leaves us EXHAUSTED + slowed mid-fight = a death sentence).
    // Project berserk (~2x cleave DPR via +damage & faster swings, +50% max HP): we
    // must clear the engaged pack comfortably before it could drop us. And raise
    // Trog's Hand FIRST so its regen sustains us through the rage and speeds the
    // post-berserk recovery (we then rest off the exhaustion -- see _policy_rest).
    // Berserk discipline applies ONLY in a Lair sub-branch (Swamp etc.) -- where
    // back-to-back hard monsters + post-berserk exhaustion is the killer, and where
    // the entire pre-dive path stays byte-identical to baseline (any change in the
    // Dungeon/Lair forks the fragile, deterministic route that reaches the rune
    // branch). Two parts: (1) conserve berserk on a fight we already win comfortably
    // unbuffed (>2x time margin) so it is off cooldown -- and we are not exhausted --
    // for the next harder monster; (2) raise Trog's Hand first to sustain the rage.
    // Berserk discipline EVERYWHERE now (was sub-branch-only): conserve berserk on a
    // fight we already win comfortably unbuffed (>2x time margin), so it is OFF COOLDOWN
    // -- and we are not left exhausted -- for the next genuinely dangerous monster. seed
    // 30 died at D:7 because it had wasted berserk on minor Dungeon fights and a
    // two-headed ogre then bursted it with berserk unavailable. We still berserk any
    // risky fight that berserk turns into a sure kill (packs, ogres) -- only TRIVIAL
    // fights are skipped, so this strictly improves berserk timing.
    monster *bprim = _nearest_hostile();
    bool do_berserk = true;
    if (bprim)
    {
        const fight_eval fe = _eval_fight(bprim);
        // Berserk when EITHER (a) a NASTY-threat monster is in play -- the damage model
        // UNDER-estimates these (it rated the two-headed ogre that bursted seed 30 at
        // D:7 a "comfortable win", so it fought unbuffed and died), so trust the engine
        // threat level over the model; OR (b) the model itself says we don't win with a
        // >2x time margin. Otherwise conserve (comfortable non-nasty fight) so berserk
        // is off cooldown for the next real threat.
        // A UNIQUE or a SMITER (ranged, AC-ignoring) is dangerous beyond its threat
        // tier and the model under-rates it -- Menkaure (a "tough" smiting mummy
        // unique) was rated a comfortable win, so berserk was conserved and it
        // out-damaged seed 30 to death at D:6. Force the berserk for those too.
        const bool dangerous = mons_is_unique(bprim->type) || _ranged_threat(bprim);
        // OBSERVED bleed-out override: if we lost >=10% max HP during the last turn
        // while a TOUGH+ monster is adjacent, we are LOSING in practice even if the
        // model says "winnable" (it over-rates our DPR -- ignores the to-hit misses
        // that let an evasive cane toad sting seed 30 to death at Lair:2 unbuffed).
        // Trust the observation and rage to END the fight fast.
        // EVERYWHERE (not just the Lair): if we lost >=10% max HP in one turn while a
        // hostile is adjacent, we're losing in practice -- the model over-rates our
        // DPR (to-hit misses) and conserves berserk on fights that actually kill us
        // (gnoll/orc packs at low XL bled seed deaths in the test suite). Rage now.
        const bool bleeding = s_hp_drop_last_turn * 10 >= you.hp_max
                           && s.adjacent >= 1;
        (void) dangerous;
        // Berserk ANY genuinely tough fight (TOUGH+ adjacent or in a pack) -- for
        // surviving/clearing a level, ending the fight fast beats conserving berserk
        // (the conserve-on-"winnable" gate kept losing fights the model over-rated:
        // a vampiric gnoll sergeant ground down seed 4 at D:8 unbuffed). Still skip
        // pure-trivial fights (handled by _only_trivial_near above).
        do_berserk = s.max_threat >= MTHRT_TOUGH
                  || bleeding
                  || fe.die_rounds < fe.clear_rounds * 2.0;
        // FEATURE-13 (qw check_berserkable_enemies): never rage at a foe we cannot meet in
        // melee -- a kiter/ranged-only/fleeing foe leaves us raging at empty air, then
        // exhausted. Trog's Hand was already raised above for any nearby hostile, so
        // gating the whole berserk block here only suppresses the wasted rage.
        do_berserk = do_berserk && _berserk_reachable_foe();
    }
    if (do_berserk)
    {
        if (!you.duration[DUR_TROGS_HAND] && _can_invoke(ABIL_TROG_HAND))
        {
            const command_type r = _invoke_or_handoff(ABIL_TROG_HAND,
                                                      "invoke Trog's Hand");
            if (r != CMD_NO_CMD) return r;
        }
        if (_can_invoke(ABIL_TROG_BERSERK))
        {
            const command_type r = _invoke_or_handoff(ABIL_TROG_BERSERK,
                                                      "berserk (Trog)");
            if (r != CMD_NO_CMD) return r;
        }
        if (s.max_threat >= MTHRT_NASTY || unique)   // berserk-potion vs a hostile unique too
            if (item_def *p = _find_potion(POT_BERSERK_RAGE))
                if (you.can_go_berserk(true, true))
                {
                    const command_type r = _drink_or_handoff(p);
                    if (r != CMD_NO_CMD) return r;
                }
    }
    // Brothers in Arms (no exhaustion): berserk allies that absorb a nasty pack's
    // attacks -- worth it even when our own melee isn't a sure kill.
    if (s.max_threat >= MTHRT_NASTY && _can_invoke(ABIL_TROG_BROTHERS_IN_ARMS))
    {
        const command_type r = _invoke_or_handoff(ABIL_TROG_BROTHERS_IN_ARMS,
                                                  "summon Brothers in Arms");
        if (r != CMD_NO_CMD) return r;
    }
    // MIGHT/HASTE are scarce -- CONSERVE them for genuinely dangerous fights (e.g. Jeremiah),
    // not the early comfortable wins that drained all 3 Might potions before the bot reached
    // the fight that mattered (issue 1: the seed-1 run blew Might at incoming=0.2 on trivial
    // D:2-3 foes, then met Jeremiah unbuffed and lost the DPR race at 23 HP). Worth it only on
    // a NASTY tier, a high summed threat, or a fight the model says we do NOT win with a >2x
    // margin (Jeremiah's AC-ignoring smite + mindburst make its fight non-comfortable). The
    // bare unique / any-ranged triggers are gone -- they fired Might on trivial early uniques.
    bool buff_worth = getenv("AP_NO_BUFF_GATE")
                   || s.max_threat >= MTHRT_NASTY || s.threat_sum >= 10.0;
    if (!buff_worth)
        if (monster *mp = _nearest_hostile())
        {
            const fight_eval fe = _eval_fight(mp);
            buff_worth = fe.die_rounds < fe.clear_rounds * 2.0;  // not a comfortable win
        }
    // R3: in the STAIR-FIGHT STANCE the plan is the stairdance peel, not a potion spend
    // -- a Might/Haste escalation here would pause the session on the very pack the
    // stance deliberately engages. (Trog Berserk above keeps its own F13 materiality
    // gate; only the potion wants stand down.)
    if (buff_worth && (_stair_fight_stance() || _peel_fight_stance()))
        buff_worth = false;
    if (buff_worth)
    {
        // RESERVE one Might for a UNIQUE fight (Jeremiah): spend freely once a hostile unique
        // is in play, but otherwise keep a one-potion reserve so a scarce Might is still in
        // hand when we reach the unique. Guarantees Might for the reset+engage on Jeremiah.
        // DEMOTED (FEATURE-6): the zero-reserve unique spend is legacy-only; otherwise we
        // always keep the one-Might reserve (a unique hands off, never an autonomous fight).
        const int keep = (legacy_unique && _hostile_unique_near(LOS_DEFAULT_RANGE)) ? 0 : 1;
        if (_count_potion(POT_MIGHT) > keep)
            if (item_def *p = _find_potion(POT_MIGHT))
            {
                const command_type r = _drink_or_handoff(p);
                if (r != CMD_NO_CMD) return r;
            }
        if (item_def *p = _find_potion(POT_HASTE))
        {
            const command_type r = _drink_or_handoff(p);
            if (r != CMD_NO_CMD) return r;
        }
    }
    // Resistance vs an elemental/poison threat (swamp/fire/steam dragons, ice beasts,
    // adders): a big chunk of their damage is AC-ignoring, so halving it is worth a
    // potion. Only when we are not already resistant to the relevant element.
    if (s.max_threat >= MTHRT_TOUGH && !you.duration[DUR_RESISTANCE]
        && (player_res_fire(false) <= 0 || player_res_cold(false) <= 0
            || player_res_poison(false) <= 0))
    {
        if (item_def *p = _find_potion(POT_RESISTANCE))
        {
            const command_type r = _drink_or_handoff(p);
            if (r != CMD_NO_CMD) return r;
        }
    }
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
        {
            const command_type r = _read_or_handoff(sc);
            if (r != CMD_NO_CMD) return r;
        }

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
    // underleveled character into harder territory. BUT only ascend if the level
    // above is clear (_safe_to_ascend); fleeing up into an uncleared level just
    // merges its pack with our pursuers (the Lair:2->uncleared-Lair:1 surround).
    const dungeon_feature_type f = env.grid(you.pos());
    const bool asc = _safe_to_ascend();
    if (asc && _is_up_stair(f))
        return CMD_GO_UPSTAIRS;
    // NEVER flee DOWN: descending abandons the current level (which we must fully
    // explore before leaving) and dives a losing character deeper -- seed 2 fled down
    // at low HP and died on D:5 with D:4 uncleared. Flee UP to a cleared level, or fight.

    // Fleeing on FOOT from a ranged attacker is futile -- its bolts/orbs travel and
    // grind us down while we run for a distant stair (an orb spider's orb of
    // destruction killed seed 30 this way at Lair:2). With no stair right here to
    // drop the encounter, RUSH instead: yield to combat, which (focus_ranged) closes
    // on and kills the caster -- orb spiders et al. are low-HP, so ending the fight
    // fast beats running from its projectiles.
    if (_ranged_threat(m))
        return CMD_NO_CMD;

    if (asc)
    {
        const coord_def st = _nearest_feat(_is_up_stair);
        if (!st.origin())
            return _step_toward(st);
    }
    return CMD_NO_CMD; // nowhere to flee; stand and fight
}

// Monsters a fire-less war-axe Minotaur must NOT melee. A many-headed hydra
// regrows two heads per head we cut (no fire/acid to cauterise), so the fight
// never shortens while its many bites grind us down -- an 11-headed hydra killed
// seed 30 at Lair:2. Heads start at 4-8; >=6 is already a death trap at our XL.
static bool _is_do_not_melee(const monster *m)
{
    return m && mons_genus(m->type) == MONS_HYDRA
        && const_cast<monster *>(m)->heads() >= 6;
}

// When a do-not-melee monster is in view but NOT yet adjacent, skip the level past
// it (down stair = progress; else an up stair onto a CLEARED level) instead of
// engaging. Once it is adjacent we are committed -- yield to retreat/combat. Runs
// EVERYWHERE: a many-headed hydra is a do-not-melee threat in the Dungeon too.
static command_type _mode_avoid_hydra()
{
    monster *bad = nullptr;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (m && m->visible_to(&you) && m->attitude == ATT_HOSTILE
            && _is_do_not_melee(m))
        {
            bad = m;
            break;
        }
    }
    if (!bad || grid_distance(you.pos(), bad->pos()) <= 1)
        return CMD_NO_CMD; // none, or already adjacent (committed -- let combat run)

    const dungeon_feature_type hf = env.grid(you.pos());
    const bool asc = _safe_to_ascend();
    if (_is_stone_down(hf))
        return CMD_GO_DOWNSTAIRS;
    if (asc && _is_up_stair(hf))
        return CMD_GO_UPSTAIRS;
    coord_def st = _nearest_feat(_is_stone_down);
    if (st.origin() && asc)
        st = _nearest_feat(_is_up_stair);
    if (!st.origin())
        return _travel_to(st);
    return CMD_NO_CMD; // can't route past it; fall through to combat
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
            if (o != m && !_ap_harmless(o))
                continue; // don't body-block on a real monster -- but ram THROUGH a
                          // harmless one (a butterfly): the move resolves as a 1-HP
                          // kill, opening the path to the monster behind the screen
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
            && !_ap_harmless(m))
        {
            hostiles.push_back(m);
        }
    }
    if (hostiles.empty())
        return CMD_NO_CMD;

    const bool focus = cfg().focus_ranged;
    // SUMMONER FIRST: if any visible hostile is a SUMMON, the real threat is whatever
    // summoned it -- a summoner out-produces our kills if we chew on its disposable
    // minions (Eustachio's iron/crimson imps swarmed seed 6 at D:4). Target the
    // NON-summoned monster(s) first so the flood stops at the source. Gated on a summon
    // actually being present, so it never reorders an ordinary fight.
    bool any_summoned = false;
    for (const monster *m : hostiles)
        if (m->is_summoned()) { any_summoned = true; break; }
    stable_sort(hostiles.begin(), hostiles.end(),
        [focus, any_summoned](const monster *a, const monster *b)
        {
            if (any_summoned && a->is_summoned() != b->is_summoned())
                return !a->is_summoned(); // the summoner / real monster first
            // FEATURE-12 layered melee priority (qw attack.lua make_melee_attack order):
            // (1) los_danger foes (slow/torpor/howl/confuse auras) killed FIRST, then
            // (2) a STAB opportunity (sleeping/distracted/incapacitated -- a free huge-
            // multiplier kill a war axe should always take), then (3) orc priest/wizard
            // (the smiter/buffer) over plain orcs. These sit ABOVE the existing focus-
            // ranged / kill-weakest order; the summoner-first rule above stays on top.
            const bool al = _is_los_danger(a->type), bl = _is_los_danger(b->type);
            if (al != bl) return al;
            const bool as = find_player_stab_type(*a) != STAB_NO_STAB;
            const bool bs = find_player_stab_type(*b) != STAB_NO_STAB;
            if (as != bs) return as;
            const bool ao = _is_orc_caster(a->type), bo = _is_orc_caster(b->type);
            if (ao != bo) return ao;
            // B3: only foes that can actually hurt us at range count as "ranged" here --
            // a 0-incoming ranged-type is ordered like a melee foe, not focus-fired.
            if (focus && _ranged_focus(a) != _ranged_focus(b))
                return _ranged_focus(a); // ranged threats first
            // Then KILL THE WEAKEST first: fewest HP -> dies soonest -> removes an
            // attacker fastest, shrinking the pack's incoming DPR each turn (robust vs
            // marginal pack fights, where attrition is decided by how fast the pack
            // thins). Adjacent-first within that (no walking past a reachable kill).
            const bool aa = grid_distance(you.pos(), a->pos()) <= 1;
            const bool ba = grid_distance(you.pos(), b->pos()) <= 1;
            if (aa != ba)
                return aa;                 // an adjacent target we can kill now
            if (a->hit_points != b->hit_points)
                return a->hit_points < b->hit_points; // weakest (soonest kill) first
            return grid_distance(you.pos(), a->pos())
                 < grid_distance(you.pos(), b->pos()); // then nearer
        });

    // HOLD COVER vs a group: if we're standing in a chokepoint (<=3 open neighbours --
    // a corridor/doorway/corner) and >=2 hostiles are present, do NOT step out to chase
    // a non-adjacent foe (that walks us into the open to be enveloped + lets the pack
    // assemble around us -- the mass-fight deaths). Attack anything adjacent; if a foe
    // is closing (within 3) but none adjacent yet, WAIT and let them come SINGLE-FILE.
    // Only when genuinely closing, so we never wait out far/kiting foes.
    const bool in_cover = _open_neighbors(you.pos()) <= 3;
    bool any_ranged = false;
    for (const monster *h : hostiles)
        if (_ranged_focus(h)) { any_ranged = true; break; }  // B3: only real ranged damage
    const bool wait_off = getenv("AP_NO_WAIT_APPROACH");
    bool held_for_approach = false;

    for (monster *m : hostiles)
    {
        // Don't CHASE a kiting foe (see _is_kiter): chasing exposes us while it out-paces
        // us (blink frog teleports off; swamp dragon's poison gas / spriggan druid's angry
        // forest). Skip it unless already adjacent (it cornered us); explore/rune-rush then
        // routes PAST it. Kiters appear in the Lair/Swamp only -> the Dungeon stays
        // byte-identical (no RNG fork).
        if (_is_kiter(m) && grid_distance(you.pos(), m->pos()) > 1)
            continue;
        // INNER FLAME: an ignited monster (a Lair:2 will-o-the-wisp casts it) EXPLODES
        // for fire when it dies, so killing it point-blank blows US up (no rF). Skip
        // meleeing it -- BUT ONLY if there's another hostile to hit meanwhile (the
        // flame lapses harmlessly if it doesn't die). Against a LONE ignited monster
        // skipping just death-kites us (it follows at our speed, no escape, and bleeds
        // us out -- a lone ignited komodo did exactly this), so there we fight it:
        // killing it fast from higher HP and eating one blast beats a slow kite death.
        if (m->has_ench(ENCH_INNER_FLAME) && hostiles.size() > 1)
            continue;
        const int md = grid_distance(you.pos(), m->pos());
        // STANDOFF: we've made no progress for many turns -> the non-adjacent foes are
        // unreachable (we can't path to them, they can't reach us). Don't chase the
        // pathfinder's misleading closest-approach step (it ping-pongs us against a wall
        // -- seed 6 D:4 zombie) or hold cover forever (seed 2 D:8 troll). Skip them so
        // explore/clear/descend finish the level; still attack anything ADJACENT.
        if (s_standoff && md > 1)
            continue;
        // WAIT-FOR-APPROACH (issues 5/6): hold and let a pure-MELEE foe close the last step
        // instead of ramming. Damage-minimising, not a literal first-blow guarantee: holding
        // makes the foe spend an action on the step it must take anyway, so we eat strictly
        // fewer hits than ramming (which concedes that step PLUS a free closer position) --
        // at speed 10 the foe lands 0 hits closing, at speed>10 it may double-act for ~1 hit,
        // but ramming still costs that hit plus position. Hold instead of ramming when:
        //  - no ranged/caster is anywhere in view (else closing cuts total shots taken);
        //  - this foe is melee, does NOT out-reach us, and is genuinely closing (md<=3);
        //  - the foe will ACTUALLY approach: not asleep/fleeing/incapacitated (else it never
        //    arrives -> close to strike, securing the free first hit / stab; mirrors the
        //    0-incoming-DPR cases) and a path between us exists (never idle on a walled-off
        //    foe -- that is the s_standoff case, handled above);
        //  - we hold a defensible spot: in cover, OR it is the lone hostile (waiting for
        //    a PACK in the open invites a surround, but position/reach_choke back us into
        //    cover first; a single attacker is always safe to wait for).
        const bool wont_approach = m->asleep() || mons_is_fleeing(*m) || m->cannot_act();
        if (!wait_off && !any_ranged && md > 1 && md <= 3 && !_ranged_focus(m)
            && !wont_approach
            && m->reach_range() <= you.reach_range()
            && (in_cover || hostiles.size() <= 1)
            && _step_toward(m->pos()) != CMD_NO_CMD)
        {
            held_for_approach = true;   // reachable melee foe closing -> hold, hit first
            continue;
        }
        const command_type c = _combat_step(m);
        if (c != CMD_NO_CMD)
        {
            // FEATURE-12: surface the layered-priority reason this target won on, and the
            // cleave-hold stance (positioning policies stood down: a weak pack we cleave).
            const char *prio =
                  _is_los_danger(m->type)                       ? "los-danger;"
                : find_player_stab_type(*m) != STAB_NO_STAB     ? "stab;"
                : _is_orc_caster(m->type)                       ? "orc-caster;"
                : "";
            _ap_why(make_stringf("combat: target %s @%d [%s%s%s%s%s] of %d hostile(s)",
                    m->name(DESC_PLAIN, true).c_str(), md,
                    !_should_funnel() ? "cleave-hold (pack weak);" : "",
                    any_summoned && !m->is_summoned() ? "summoner-first;" : "",
                    prio,
                    focus && _ranged_focus(m) ? "ranged-first;" : "",
                    "kill-weakest", (int) hostiles.size()));
            return c;
        }
    }
    if (held_for_approach)
    {
        // Bounded so a foe that somehow never arrives can't deadlock the spin watchdog:
        // after 12 CONSECUTIVE holds, fall through and close the gap instead. (A genuinely
        // closing foe arrives in <=3 turns -- nd shrinks each turn, which the standoff
        // detector reads as progress, so the cap is just a backstop.)
        static int s_wait_run = 0, s_wait_last = -1;
        if (you.num_turns == s_wait_last + 1) ++s_wait_run; else s_wait_run = 1;
        s_wait_last = you.num_turns;
        if (s_wait_run <= 12)
        {
            _ap_why("combat: WAIT for melee to close -- let it come, strike first");
            return CMD_WAIT;             // CMD_WAIT (not CMD_SAFE_WAIT, which no-ops with
                                         // a monster in view -> a busy-loop the spin
                                         // watchdog (correctly) suicides on)
        }
        for (monster *m : hostiles)      // cap hit: stop idling, close the distance
        {
            if (grid_distance(you.pos(), m->pos()) <= 1)
                continue;
            const command_type c = _combat_step(m);
            if (c != CMD_NO_CMD)
                return c;
        }
    }
    return CMD_NO_CMD;
}

// FEATURE-13 (qw finding 9, plans-rest.lua reason_to_rest l.55-92): pure-downside, self-
// DECAYING debuffs that are strictly better waited out while SAFE (no hostile in LOS) than
// carried into the next fight -- same logic as the FEATURE-4 confused rest. DUR_SLOW /
// DUR_EXHAUSTED are handled by the post-berserk recovery in _policy_rest. We use the
// DURATION flags (temporary corrosion = DUR_CORROSION, NOT corrosion_amount()), so ambient
// slime/Dis corrosion -- which resting cannot clear -- never triggers a wait-spin. Returns
// the display name of the first active clearable debuff, or nullptr. Knob AP_REST_STATUS.
static const char *_clearable_debuff_name()
{
    if (!_handoff_on("AP_REST_STATUS"))   // default-ON parser (same as confused-rest)
        return nullptr;
    if (you.duration[DUR_SENTINEL_MARK]) return "marked";
    if (you.duration[DUR_CORROSION])     return "corrosion";
    if (you.duration[DUR_VITRIFIED])     return "fragile";
    if (you.duration[DUR_LOWERED_WL])    return "weak-willed";
    if (you.duration[DUR_WEAK])          return "weakened";
    if (you.duration[DUR_FROZEN])        return "frozen";
    if (you.duration[DUR_BARBS])         return "barbed";
    if (you.duration[DUR_ATTRACTIVE])    return "attractive";
    if (you.duration[DUR_SILENCE])       return "silenced";
    return nullptr;
}

// Recover HP between fights and before descending. Only rests when no hostile
// is in view (the engine would refuse/interrupt otherwise), so this runs after
// the combat policy has already declined.
static command_type _policy_rest()
{
    if (_nearest_hostile())
        return CMD_NO_CMD;
    // R2 MEMORY: don't settle into a (long, vulnerable) rest while a dangerous foe was
    // seen NEARBY moments ago -- it is probably one corner away, not gone. Falling
    // through keeps us moving (explore/descend re-meet it -> the combat policies own
    // it) instead of napping next to a lurking Sigmund. Tighter window than the danger
    // triggers (20t / 12 tiles): resting is the deliberate let-the-guard-down act.
    if (const mon_mem *e = _mem_recent_danger(min(20, _mem_window()), 12))
    {
        _ap_why(make_stringf("rest: deferred (%s seen %dt ago)",
                             e->name.c_str(), you.num_turns - e->last_seen_turn));
        return CMD_NO_CMD;
    }
    // CMD_REST only elapses a turn if the engine ACTUALLY rests. Two ways it no-ops
    // (and busy-loops -> now suicides): (1) a regeneration-inhibiting monster in LOS,
    // incl. invisible/sensed ones _nearest_hostile() misses; can_rest_here() catches
    // that. (2) a lingering damaging CLOUD in LOS (a bombardier beetle's gas) aborts
    // rest with ZERO turns even when can_rest_here()/i_feel_safe() are true and the
    // cloud isn't on our tile -- undetectable up front, so we OBSERVE it: if our last
    // CMD_REST did not advance the game turn, don't re-issue it. Falling through to
    // explore/descend then MOVES us (regen happens passively each step, and we walk
    // clear of the cloud / inhibitor), which both heals us and breaks the loop.
    static int s_last_rest_turn = -1;       // num_turns at which we last RETURNED rest
    auto rest = [&]() -> command_type
    {
        if (you.num_turns == s_last_rest_turn)
            return CMD_NO_CMD;              // it just no-op'd this turn: don't loop
        s_last_rest_turn = you.num_turns;
        return CMD_REST;
    };
    const bool restable = can_rest_here(false);
    // After a BERSERK, recover FULLY before doing anything else (EVERYWHERE): rest off
    // the exhaustion/slow and back to full HP so we never walk into the next fight
    // slowed or low. CMD_REST heals to full and the ~15-20 turn exhaustion/slow expires
    // during it; at full HP but still slowed, wait it out so we don't engage slowed.
    if (you.duration[DUR_EXHAUSTED] || you.duration[DUR_SLOW])
    {
        if (you.hp < you.hp_max && restable)
            return rest();
        return CMD_WAIT;             // wait out exhaustion/slow (always elapses a turn)
    }
    // FEATURE-13: wait off a pure-downside, self-decaying debuff before exploring/descending
    // (no hostile in view is guaranteed above; the observe-no-op guard covers a damaging
    // cloud). Long-rest when hurt (heals AND ticks the debuff); else WAIT it out in place
    // (always elapses a turn, so the duration decreases and this never spins). Mirrors the
    // FEATURE-4 confused-rest. Decision why: "rest: clearing <status>".
    if (const char *st = _clearable_debuff_name())
    {
        _ap_why(make_stringf("rest: clearing %s", st));
        if (you.hp < you.hp_max && restable)
            return rest();
        return CMD_WAIT;
    }
    // REST TO FULL after every fight before doing anything else (user rule: "rest to
    // 100% HP after each fight; never explore unhealthy or un-recovered from berserk
    // exhaustion -- that's the basics of playing the game"). Resting only fires with
    // NOTHING hostile in view, so this never top-offs mid-fight; the turn cost is
    // bounded by the 3000-turn test cap. Default 100% (rest to full); tunable via
    // AP_REST_PCT for A/B. Because _policy_rest sits ABOVE explore/descend, the bot
    // cannot explore or dive while below the threshold.
    static const int rest_pct = []{
        const char *e = getenv("AP_REST_PCT"); int v = e ? atoi(e) : 100;
        return (v > 0 && v <= 100) ? v : 100;
    }();
    if (you.hp * 100 < you.hp_max * rest_pct)
        return restable ? rest() : CMD_NO_CMD;
    return CMD_NO_CMD;
}

// Equip armour upgrades from the pack when safe: fill empty light aux slots.
// Minotaurs can't wear helmets (can_equip_item handles that).
// Equipment value helpers. We compare only *known* enchantments (base type is
// always visible; the +N is read only once identified) so the autopilot never
// decides on information a human player couldn't see.
// Body AC in plain points (×1) -- still handy for shop AC-gain math.
static int _body_ac(const item_def &it)
{
    return you.base_ac_from(it, 1) + (it.is_identified() ? it.plus : 0);
}
// Weapon value: base damage + 2*enchant + a brand bonus (KNOWN brands only). A
// branded/heavy/fast axe is a big upgrade the old damage-only score missed. NOT used
// by the RNG-pure combat model (gear/shop only), so brand weighting is safe.
static int _weapon_value(const item_def &it)
{
    int v = property(it, PWPN_DAMAGE);
    if (it.is_identified())
    {
        v += 2 * it.plus;
        switch (get_weapon_brand(it))
        {
        case SPWPN_HEAVY:         v += 8; break;
        case SPWPN_SPEED:         v += 7; break;
        case SPWPN_ELECTROCUTION: v += 6; break;
        case SPWPN_FLAMING:
        case SPWPN_FREEZING:      v += 5; break;
        case SPWPN_VENOM:
        case SPWPN_DRAINING:
        case SPWPN_PROTECTION:
        case SPWPN_PAIN:          v += 3; break;
        case SPWPN_DISTORTION:    v -= 5; break; // unwield can banish us -- avoid
        default:                  break;
        }
    }
    return v;
}

// B4: marginal worth of the ONE resist pip a resist ring would add, given the level `cur`
// ALREADY supplied by other worn gear. DCSS resists have steep diminishing returns -- the
// first pip removes the "no resist" penalty, extra pips only trim already-reduced damage,
// and rF/rC cap at 3 -- so a duplicate is worth far less than the first. cur<=0 (none, or a
// negative vulnerability to cancel) -> the valuable first pip; thereafter a small residual.
static int _resist_pip_value(int cur, int first, int second, int third)
{
    if (cur <= 0) return first;
    if (cur == 1) return second;
    if (cur == 2) return third;
    return 0;                       // saturated / capped
}

// B4: willpower-granting rings ALREADY worn (excluding `self`, the instance being scored).
// Counts gear sources directly -- player_willpower() folds in innate XL/species WL, which is
// irrelevant to whether THIS ring duplicates existing GEAR.
static int _worn_willpower_rings(const item_def *self)
{
    int n = 0;
    for (const item_def *j : you.equipment.get_slot_items(SLOT_RING))
        if (j && j != self && j->is_identified()
            && j->base_type == OBJ_JEWELLERY && j->sub_type == RING_WILLPOWER)
            ++n;
    return n;
}

// Value of a ring/amulet for a melee Minotaur fighter. KNOWN sub_types only (an
// unidentified ring scores 0 so we never wear a mystery ring -- could be +Teleport).
// Plus-bearing rings (slaying/protection/EV/Str/Dex) add their enchant; flat rings/
// amulets a fixed worth; caster/harmful ones score 0 (never worn). This is the
// documented zero-AC-cost home for rPois (a RING, unlike the rPois body-armour trap).
// B4: resist rings are DISCOUNTED for pips already provided by worn gear (incl. another
// worn copy) -- the first pip is worth full value, duplicates only a small residual -- so
// a second ring of protection-from-cold no longer reads "would wear" at full 15 while one
// is worn. `cur` is the resist level from OTHER sources: read the engine getter and back
// out this ring's own +1 when it is the worn instance being re-scored.
static int _jewellery_score(const item_def &it)
{
    if (it.base_type != OBJ_JEWELLERY || !it.is_identified())
        return 0;
    const bool plus = jewellery_has_pluses(it);
    const int p = plus ? it.plus : 0;
    const bool worn = item_is_equipped(it);
    const int own = worn ? 1 : 0;   // this ring's own pip is already in the getters when worn
    switch (it.sub_type)
    {
    case RING_SLAYING:              return 30 + 6 * p; // +dam & +acc on every swing
    case RING_PROTECTION:           return 20 + 4 * p;
    case RING_EVASION:              return 18 + 4 * p;
    case RING_STRENGTH:             return 12 + 3 * p;
    case RING_DEXTERITY:            return 8  + 2 * p;
    case RING_POISON_RESISTANCE:    // negates the rune-branch poison threat
        return _resist_pip_value(player_res_poison()      - own, 25, 4, 2);
    case RING_PROTECTION_FROM_FIRE:
        return _resist_pip_value(player_res_fire()        - own, 15, 5, 2);
    case RING_PROTECTION_FROM_COLD:
        return _resist_pip_value(player_res_cold()        - own, 15, 5, 2);
    case RING_RESIST_CORROSION:
        return _resist_pip_value(player_res_corrosion()   - own, 12, 2, 0);
    case RING_WILLPOWER:            return _worn_willpower_rings(worn ? &it : nullptr) >= 1
                                           ? 4 : 10;
    case RING_SEE_INVISIBLE:        return 8;
    case AMU_REFLECTION:            return 18; // reflects bolts/spells back
    case AMU_REGENERATION:          return 16;
    default:                        return 0;  // teleport/attention/caster/harmful
    }
}

// HYBRID jewel value (the single comparator used for ranking, the would-wear winner pick, and
// the actionability / weakest-worn-jewel checks -- so all of them agree). A combat ring
// (protection/evasion/strength/dex/slaying) is worth its REAL marginal projection: _proj_score
// over the dieR (AC/EV, incl. strength's armour-EV-penalty effect) + killR (str/dex/slaying ->
// DPR) it buys on top of the current state -- same units as the armour/weapon/skill domains. A
// resist/utility ring (rPois/rF/willpower/reflection/regen/...) has no dieR/killR handle, so it
// keeps the _jewellery_score heuristic. The two scales (~5-40) are broadly comparable.
static double _jewel_value(const item_def &it)
{
    int ds, dd, da, de, dl;
    if (!_jewel_combat_deltas(it, ds, dd, da, de, dl))
        return _jewellery_score(it);
    const spawn_pop &P = _spawn_population();
    return _proj_score(_read_stats(P), _stats_with_jewel(P, ds, dd, da, de, dl), 0);
}

// Marginal value of a CURRENTLY-WORN combat jewel = the score we'd LOSE by removing it
// (current vs current-minus-ring -> apply NEGATED deltas). The plain _jewel_value adds a
// jewel's deltas on TOP of the current state; for a worn jewel that DOUBLE-COUNTS the
// stats it already contributes, so comparing a pack jewel's add-value against a worn
// jewel's (inflated) add-value was inconsistent and ping-ponged two rings forever (the
// seed-1 D:8 equip_gear spin -> stuck-suicide). Comparing add-value vs removal-value makes
// the swap test consistent: after swapping in the better ring, the shed ring's add-value no
// longer beats the new ring's worn-value, so it is not swapped back. Heuristic (non-combat)
// jewels keep the fixed _jewellery_score (no double-count there).
static double _jewel_worn_value(const item_def &it)
{
    int ds, dd, da, de, dl;
    if (!_jewel_combat_deltas(it, ds, dd, da, de, dl))
        return _jewellery_score(it);
    const spawn_pop &P = _spawn_population();
    return _proj_score(_stats_with_jewel(P, -ds, -dd, -da, -de, -dl), _read_stats(P), 0);
}

// True if `x` is the same equippable piece as the known `w` (identity, not instance).
static bool _same_piece(const item_def &x, const item_def &w)
{
    return x.defined() && x.base_type == w.base_type && x.sub_type == w.sub_type
        && x.plus == w.plus && x.brand == w.brand;
}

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

    // Operate on the item's level. A level_excursion constructed-but-go_to-never-called
    // is a no-op for the current level; for a remote level it loads it in-memory and the
    // destructor saves it (item removed) + returns us home. No player move, no turn cost.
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
        item_def gift = env.item[link];
        gift.pos  = you.pos();
        gift.link = NON_ITEM;
        gift.flags |= (ISFLAG_NOTED_ID | ISFLAG_NOTED_GET | ISFLAG_SEEN);
        identify_item(gift);
        if (!move_item_to_inv(gift, true))
            return -1;                              // pack full -> abort, world unchanged
        destroy_item(link, false);                  // unlink from grid + clear; no unrand side-effect
        StashTrack.update_stash(where.pos);         // tracker no longer lists it here
        _runlog("EQUIP", "materialize %s from %s",
                gift.name(DESC_PLAIN, false, true).c_str(), where.id.describe().c_str());
    } // excursion dtor (if cross) saves the remote level minus the item + returns us home

    for (int i = 0; i < ENDOFPACK; ++i)
        if (!item_is_equipped(you.inv[i]) && _same_piece(you.inv[i], known))
            return i;
    return -1;
}

// Drop ONE unequipped spare of a base type (drop_item sets ISFLAG_DROPPED so autopickup +
// greedy explore skip it). We re-materialise on demand, so the pack holds equipped gear only.
static bool _ap_drop_one_spare(object_class_type base)
{
    for (int i = 0; i < ENDOFPACK; ++i)
    {
        item_def &x = you.inv[i];
        if (x.defined() && x.base_type == base && !item_is_equipped(x))
            return drop_item(i, x.quantity);
    }
    return false;
}

// A free opening exists in the winner's jewellery slot-type.
static bool _jewel_slot_free(equipment_slot slot)
{
    if (slot == SLOT_AMULET)
        return you.equipment.get_first_slot_item(SLOT_AMULET) == nullptr;
    return (you.equipment.num_slots[SLOT_RING]
            - (int) you.equipment.get_slot_items(SLOT_RING).size()) > 0;
}
// Weakest-scoring currently-worn piece of a jewellery slot-type (for a full-slot swap).
static item_def *_weakest_worn_jewel(equipment_slot slot)
{
    item_def *worst = nullptr; double worst_v = 1e18;
    for (item_def *j : you.equipment.get_slot_items(slot))
        if (j) { const double v = _jewel_worn_value(*j); if (v < worst_v) { worst_v = v; worst = j; } }
    return worst;
}

// TRUE gain of equipping a non-worn jewel into `slot`: the score of the loadout we would END UP
// with, vs the current one. For a free socket that is just the ring's add value; for a FULL slot
// it is adding the ring AND removing the weakest worn one it displaces, scored as ONE net change.
//
// Why net (not add-value): a combat ring's marginal "add" value (proj_score of adding it on top of
// the current rings) is systematically HIGHER than its "worn" value (proj_score of removing it),
// because AC and EV complement each other in survival (dieR = hp/incoming is convex) -- so a ring is
// worth more on a higher-defence baseline. Picking the winner by add-value ignored the displaced
// ring's loss, so two rings (e.g. +4 protection vs +5 evasion behind a kept +6 strength) each looked
// like a gain in BOTH directions and ping-ponged forever -> XP-starved watchdog suicide at D:8. The
// resulting-loadout score is antisymmetric (swapping back scores exactly the negative), so only the
// genuinely better loadout has positive gain and it sticks. This matches the armour/weapon semantics.
static double _jewel_swap_gain(const item_def &cand, equipment_slot slot)
{
    int cs,cd,ca,ce,cl;
    const bool cand_combat = _jewel_combat_deltas(cand, cs,cd,ca,ce,cl);
    if (_jewel_slot_free(slot))
        return _jewel_value(cand);                    // empty socket: pure add value
    const item_def *weak = _weakest_worn_jewel(slot);
    if (!weak)
        return _jewel_value(cand);
    int ws,wd,wa,we,wl;
    const bool weak_combat = _jewel_combat_deltas(*weak, ws,wd,wa,we,wl);
    if (cand_combat && weak_combat)
    {
        const spawn_pop &P = _spawn_population();
        return _proj_score(_read_stats(P),           // current -> (current - weak + cand)
                           _stats_with_jewel(P, cs-ws, cd-wd, ca-wa, ce-we, cl-wl), 0);
    }
    // Mixed kinds (one is a resist/utility ring on the fixed heuristic scale): fall back to the
    // add-vs-remove comparison -- both terms are baseline-independent enough not to ping-pong.
    return _jewel_value(cand) - _jewel_worn_value(*weak);
}

// A jewel winner is ACTIONABLE only if equipping it is a real improvement: a free socket (pure add
// value > 0) or a swap whose resulting loadout out-scores the current one. Same comparator as the
// winner pick + the act gate, so all three agree (no materialize/drop spin, no A<->B ping-pong).
static bool _jewel_actionable(equipment_slot slot, const item_def &it)
{
    return _jewel_swap_gain(it, slot) > 0.0;
}

// UNIFIED GEAR ACT (default ON; AP_NO_ARMOR_PROJ disables). Acts on the cached per-domain
// winners (s_dom_winner[]). When safe, highest-gain gear domain first: equip/wield/wear the
// winner -- TRUE-MOVING it into the pack if not held -- making room first (a 2-hander frees
// the offhand; a full jewel slot sheds its weakest worn piece, atomically in the same
// decision so no other domain re-fills the slot first). Then drop one spare per base type so
// the pack converges to equipped gear only. Caches refresh after each action so a just-
// equipped winner is never re-acted from a stale entry.
static command_type _policy_equip_gear()
{
    // Never fiddle with gear while BERSERK: the game itself forbids wield/wear/take-off during a
    // rage (our low-level equip APIs were bypassing that), AND the DPR/to-hit projection is
    // self-inconsistent under berserk (a content-swapped weapon reads a different attack delay /
    // to-hit than the live one, so the WORN weapon scores non-zero against itself -> a war-axe<->
    // hand-axe wield wobble for the berserk's duration). Wait it out; choices are stable once calm.
    if (getenv("AP_NO_ARMOR_PROJ") || _nearest_hostile() || you.berserk())
        return CMD_NO_CMD;

    // Pick the highest-gain actionable winner. Survival gear (armour/weapon, scored in
    // archetype-rounds) takes priority over jewellery (scored by a heuristic on a different,
    // larger numeric scale), so a trinket never defers a real defensive/offensive upgrade:
    // first pass over armour+weapon, then a second pass over jewellery only.
    const bool no_jewel = getenv("AP_NO_JEWEL");
    auto pick = [&](bool jewel_pass) -> const proj_winner *
    {
        const proj_winner *b = nullptr;
        for (int di = 0; di < AP_NDOM; ++di)
        {
            const proj_winner &w = s_dom_winner[di];
            if (!s_dom_has_winner[di] || w.kind == PK_SKILL || w.gain <= 0)
                continue;
            if ((w.kind == PK_JEWEL) != jewel_pass)
                continue;
            if (jewel_pass && no_jewel)
                continue;
            // Skip a jewel we couldn't actually equip (full slot, no worn jewel it beats):
            // materializing it would only feed the drop/re-materialize spin.
            if (w.kind == PK_JEWEL && !_jewel_actionable(w.slot, w.it))
                continue;
            if (!b || w.gain > b->gain)
                b = &w;
        }
        return b;
    };
    const proj_winner *best = pick(false);             // armour/weapon first
    if (!best) best = pick(true);                       // then jewellery

    if (best)
    {
        const item_def *cur = (best->kind == PK_WEAPON)
                            ? you.weapon()
                            : you.equipment.get_first_slot_item(best->slot);
        if (!(cur && _same_piece(*cur, best->it)))     // not already wearing/wielding it
        {
            // Resolve the winner in the pack -- true-moving it in if not held -- BEFORE
            // shedding any blocker, so a stale/failed materialize can never leave us with a
            // bare slot (shield off / ring out) and nothing equipped.
            int idx = -1;
            for (int i = 0; i < ENDOFPACK; ++i)
                if (!item_is_equipped(you.inv[i]) && _same_piece(you.inv[i], best->it)
                    && can_equip_item(you.inv[i]))
                { idx = i; break; }
            const bool materialized = (idx < 0);
            if (idx < 0)
                idx = _ap_take_item(best->it, best->where);   // HACK: true-move into pack

            if (idx >= 0)
            {
                // Now that we hold the winner, make room (atomic with the equip below): a
                // two-hander frees the offhand; a full jewel slot sheds its weakest worn.
                bool room = true;
                if (best->kind == PK_WEAPON && you.hands_reqd(best->it) == HANDS_TWO
                    && you.shield())
                {
                    const string sh = you.shield()->name(DESC_PLAIN, false, true);
                    unequip_item(*you.shield(), false, false);
                    _runlog("EQUIP", "take off %s (free offhand for 2H)", sh.c_str());
                }
                else if (best->kind == PK_JEWEL && !_jewel_slot_free(best->slot))
                {
                    item_def *weak = _weakest_worn_jewel(best->slot);
                    // Same swap-gain test as the winner pick: shed the weakest worn jewel only if
                    // the RESULTING loadout actually scores higher (antisymmetric -> no A<->B churn).
                    if (weak && _jewel_swap_gain(best->it, best->slot) > 0.0)
                    {
                        const string wn = weak->name(DESC_PLAIN, false, true);
                        unequip_item(*weak, false, false);
                        _runlog("EQUIP", "take off %s (swap for better jewel)", wn.c_str());
                    }
                    else
                        room = false;                  // full slot, not worth a swap
                }
                if (room && try_equip_item(you.inv[idx]))
                {
                    _ap_why(make_stringf("equip projected-best %s (+%.2f; %s)",
                                best->kind == PK_WEAPON ? "weapon"
                                    : equip_slot_name(best->slot, true),
                                best->gain, materialized ? "true-moved" : "from pack"));
                    _runlog("EQUIP", "%s %s (proj gain +%.2f%s)",
                            best->kind == PK_WEAPON ? "wield"
                                : best->kind == PK_JEWEL ? "put on" : "wear",
                            best->it.name(DESC_PLAIN, false, true).c_str(),
                            best->gain, materialized ? "; true-moved" : "");
                    autopilot_recompute_projections(true);
                    return CMD_NEXT_CMD;
                }
            }
        }
    }

    // Pack = equipped gear only: drop one spare per base type, per turn.
    for (object_class_type b : { OBJ_ARMOUR, OBJ_WEAPONS, OBJ_JEWELLERY })
        if (_ap_drop_one_spare(b))
        {
            _ap_why("drop gear spare (re-materialise on demand)");
            _runlog("EQUIP", "drop %s spare",
                    b == OBJ_ARMOUR ? "armour" : b == OBJ_WEAPONS ? "weapon" : "jewellery");
            autopilot_recompute_projections(true);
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
        case SCR_IDENTIFY:      return 25;  // ID capacity for the read-id routine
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
    // Beneficial ring/amulet -- shop stock is identified, so _jewellery_score works.
    if (it.base_type == OBJ_JEWELLERY && can_equip_item(it))
    {
        const int v = _jewellery_score(it);
        return v > 0 ? 15 + v : 0;
    }
    return 0;
}

// Buy useful gear and -- crucially -- escape/heal consumables from a shop on the
// current level. We stand *adjacent* to the entrance and purchase via the API;
// How much an in-shop item is worth as an ESCAPE for the Lair surround. A BOUGHT
// scroll is already IDENTIFIED, so it sidesteps seed 30's read-ID/immolation trap.
// Fear is best (the whole herd flees, instantly); teleport/blink also break a surround.
static int _escape_value(const item_def &it)
{
    if (it.base_type != OBJ_SCROLLS)
        return 0;
    switch (it.sub_type)
    {
    case SCR_FEAR:          return 100;
    case SCR_TELEPORTATION: return 90;
    case SCR_BLINKING:      return 70;
    default:                return 0;
    }
}

// On the current level, find a known shop selling an AFFORDABLE escape scroll.
static bool _find_escape_shop(coord_def &shop_pos, int &item_idx)
{
    for (rectangle_iterator ri(1); ri; ++ri)
    {
        if (!env.map_knowledge(*ri).known()
            || env.map_knowledge(*ri).feat() != DNGN_ENTER_SHOP)
        {
            continue;
        }
        shop_struct *shop = shop_at(*ri);
        if (!shop)
            continue;
        for (int i = 0; i < (int) shop->stock.size(); ++i)
        {
            if (_escape_value(shop->stock[i]) > 0
                && item_price(shop->stock[i], *shop) <= you.gold)
            {
                shop_pos = *ri;
                item_idx = i;
                return true;
            }
        }
    }
    return false;
}

// Remembered escape-selling shop (across levels). s_esc_pos = a walkable tile
// ADJACENT to the shop (interlevel travel needs a valid in-bounds position; a
// level-only target silently fails, and travelling ONTO the shop opens its menu).
static level_id s_esc_lev;
static coord_def s_esc_pos;
static int s_esc_price = 99999;

// SAFE READ-TO-IDENTIFY (FEATURE-5, qw-style EAGER identification): with NO hostile in view
// and on a safe tile, work to identify the consumable kit PROMPTLY -- not at rare idle moments.
// In 0.34 pickup does NOT id scrolls/potions; only reading a scroll (or spending a scroll of
// identify) reveals them. This policy sits just above explore, so the very FIRST safe decision
// after a pickup IDs the new item before exploration resumes. Two steps, in qw's priority order:
//
//   STEP 1 -- SPEND A SCROLL OF IDENTIFY on the best unknown (qw plan_use_identify_scrolls +
//     c_choose_identify): if we hold an IDENTIFIED scroll of identify AND a "worth it" unknown
//     (an unid potion, or an unid scroll we can't safely blind-read), consume one scroll of
//     identify on it -- POTIONS FIRST (FEATURE-3 forbids blind-quaffing, so identify is the
//     ONLY route to a usable known potion), then dangerous-to-blind-read scrolls. Driven by the
//     DIRECT player API (identify_item + dec_inv_item_quantity), NOT read(): a known identify
//     scroll's read() opens the interactive "Identify which item?" menu (no c_choose_identify
//     Lua hook in this C++ build), which stalls headless/hand-driven play -- the same menu-stall
//     reason _unid_scroll_blind_safe blacklists it. Loops naturally across decisions until no
//     identify scrolls remain or nothing worth identifying is left.
//
//   STEP 2 -- BLIND-READ the smallest blind-SAFE unid scroll (qw plan_read_unided_scrolls): a
//     blind read is harmless HERE precisely because nothing is in LOS (no immolation-into-a-
//     fight, no fog/silence mid-combat), so it needs no Dungeon exclusion. _find_smallest_unid_
//     scroll skips the menu/targeter/cloud scrolls (enchant/brand/identify/amnesia/blinking/
//     poison) whose blind read would stall or self-gas. This is a deliberate single ID-read, not
//     an escape use -- FEATURE-3's no-autonomous-escape rule is about USING teleport/fear/fog to
//     flee a fight; revealing teleport via a safe ID read (and we don't flee, nothing's here) is
//     the accepted identification semantics, so this runs under default config.
//
// We deliberately do NOT quaff-ID unknown potions (the old full-HP gamble is GONE): FEATURE-3
// forbids autonomous blind-quaffing outright -- a scroll of identify (STEP 1) is now the sole
// way the copilot turns an unknown potion into a known one. Off-switch AP_NO_READ_ID.
static command_type _policy_read_id()
{
    if (getenv("AP_NO_READ_ID"))
        return CMD_NO_CMD;
    if (_nearest_hostile())
        return CMD_NO_CMD;                       // only when fully safe (nothing in LOS)
    if (you.confused() || you.berserk() || you.is_silenced())
        return CMD_NO_CMD;                       // cannot read now
    if (cloud_at(you.pos()))
        return CMD_NO_CMD;                       // don't read standing in a cloud
    // STEP 1: spend a scroll of identify on the best unknown (potions first).
    if (item_def *id = _find_scroll(SCR_IDENTIFY))
        if (item_def *tgt = _find_identify_target())
        {
            _ap_why(make_stringf("read-id: scroll of identify -> %s (safe)",
                                 tgt->name(DESC_PLAIN).c_str()));
            identify_item(*tgt);
            dec_inv_item_quantity(id->link, 1);
            you.turn_is_over = true;
            return CMD_NEXT_CMD;
        }
    // STEP 2: blind-read the smallest blind-safe unidentified scroll.
    if (item_def *sc = _find_smallest_unid_scroll())
    {
        _ap_why("read-id: blind-read unknown scroll (safe, no hostile in LOS)");
        if (read(sc))
            return CMD_NEXT_CMD;
    }
    return CMD_NO_CMD;
}

// Return to a known shop to BUY an identified escape (fear/teleport/blink) before
// diving into the Lair -- the deployable answer to the Lair surround that seed 30's
// own (unidentified, immolation-diluted) scrolls can't provide. seed 30's D:2 shop
// sells fear@28 + teleport@28 but it had only 24g there; it reaches 82g by D:4.
// The user's "travel back to a shop if worth it; buy consumables" rule.
static command_type _policy_buy_escape()
{
    // OFF by default (env-gated): the interlevel return-to-shop + buy chain still
    // loops (autopilot_buy doesn't complete on arrival -> oscillates -> bezotted at
    // D:2/D:3). Preserved for debugging the breakthrough path (buyable IDENTIFIED
    // fear/teleport at seed 30's D:2 shop @28g). TODO: fix autopilot_buy completion,
    // then wire fear-usage in the Lair surround.
    if (!getenv("AP_BUY_ESCAPE"))
        return CMD_NO_CMD;
    if (_nearest_hostile())
        return CMD_NO_CMD;
    // Remember the cheapest escape shop seen anywhere, even if we can't yet afford
    // it, so we can come back when we have the gold. Re-scan each call (cheap feat
    // check) -- a once-per-level gate missed the shop, which becomes KNOWN only
    // after we've explored over to it (not at level arrival).
    for (rectangle_iterator ri(1); ri; ++ri)
    {
        if (!env.map_knowledge(*ri).known()
            || env.map_knowledge(*ri).feat() != DNGN_ENTER_SHOP)
        {
            continue;
        }
        shop_struct *shop = shop_at(*ri);
        if (!shop)
            continue;
        for (const item_def &it : shop->stock)
        {
            const int pr = item_price(it, *shop);
            if (_escape_value(it) > 0 && pr < s_esc_price)
            {
                // Record a walkable tile adjacent to the shop as the travel target.
                coord_def adj;
                for (adjacent_iterator ai(*ri); ai; ++ai)
                {
                    if (in_bounds(*ai) && !cell_is_solid(*ai)
                        && you.can_pass_through_feat(env.grid(*ai)))
                    {
                        adj = *ai;
                        break;
                    }
                }
                if (adj.origin())
                    continue;              // no reachable adjacent tile; skip
                s_esc_lev = level_id::current();
                s_esc_pos = adj;
                s_esc_price = pr;
            }
        }
    }
    if (_find_scroll(SCR_TELEPORTATION) || _find_scroll(SCR_FEAR)
        || _find_scroll(SCR_BLINKING))
    {
        return CMD_NO_CMD;                 // already own an escape
    }
    if (!s_esc_lev.is_valid() || you.gold < s_esc_price)
        return CMD_NO_CMD;                 // none known / can't afford yet
    if (level_id::current() == s_esc_lev)
    {
        coord_def sp; int idx;
        if (!_find_escape_shop(sp, idx))
            return CMD_NO_CMD;
        if (grid_distance(you.pos(), sp) > 1)
        {
            coord_def goal; int bd = INT_MAX;
            for (adjacent_iterator ai(sp); ai; ++ai)
            {
                if (!in_bounds(*ai) || cell_is_solid(*ai)
                    || !you.can_pass_through_feat(env.grid(*ai)))
                {
                    continue;
                }
                const int d = grid_distance(you.pos(), *ai);
                if (d < bd) { bd = d; goal = *ai; }
            }
            if (!goal.origin())
                return _travel_to(goal);
            return CMD_NO_CMD;
        }
        if (autopilot_buy(*shop_at(sp), level_pos(level_id::current(), sp), idx))
            return CMD_NEXT_CMD;
        return CMD_NO_CMD;
    }
    // Escape shop is on another level -> interlevel-travel back to a tile adjacent
    // to it (a valid in-bounds position, NOT a level-only target which silently
    // fails and would loop us up/down forever -- that bezotted seed 30 at D:3).
    start_translevel_travel(level_pos(s_esc_lev, s_esc_pos));
    return you.running ? CMD_NEXT_CMD : CMD_NO_CMD;
}

// stepping onto the entrance would open the interactive (blocking) shop menu.
// "Return for shopping later" (the user's rule): the single best useful shop item
// seen ANYWHERE (across levels), as a level_pos of a walkable tile ADJACENT to the
// shop, plus its price/value. We travel back to buy it once we can afford it.
static level_pos s_shop_back;
static int       s_shop_back_price = 0;
static int       s_shop_back_value = 0;

// Travel back to a remembered shop on ANOTHER level to buy a useful item we can now
// afford. Oscillation-safe: the moment we ARRIVE on the shop's level we CLEAR the
// target and hand off to _policy_shop (which buys it here) -- so we never re-travel in
// a loop. If interlevel travel can't even start, we drop the target. Keeps a 30g
// reserve so we don't strand ourselves penniless. Runs low (only when otherwise idle).
static command_type _policy_shop_return()
{
    if (_nearest_hostile())
        return CMD_NO_CMD;
    // Refresh: record the best useful item across any shop known on THIS level.
    for (rectangle_iterator ri(1); ri; ++ri)
    {
        const coord_def p = *ri;
        if (!env.map_knowledge(p).known()
            || env.map_knowledge(p).feat() != DNGN_ENTER_SHOP)
        {
            continue;
        }
        shop_struct *shop = shop_at(p);
        if (!shop)
            continue;
        for (const item_def &it : shop->stock)
        {
            const int v = _shop_value(it);
            if (v <= s_shop_back_value)
                continue;
            coord_def adj;
            for (adjacent_iterator ai(p); ai; ++ai)
                if (in_bounds(*ai) && !cell_is_solid(*ai)
                    && you.can_pass_through_feat(env.grid(*ai)))
                {
                    adj = *ai; break;
                }
            if (adj.origin())
                continue;
            s_shop_back_value = v;
            s_shop_back_price = item_price(it, *shop);
            s_shop_back = level_pos(level_id::current(), adj);
        }
    }
    if (!s_shop_back.is_valid())
        return CMD_NO_CMD;
    if (s_shop_back.id == level_id::current())
    {
        s_shop_back.clear(); s_shop_back_value = 0; // here now: _policy_shop buys it
        return CMD_NO_CMD;
    }
    if (you.gold - 30 < s_shop_back_price)
        return CMD_NO_CMD;                          // can't afford it (keep a reserve)
    start_translevel_travel(s_shop_back);
    if (you.running)
        return CMD_NEXT_CMD;
    s_shop_back.clear(); s_shop_back_value = 0;      // can't route there: give up
    return CMD_NO_CMD;
}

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

// EXPLORE via the engine's OWN autoexplore (CMD_EXPLORE) and nothing else (USER RULE):
// it is greedy (visits + grabs item piles before finishing), routes natively, and is
// the same thing a human triggers with `o`. We FULLY explore before descending --
// descend is gated on the level being CLEARED, and we mark CLEARED only when the engine
// itself reports "Done exploring." (i.e. autoexplore has nothing left).
//
// Detecting that: a CMD_EXPLORE with no remaining target prints "Done exploring."/"Partly
// explored" and STOPS WITHOUT ELAPSING A GAME TURN (travel.cc). But it ALSO silently
// zero-turns when it merely REFUSES to start (start_explore bails when !i_feel_safe, on a
// door pause, etc.) -- so a zero-turn does NOT by itself mean "done". To tell the two apart
// reliably we ask the ENGINE'S OWN explore pathfinder the exact question autoexplore asks.
//
// _engine_explore_target: run travel_pathfind in greedy-explore mode (the mechanism behind
// `o` / "Done exploring.", travel.cc _explore_find_target_square) and return the next
// REACHABLE explore target (origin() if none), setting `status` to explore_status()
// (0 == EST_FULLY_EXPLORED; nonzero == only UNREACHABLE places/items remain). RNG-pure: a
// deterministic flood that only writes the travel_point_distance scratch grid -- it does NOT
// move the player or set a travel destination. This replaces the old map-knowledge frontier
// heuristic, which disagreed with the engine (seed 1 D:4: heuristic said "no frontier" -> false
// clear, while 3 down-stairs were genuinely reachable and autoexplore had merely quit early).
static coord_def _engine_explore_target(int &status)
{
    travel_pathfind tp;
    tp.set_floodseed(you.pos(), true);
    coord_def whereto = tp.pathfind(RMODE_EXPLORE_GREEDY);
    // Fallback pass (mirrors travel.cc): retry allowing even unreachable squares so the
    // reachability filter below is the single source of truth.
    if ((!whereto.x && !whereto.y)
        || (in_bounds(whereto) && travel_point_distance[whereto.x][whereto.y] < 0))
    {
        travel_pathfind fb;
        fb.set_floodseed(you.pos(), true);
        whereto = fb.pathfind(RMODE_EXPLORE_GREEDY, true /* fallback_explore */);
    }
    // Trust only a genuinely reachable target (travel.cc:756).
    if ((whereto.x || whereto.y) && whereto != you.pos()
        && travel_point_distance[whereto.x][whereto.y] <= 0)
    {
        whereto.reset();
    }
    status = tp.explore_status();
    return whereto;
}

// FEATURE-15 (qw stairs.lua num_required_stairs): how many GENERATED stone stairs of a
// direction a normal interior level has. Connected-branch interior levels have 3 stone UP
// and 3 stone DOWN stairs; a branch TOP (depth 1) has no stone UP (the way up is the branch
// exit/escape), a branch BOTTOM (deepest) has no stone DOWN. Portal/Abyss/Pan/Tomb/Hells do
// NOT follow the 3/3 rule -> return 0 (the strict gate then never fires there). RNG-free.
static int _required_stone_stairs(const level_id &lev, bool down)
{
    const branch_type br = lev.branch;
    if (!is_connected_branch(br) || is_hell_branch(br) || br == BRANCH_TOMB)
        return 0;
    if (down)
        return lev.depth >= brdepth[br] ? 0 : 3;   // bottom: no deeper stone stairs
    return lev.depth <= 1 ? 0 : 3;                 // top: up is the branch exit
}

// FEATURE-15 RIGOROUS "EXPLORED" (qw goals.lua explored_level / have_all_stairs): a level is
// strictly explored only when every generated stone up- AND down-stair is SEEN (in map memory)
// and TRAVEL-REACHABLE. Counts map-known stone stairs reachable via one engine flood and
// compares to the qw required count. Sets *why to the first gap found. RNG-free, read-only.
static bool _ap_strict_explored(string *why)
{
    const level_id here = level_id::current();
    const int req_up   = _required_stone_stairs(here, false);
    const int req_down = _required_stone_stairs(here, true);
    if (req_up == 0 && req_down == 0)
        return true;
    fill_travel_point_distance(you.pos());
    int up_seen = 0, up_reach = 0, dn_seen = 0, dn_reach = 0;
    for (rectangle_iterator ri(1); ri; ++ri)
    {
        const coord_def p = *ri;
        if (!env.map_knowledge(p).known())
            continue;
        const dungeon_feature_type f = env.map_knowledge(p).feat();
        const bool reach = (p == you.pos() || travel_point_distance[p.x][p.y] > 0);
        if (f == DNGN_STONE_STAIRS_UP_I || f == DNGN_STONE_STAIRS_UP_II
            || f == DNGN_STONE_STAIRS_UP_III)
        {
            ++up_seen; if (reach) ++up_reach;
        }
        else if (_is_stone_down(f))
        {
            ++dn_seen; if (reach) ++dn_reach;
        }
    }
    if (up_reach < req_up)
    {
        if (why) *why = (up_seen < req_up) ? "up-stair unseen" : "up-stair unreachable";
        return false;
    }
    if (dn_reach < req_down)
    {
        if (why) *why = (dn_seen < req_down) ? "down-stair unseen" : "down-stair unreachable";
        return false;
    }
    return true;
}

// FEATURE-15: per-level strict-gate bookkeeping. s_strict_start = the turn we first withheld
// a level's clear (budget anchor); s_strict_charted = stone stairs we have walked up to during
// the charting pass (so we never re-target one); s_clear_label = how each level was finally
// accepted ("strict" vs "budget-accepted: <gap>"), surfaced in state.json nav.
static map<level_id, int>    s_strict_start;
static set<level_pos>        s_strict_charted;
static map<level_id, string> s_clear_label;

static command_type _policy_explore()
{
    const level_id here = level_id::current();
    if (s_cleared_levels.count(here))
        return CMD_NO_CMD;                 // already fully explored -> descend/etc.
    // Autoexplore refuses to run with a hostile in view; the higher policies (combat,
    // peel, ...) own that case. Only drive it when safe -- but a kiting/standoff foe we
    // will never engage (blink frog at range) must not freeze us here: yield to descend,
    // which single-steps to a known down-stair and escapes the level (the stall-detection
    // below also nudges via the engine pathfinder).
    if (_nav_blocked_by_hostile())
        return CMD_NO_CMD;

    static level_id s_expl_level;
    static int s_expl_issue_turn = -1;
    static int s_expl_retry = 0;
    if (here != s_expl_level) { s_expl_level = here; s_expl_issue_turn = -1; s_expl_retry = 0; }

    if (s_expl_issue_turn == you.num_turns)
    {
        // The CMD_EXPLORE we issued last decision advanced NO game turn -- autoexplore
        // either FINISHED or merely REFUSED/STALLED (start_explore silently zero-turns on
        // !i_feel_safe, a door pause, etc.). Ask the engine's own explore pathfinder which
        // it is, rather than guessing from a map-knowledge frontier flood (that heuristic
        // false-cleared seed 1 D:4 -- it saw "no frontier" while 3 down-stairs were really
        // reachable and autoexplore had just quit early).
        int estatus = 0;
        const coord_def tgt = _engine_explore_target(estatus);
        if (tgt.x || tgt.y)
        {
            // A reachable explore target remains but autoexplore didn't advance -> it
            // refused/stalled. NUDGE there directly via travel (robust where autoexplore
            // balked). If travel moves us, num_turns advances and next decision re-issues
            // CMD_EXPLORE; if it can't move either, a genuine deadlock surfaces via the
            // watchdog (USER RULE: never hide a nav gap behind a reroute).
            _ap_why(make_stringf("explore: autoexplore stalled; nudge to engine target @(%d,%d)",
                                 tgt.x, tgt.y));
            _runlog("EXPLORE", "stall at %s (on %s); engine explore target @(%d,%d) est=%d; nudge",
                    here.describe().c_str(), dungeon_feature_name(env.grid(you.pos())),
                    tgt.x, tgt.y, estatus);
            const command_type c = _travel_to(tgt);
            if (c != CMD_NO_CMD)
                return c;
            return CMD_NO_CMD;
        }
        // BULLETPROOF FULL EXPLORE: if only UNREACHABLE places remain (estatus != 0) AND a
        // cloud is on the level, that frontier may be only TEMPORARILY blocked by a transient
        // cloud (a poison/fire cloud -- e.g. the seed-1 D:1 scroll-of-poison gas that left the
        // level "partially explored"). WAIT for it to dissipate and retry a bounded number of
        // times before accepting the level as cleared. Only when we are NOT standing in a cloud
        // (don't sit in poison); the root fix also stops us blind-reading cloud scrolls.
        if (estatus != 0 && !env.cloud.empty() && !cloud_at(you.pos()) && s_expl_retry < 20)
        {
            ++s_expl_retry;
            _ap_why("explore: only-unreachable remains + cloud present -- wait for it to clear, retry");
            _runlog("EXPLORE", "wait-for-cloud at %s (retry %d/20, est=%d)",
                    here.describe().c_str(), s_expl_retry, estatus);
            return CMD_WAIT;
        }
        // No reachable explore target. estatus==0 => EST_FULLY_EXPLORED (genuinely done);
        // nonzero => only UNREACHABLE places/items remain (autoexplore itself stops here).
        // Either way nothing more is reachable -> mark cleared so descend can proceed.
        //
        // FEATURE-15 RIGOROUS EXPLORED GATE (qw explored_level): before accepting cleared,
        // verify every generated stone up/down stair is SEEN and TRAVEL-REACHABLE. When a
        // stair is missing/unreachable, keep CHARTING -- travel to the nearest reachable
        // stone stair we have not yet walked up to (visiting one reveals its surroundings,
        // which can expose the connection to the missing stair). Bounded by AP_STRICT_BUDGET
        // turns/level so a stair that is unreachable BY DESIGN (behind a vault) never spins:
        // when no reachable uncharted stair remains, OR the budget is spent, accept cleared
        // anyway and LOG why. Knob AP_STRICT_EXPLORED (default ON). On the common case (full
        // autoexplore already saw + reached all 6 stone stairs) the gate passes instantly =>
        // zero overhead; the charting fires only on a genuinely-incomplete level.
        string strict_why;
        const char *seopt = getenv("AP_STRICT_EXPLORED");
        const bool strict_on = !seopt || atoi(seopt) != 0;
        bool budget_accepted = false;
        if (strict_on && !_ap_strict_explored(&strict_why))
        {
            static const int sbudget = []{
                const char *e = getenv("AP_STRICT_BUDGET"); int v = e ? atoi(e) : 300;
                return v > 0 ? v : 300; }();
            if (!s_strict_start.count(here))
                s_strict_start[here] = you.num_turns;
            const bool budget_left = (you.num_turns - s_strict_start[here]) <= sbudget;
            coord_def stgt; int best_d = INT_MAX;
            if (budget_left)
            {
                fill_travel_point_distance(you.pos());
                for (rectangle_iterator ri(1); ri; ++ri)
                {
                    const coord_def p = *ri;
                    if (!env.map_knowledge(p).known())
                        continue;
                    const dungeon_feature_type f = env.map_knowledge(p).feat();
                    if (!_is_stone_down(f)
                        && f != DNGN_STONE_STAIRS_UP_I && f != DNGN_STONE_STAIRS_UP_II
                        && f != DNGN_STONE_STAIRS_UP_III)
                    {
                        continue;
                    }
                    if (s_strict_charted.count(level_pos(here, p)))
                        continue;
                    if (grid_distance(you.pos(), p) <= 1)  // adjacent/here -> already charted
                    {
                        s_strict_charted.insert(level_pos(here, p));
                        continue;
                    }
                    if (travel_point_distance[p.x][p.y] <= 0)   // seen but unreachable -> skip
                        continue;
                    const int d = grid_distance(you.pos(), p);
                    if (d < best_d) { best_d = d; stgt = p; }
                }
            }
            if (!stgt.origin())
            {
                _ap_why(make_stringf("strict-explored: %s -- chart stair @(%d,%d) before clearing",
                                     strict_why.c_str(), stgt.x, stgt.y));
                _runlog("CLEAR", "strict-explored gate on %s: %s; chart stair @(%d,%d)",
                        here.describe().c_str(), strict_why.c_str(), stgt.x, stgt.y);
                const command_type c = _travel_to(stgt);
                if (c != CMD_NO_CMD)
                    return c;                          // charting -> elapses a turn
                s_strict_charted.insert(level_pos(here, stgt));  // can't reach -> don't retry
            }
            // No reachable uncharted stair, or budget spent -> accept, but note WHY.
            budget_accepted = true;
        }
        s_cleared_levels.insert(here);
        s_clear_label[here] = budget_accepted ? ("budget-accepted: " + strict_why)
                                              : (strict_on ? "strict" : "no-strict-gate");
        if (FILE *f = _telem_file())
            fprintf(f, "{\"k\":\"cleared\",\"turn\":%d,\"place\":%s,\"est\":%d,\"strict\":%s}\n",
                    you.num_turns, _json_str(here.describe()).c_str(), estatus,
                    _json_str(s_clear_label[here]).c_str());
        _runlog("CLEAR", "cleared %s (%s; %s, est=%d)", here.describe().c_str(),
                s_clear_label[here].c_str(),
                estatus ? "only unreachable places/items remain" : "fully explored", estatus);
        return CMD_NO_CMD;
    }
    s_expl_issue_turn = you.num_turns;
    return CMD_EXPLORE;
}

// Any stair / branch transition -- an escape anchor for the stair-radius sweep.
static bool _is_any_stair(dungeon_feature_type f)
{
    return _is_up_or_exit(f) || _is_down_stair(f)
        || feat_is_branch_entrance(f) || f == DNGN_ENTER_LAIR;
}

// STAIR-FIRST EXPLORE (issue 4): on a not-yet-cleared level, route to each reachable
// DOWNSTAIR before fully exploring the rest, so a near-stair pack is met (and peeled by
// the existing stairdance/combat, which run ABOVE this) near an escape instead of deep in
// the open. This only REORDERS which tiles are visited -- it never descends (descent
// stays owned by _policy_descend and its full-clear gate). Once every reachable downstair
// is charted it yields to normal full-explore. Off-switch AP_NO_STAIR_FIRST.
static command_type _policy_stair_first()
{
    if (getenv("AP_NO_STAIR_FIRST"))
        return CMD_NO_CMD;
    if (_nav_blocked_by_hostile())
        return CMD_NO_CMD;                  // pack near the stair -> combat/stairdance own it
    const level_id here = level_id::current();
    if (s_cleared_levels.count(here))
        return CMD_NO_CMD;                  // level done -> normal explore/descend

    // Standing on an unvisited downstair: mark it charted (its surroundings are now in
    // view / handled by the policies above), then route to the next one.
    if (_is_stone_down(env.grid(you.pos())))
        s_visited_down.insert(level_pos(here, you.pos()));

    coord_def best;
    int best_d = INT_MAX;
    for (rectangle_iterator ri(1); ri; ++ri)
    {
        const coord_def p = *ri;
        if (p == you.pos() || !env.map_knowledge(p).known()
            || !_is_stone_down(env.map_knowledge(p).feat())
            || s_visited_down.count(level_pos(here, p)))
        {
            continue;
        }
        const int d = grid_distance(you.pos(), p);
        if (d < best_d && _step_toward(p) != CMD_NO_CMD)   // reachable
        {
            best_d = d;
            best = p;
        }
    }
    if (best.origin())
        return CMD_NO_CMD;                  // all reachable downstairs charted -> full explore
    _ap_why(make_stringf("stair-first: chart downstair @(%d,%d)", best.x, best.y));
    return _travel_to(best);
}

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
static bool              s_nib_need_mark = false;// mark the parent down-stair we ascended onto once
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
                    _runlog("NIBBLE", "start %s (parent has %d down-stair entrances)",
                            here.describe().c_str(), s_nib_parent_down[here]);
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

    // Budget backstop: abandon (NEVER suicide) if the routine fails to converge.
    static const int budget = []{
        const char *e = getenv("AP_NIBBLE_BUDGET"); int v = e ? atoi(e) : 600;
        return v > 0 ? v : 600;
    }();
    if (you.num_turns - s_nib_start_turn > budget)
    {
        _ap_why("nibble: budget exhausted -> abandon (normal explore/descend resumes)");
        _runlog("NIBBLE", "abandon %s (budget %d turns exhausted, %d entrances worked)",
                s_nib_level.describe().c_str(), budget, (int) s_nib_used.size());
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
            s_nib_phase     = NIB_GOTONEXT;
            s_nib_need_mark = true;   // mark the parent down-stair we land on as worked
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
            s_nib_phase     = NIB_GOTONEXT;
            s_nib_need_mark = true;
            _ap_why("nibble: ascend (fallback up-stair) to reach the next entrance");
            return CMD_GO_UPSTAIRS;
        }
        const coord_def up = _nearest_feat(_is_up_stair);
        if (up.origin())
        {
            _ap_why("nibble: no reachable up-stair -> complete");
            _runlog("NIBBLE", "complete %s (no reachable up-stair, %d entrances worked)",
                    s_nib_level.describe().c_str(), (int) s_nib_used.size());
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
        // Mark ONLY the down-stair we ascended onto (the entrance just worked) as used --
        // once, right after the ascent. Do NOT re-mark every tick: that would mark the NEXT
        // target the instant travel reaches it, so it would never get descended.
        if (s_nib_need_mark && _is_stone_down(env.grid(you.pos())))
        {
            s_nib_used.insert(level_pos(here, you.pos()));
            s_nib_need_mark = false;
            // (no _ap_why: the descend/travel below sets the visible reason this tick)
        }

        // Standing ON an UNUSED down-stair = we reached a fresh entrance -> descend it.
        // (The candidate search below uses _step_toward, which returns CMD_NO_CMD for the
        // tile under our feet, so the stair we are standing on is never picked as `best`;
        // this branch is what actually re-descends to the next arrival point.)
        if (_is_stone_down(env.grid(you.pos()))
            && !s_nib_used.count(level_pos(here, you.pos())))
        {
            s_nib_used.insert(level_pos(here, you.pos()));
            _ap_why(make_stringf("nibble: descend to the next entrance @(%d,%d) (used %d)",
                                 you.pos().x, you.pos().y, (int) s_nib_used.size()));
            _runlog("NIBBLE", "descend entrance @(%d,%d) of %s -> work %s (used %d)",
                    you.pos().x, you.pos().y, here.describe().c_str(),
                    s_nib_level.describe().c_str(), (int) s_nib_used.size());
            return CMD_GO_DOWNSTAIRS;  // -> arrival on L; arrival detection re-anchors
        }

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
            _runlog("NIBBLE", "complete %s (%d entrances worked) -> normal explore/descend",
                    s_nib_level.describe().c_str(), (int) s_nib_used.size());
            s_nibbled.insert(s_nib_level);
            s_nib_level = level_id();
            return CMD_NO_CMD;     // normal explore/descend resumes (full-clear L, dive to L+1)
        }
        _ap_why(make_stringf("nibble: go to next entrance down-stair @(%d,%d)",
                             best.x, best.y));
        return _travel_to(best);   // arrive on it -> the descend branch above fires next tick
    }

    return CMD_NO_CMD;
}

// SHOUT-AND-WAIT ON ARRIVAL (issue 4): the instant we descend onto a fresh, clear level
// (we land on an up-stair), yell ONCE to pull any near-stair pack to us, then WAIT a
// bounded number of turns so they arrive on the just-cleared stair tile (peelable) rather
// than meeting us deep in the open. Aborts the moment anything hostile appears (-> combat/
// stairdance fight it here) or we take damage. Off-switch AP_NO_SHOUT_ARRIVAL.
static command_type _mode_arrival_shout()
{
    if (getenv("AP_NO_SHOUT_ARRIVAL") || !s_pending_arrival)
        return CMD_NO_CMD;
    if (_nearest_hostile() || s_hp_drop_last_turn > 0
        || !_is_up_stair(env.grid(you.pos())) || you.cannot_speak())
    {
        s_pending_arrival = false;          // not safe / not on the arrival tile -> stop
        return CMD_NO_CMD;
    }
    if (!s_arrival_shouted)
    {
        s_arrival_shouted = true;
        s_arrival_waits = 0;
        _ap_why("arrival: shout to pull near-stair packs to the cleared stair tile");
        yell();                             // "shout for attention" -- noise draws monsters
        you.turn_is_over = true;            // yell() itself does not end the turn
        return CMD_NEXT_CMD;
    }
    if (s_arrival_waits < 10)
    {
        ++s_arrival_waits;
        _ap_why(make_stringf("arrival: wait for the pulled pack (%d/10)", s_arrival_waits));
        return CMD_WAIT;
    }
    s_pending_arrival = false;              // nobody came -> resume normal cascade
    return CMD_NO_CMD;
}

// STAIR-RADIUS EXPLORATION (user-specified). Instead of wandering the open level
// (which got seed 30 surrounded far from any escape at Lair:1), explore it in
// PARTS anchored on its stairs: go to a stair, clear the frontier within a RADIUS
// of it (fighting/peeling near the escape), then move to the next stair, and only
// when every known stair's radius is swept fall through to normal full-explore.
// Stateful + resumable: a combat/retreat/peel interruption returns control to the
// higher policies and the sweep resumes from its saved anchor afterwards. NON-DUNGEON
// only: full stair-anchored exploration matters in the open Lair/Swamp (where the bot
// gets surrounded far from a stair), but in the Dungeon it OVER-explores -- which let
// Trog piety DECAY below 30 (sparse kills over many wander turns), disabling Berserk
// the whole run and getting seed 30 bursted at D:7 with no berserk available. The
// Dungeon's corridor exploration already keeps it near stairs. A REAL radius
// (AP_SWEEP_R, default 12) segments the level instead of the old 35 (a no-op).
static command_type _policy_stair_sweep()
{
    // OFF by default (USER RULE: explore ONLY via the engine's CMD_EXPLORE). Opt in
    // with AP_SWEEP to A/B the old stair-anchored radius exploration.
    if (!getenv("AP_SWEEP"))
        return CMD_NO_CMD;
    static const int R = []{
        const char *e = getenv("AP_SWEEP_R"); int v = e ? atoi(e) : 12;
        return v > 0 ? v : 12;
    }();
    static level_id        sweep_lvl;
    static vector<coord_def> swept;       // anchors whose radius is done
    static coord_def       anchor;        // current anchor (origin = none chosen)
    static bool            finished = false;

    if (level_id::current().branch == BRANCH_DUNGEON)
        return CMD_NO_CMD;                 // Dungeon: corridor explore, preserve piety

    const level_id here = level_id::current();
    if (here != sweep_lvl)                 // new level: restart the sweep
    {
        sweep_lvl = here;
        swept.clear();
        anchor = coord_def();
        finished = false;
    }
    if (finished)
        return CMD_NO_CMD;                 // all stair-radii swept: normal explore
    if (_nearest_hostile())
        return CMD_NO_CMD;                 // let combat/peel act; resume after

    auto is_swept = [](const coord_def &p)
    {
        for (const coord_def &q : swept) if (q == p) return true;
        return false;
    };

    // Walk through anchors (bounded loop) until we find an action or run out.
    for (int guard = 0; guard < 64; ++guard)
    {
        if (anchor.origin())               // choose the nearest unswept stair
        {
            coord_def best; int best_d = INT_MAX;
            for (rectangle_iterator ri(1); ri; ++ri)
            {
                const coord_def p = *ri;
                if (!env.map_knowledge(p).known()
                    || !_is_any_stair(env.map_knowledge(p).feat())
                    || is_swept(p))
                {
                    continue;
                }
                const int d = grid_distance(you.pos(), p);
                if (d < best_d) { best_d = d; best = p; }
            }
            if (best.origin())             // no unswept stair left
            {
                finished = true;
                return CMD_NO_CMD;
            }
            anchor = best;
        }

        // Go to the anchor first.
        if (grid_distance(you.pos(), anchor) > 1)
        {
            const command_type c = _travel_to(anchor);
            if (c != CMD_NO_CMD)
                return c;
            swept.push_back(anchor);       // unreachable: skip it
            anchor = coord_def();
            continue;
        }

        // At the anchor: explore the nearest frontier within R of it.
        const coord_def target = _explore_target();
        if (target.origin())               // engine sees nothing unexplored -> done
        {
            finished = true;
            return CMD_NO_CMD;
        }
        if (grid_distance(target, anchor) <= R)
            return _travel_to(target);     // still inside this stair's radius

        swept.push_back(anchor);           // radius cleared: next stair
        anchor = coord_def();
    }
    return CMD_NO_CMD;
}

// Lair rune sub-branches: each holds a rune at its bottom and is the most
// reachable first rune for a melee character.
static bool _is_subbranch_entry(dungeon_feature_type f)
{
    return f == DNGN_ENTER_SWAMP || f == DNGN_ENTER_SNAKE
        || f == DNGN_ENTER_SHOALS || f == DNGN_ENTER_SPIDER;
}
static branch_type _subbranch_of(dungeon_feature_type f)
{
    switch (f)
    {
    case DNGN_ENTER_SWAMP:  return BRANCH_SWAMP;
    case DNGN_ENTER_SNAKE:  return BRANCH_SNAKE;
    case DNGN_ENTER_SHOALS: return BRANCH_SHOALS;
    case DNGN_ENTER_SPIDER: return BRANCH_SPIDER;
    default:                return NUM_BRANCHES;
    }
}
// BRANCH SCORING (lower = easier = preferred): pick the EASIEST rune sub-branch to
// dive for a melee Minotaur, not just the first one seen. Poison branches (Swamp gas,
// Snake, Spider webs+poison) are heavily penalised when we LACK rPois (their damage is
// largely AC-ignoring); Shoals (water/ranged, no poison gas) is the melee-friendliest.
// RNG-free (player_res_poison(false)). Used to choose among known sub-branch entrances.
static int _subbranch_difficulty(branch_type b)
{
    const bool no_rpois = player_res_poison(false) <= 0;
    switch (b)
    {
    case BRANCH_SHOALS: return 8;                       // no poison gas: easiest melee
    case BRANCH_SNAKE:  return 9  + (no_rpois ? 6 : 0);
    case BRANCH_SWAMP:  return 10 + (no_rpois ? 6 : 0); // swamp dragon poison GAS
    case BRANCH_SPIDER: return 11 + (no_rpois ? 4 : 0); // webs + poison
    default:            return 99;
    }
}

// Rune rush (env AP_RUNE_RUSH): in a Lair sub-branch, head straight for the bottom
// (where the rune lies) instead of grinding the ENTRY level to death. seed 30
// reaches Swamp:1 at xl11 with THREE reachable down stairs (conn real_down=3) yet
// never descends -- it loops explore<->combat on Swamp:1 until a pack bursts it. We
// explore only until a down stair is SEEN, then B-line to it and descend, racing
// toward the rune. On the bottom level (no down stair) we yield so explore +
// autopickup grab the rune. Placed above explore/combat (pre-empts the grind) but
// below survival/retreat/avoid_hydra (still escape lethal spots). Sub-branch only.
static command_type _mode_rune_rush()
{
    // DEMOTED (FEATURE-6): off by default (rune-progress is no longer a goal).
    // Re-enable with AP_RUNE_RUSH=1 for legacy/unattended -autopilot sweeps.
    if (!_legacy_tactic_on("AP_RUNE_RUSH"))
        return CMD_NO_CMD;
    if (parent_branch(level_id::current().branch) != BRANCH_LAIR)
        return CMD_NO_CMD;
    if (_is_stone_down(env.grid(you.pos())))
    {
        if (you.hp * 100 >= you.hp_max * 60 || !_nearest_hostile())
            return CMD_GO_DOWNSTAIRS;   // descend when reasonably safe / topped
        return CMD_NO_CMD;              // too hurt mid-fight: let survival/combat run
    }
    const coord_def d = _nearest_feat(_is_stone_down);
    if (d.origin())
        return CMD_NO_CMD;              // no down stair seen yet -> explore finds one
    return _travel_to(d);               // race to it (single-steps when a hostile's near)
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
    // DEFER the Lair to grind the deeper Dungeon (corridors) to AP_LAIR_XL first: the
    // bot dies underpowered at Lair:2 (xl10) -- winning MiFis cleared deeper Dungeon
    // to ~xl15 before the Lair. While deferring (xl below the threshold AND deeper
    // stone stairs remain) yield so explore/descend take us deeper; _policy_descend
    // records the entrance and translevel-travels back once we're strong enough.
    static const int lair_xl = []{
        const char *e = getenv("AP_LAIR_XL"); int v = e ? atoi(e) : 10;
        return v > 0 ? v : 13;
    }();
    // Defer purely on XL so explore (which runs BELOW this policy) gets to fully map
    // the level and find the deeper Dungeon stairs first; _policy_descend then does
    // the deeper grind, and if the Dungeon truly bottoms out it routes us to the
    // recorded entrance regardless. (Seeking the Lair from here, above explore, was
    // beelining in at xl10 before the deeper stairs were even known.)
    if (you.experience_level < lair_xl)
        return CMD_NO_CMD;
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
// Nearest stone down-stair NOT on the avoid list (one we fled a nasty pack
// through). Falls back to any stone down-stair if every known one is avoided, so
// descent can still progress rather than wedge.
static coord_def _nearest_down_avoiding()
{
    const level_id cur = level_id::current();
    // Pick the nearest REACHABLE stone down-stair (a walled-off NEAREST stair must not
    // block descent when a farther reachable one exists -- seed 6 cleared D:4 but its
    // closest down-stair was unreachable, so descend kept failing and it oscillated
    // D:3<->D:4 forever). Within reachable, prefer one we have NOT fled a pack through.
    // Reachability is the dominant filter; the unreachable tallies are only a last-resort
    // fallback so the contract (return a known down if any exists) is preserved. Use ONE
    // engine flood: fill_travel_point_distance populates the travel_point_distance grid
    // relative to us, so a stair is reachable iff its cell has a positive distance (our own
    // square reads 0). This replaces an O(stairs) loop of per-stair pathfinds.
    fill_travel_point_distance(you.pos());
    auto reachable = [](const coord_def &p) {
        return p == you.pos() || travel_point_distance[p.x][p.y] > 0;
    };
    coord_def reach, reach_avoid, any, any_avoid;
    int rd = INT_MAX, rad = INT_MAX, ad = INT_MAX, aad = INT_MAX;
    for (rectangle_iterator ri(1); ri; ++ri)
    {
        if (!env.map_knowledge(*ri).known()
            || !_is_stone_down(env.map_knowledge(*ri).feat()))
        {
            continue;
        }
        const int d = grid_distance(you.pos(), *ri);
        const bool avoid = s_avoid_down.count(level_pos(cur, *ri)) > 0;
        if (avoid) { if (d < aad) { aad = d; any_avoid = *ri; } }
        else       { if (d < ad)  { ad  = d; any       = *ri; } }
        if (!reachable(*ri))
            continue;                       // known but not pathable -> skip
        if (avoid) { if (d < rad) { rad = d; reach_avoid = *ri; } }
        else       { if (d < rd)  { rd  = d; reach       = *ri; } }
    }
    if (!reach.origin())       return reach;        // nearest reachable, not avoided
    if (!reach_avoid.origin()) return reach_avoid;  // nearest reachable (avoided)
    if (!any.origin())         return any;          // none reachable: nearest known
    return any_avoid;                               // last resort
}

// --- portal vaults (Sewer/Ossuary/Bailey/...) --------------------------------
// XP + a guaranteed loot chamber. The MiFi winning morgues cleared Sewer/Ossuary/
// Gauntlet/Necropolis BEFORE diving -- exactly the levels + consumables seed 30
// lacks (it reaches D:7 at xl8 with heal=cure=tele=0 and dies to packs). seed 30
// has an Ossuary on D:4 it walked straight past. We detour into known XP portals
// when safe, clear them with the normal explore/combat/autopickup, then leave.
static bool _is_xp_portal_entry(dungeon_feature_type f)
{
    // Skip Trove (costs gold), Labyrinth/Wizlab (hazardous), Bazaar (a shop,
    // handled elsewhere): take the straight XP/loot vaults a melee MiFi can clear.
    return f == DNGN_ENTER_SEWER || f == DNGN_ENTER_OSSUARY
        || f == DNGN_ENTER_BAILEY || f == DNGN_ENTER_GAUNTLET
        || f == DNGN_ENTER_ICE_CAVE || f == DNGN_ENTER_VOLCANO
        || f == DNGN_ENTER_NECROPOLIS;
}

static bool _in_portal_branch()
{
    switch (level_id::current().branch)
    {
    case BRANCH_SEWER: case BRANCH_OSSUARY: case BRANCH_BAILEY:
    case BRANCH_GAUNTLET: case BRANCH_ICE_CAVE: case BRANCH_VOLCANO:
    case BRANCH_NECROPOLIS:
        return true;
    default:
        return false;
    }
}

// Portal entrances we've already taken, so we don't re-enter after leaving.
static set<level_pos> s_portals_done;

static command_type _policy_portal()
{
    // Morgue-endorsed XP/loot detour, now DEFAULT ON: entering seed 30's D:4 Ossuary
    // levels it xl5->7 and lifts piety 34->48, and (once berserk-vs-unique stopped it
    // dying to the Menkaure smiter the fork spawns) it carries through to LAIR:2 xl10
    // -- far past the D:7/xl8 wall it hits without the detour. Off-switch AP_NO_PORTAL.
    if (getenv("AP_NO_PORTAL"))
        return CMD_NO_CMD;
    const dungeon_feature_type hf = env.grid(you.pos());

    // Inside a portal vault: explore/combat (above this policy) clear and loot it;
    // once it runs dry (the level is marked cleared), leave via the portal exit.
    if (_in_portal_branch())
    {
        if (!s_cleared_levels.count(level_id::current()))
            return CMD_NO_CMD;                   // still clearing/looting
        auto is_exit = [](dungeon_feature_type f)
                       { return feat_is_portal_exit(f) || feat_is_branch_exit(f); };
        if (is_exit(hf))
            return CMD_GO_UPSTAIRS;
        const coord_def ex = _nearest_feat(is_exit);
        if (!ex.origin())
            return _travel_to(ex);
        return CMD_NO_CMD;
    }

    // In the Dungeon, after the level is explored: detour into a known, not-yet-
    // taken XP portal before descending deeper. Only when safe and healthy (a
    // portal is a one-way commit until cleared).
    if (level_id::current().branch != BRANCH_DUNGEON)
        return CMD_NO_CMD;
    if (_nearest_hostile() || you.hp * 100 < you.hp_max * 80)
        return CMD_NO_CMD;

    const level_id cur = level_id::current();
    if (_is_xp_portal_entry(hf) && !s_portals_done.count(level_pos(cur, you.pos())))
    {
        s_portals_done.insert(level_pos(cur, you.pos()));
        return CMD_GO_DOWNSTAIRS;                // '>' enters the portal
    }
    coord_def best; int bd = INT_MAX;
    for (rectangle_iterator ri(1); ri; ++ri)
    {
        if (!env.map_knowledge(*ri).known()
            || !_is_xp_portal_entry(env.map_knowledge(*ri).feat())
            || s_portals_done.count(level_pos(cur, *ri)))
        {
            continue;
        }
        const int d = grid_distance(you.pos(), *ri);
        if (d < bd) { bd = d; best = *ri; }
    }
    if (!best.origin())
        return _travel_to(best);
    return CMD_NO_CMD;
}

// Rest-to-full-before-descending must NEVER busy-spin. The engine refuses CMD_REST (0 game
// turns elapse) when a monster the autopilot's hostile-scan can't see is nearby -- most often
// an INVISIBLE caster (an orc wizard that "flickers and vanishes" then keeps casting). The bot
// then re-asks to rest forever on a frozen turn -> watchdog SUICIDE. So: only issue a descend
// rest if the PREVIOUS one actually elapsed a turn; if it didn't (refused), give up resting and
// take the stairs. A multi-turn rest advances num_turns, so genuine resting keeps going; a
// 0-turn refusal flips this to false and we descend instead.
static bool _descend_rest_progresses()
{
    static int last_turn = -1;
    if (you.num_turns == last_turn)   // last decision asked to rest, no turn passed -> refused
    {
        last_turn = -1;
        return false;
    }
    last_turn = you.num_turns;
    return true;
}

static command_type _policy_descend()
{
    const branch_type br = level_id::current().branch;
    const dungeon_feature_type hf = env.grid(you.pos());

    // Never DESCEND while a hostile is in view: fully CLEAR the level first. Descending
    // mid-fight abandons the level un-cleared (and dives a possibly-losing character
    // deeper) -- seed 2 walked off D:4 onto a down-stair with orc wizards still up and
    // died on D:5, never clearing D:4. Handle the monsters (combat/wait), then descend.
    // Temple is exempt (no rune/monsters; leaving it is pure navigation).
    if (br != BRANCH_TEMPLE && _nav_blocked_by_hostile())
        return CMD_NO_CMD;
    // FULLY EXPLORE before descending the Dungeon: only take a down-stair once this
    // level is marked CLEARED (explore ran the frontier dry with nothing in view).
    // Stops descending during a lull while reachable frontier remains -- seed 8 cleared
    // the level above, returned to D:4, then leaked off to D:6 without clearing D:4.
    // The watchdog still forces progress if a level is genuinely unclearable.
    if (br == BRANCH_DUNGEON && _is_stone_down(hf)
        && !s_cleared_levels.count(level_id::current()))
    {
        return CMD_NO_CMD;
    }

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

    // Standing on a plain descent we always want (deeper Dungeon, or the Lair
    // entrance from the Dungeon). Sub-branch entries are handled below, gated.
    bool take = _is_stone_down(hf);
    if (hf == DNGN_ENTER_LAIR && br == BRANCH_DUNGEON)
    {
        // Enter the Lair only if we're not deferring it for more Dungeon XP (see the
        // beeline below): take it once xl >= AP_LAIR_XL or no deeper Dungeon remains.
        static const int lair_xl2 = []{
            const char *e = getenv("AP_LAIR_XL"); int v = e ? atoi(e) : 10;
            return v > 0 ? v : 13;
        }();
        const bool deeper2 = !_nearest_feat(_is_stone_down).origin();
        if (you.experience_level >= lair_xl2 || !deeper2)
            take = true;
    }

    // Don't re-descend a stair we just fled a nasty pack through if a different
    // down-stair is known: route to that one instead (land away from the pack).
    if (take && _is_stone_down(hf)
        && s_avoid_down.count(level_pos(level_id::current(), you.pos())))
    {
        const coord_def alt = _nearest_down_avoiding();
        if (!alt.origin() && alt != you.pos())
            take = false;
    }

    // --- Lair: clear the WHOLE Lair for XP, then dive a rune sub-branch. ---
    // Diving the instant the entry was found (old behaviour) sent an XL10-11
    // character with no consumables into Lair-tier monsters (bunyips/hydras) and it
    // got worn down (seed 30 died at Swamp:1, xl11). A winning MiFi morgue first-
    // runed at XL16 after clearing the full Lair. So here we keep descending and
    // clearing the Lair, recording the sub-branch entrance (it can be on an upper
    // level), and only dive once we are strong (dive_xl) OR the Lair is exhausted.
    if (br == BRANCH_LAIR && !take)
    {
        // Record the EASIEST known sub-branch entrance on this level (branch scoring),
        // replacing a previously-recorded harder one. For a melee MiFi without rPois,
        // Shoals < Snake < Swamp < Spider; so given a choice we dive the friendliest.
        for (rectangle_iterator ri(1); ri; ++ri)
        {
            const coord_def p = *ri;
            if (!env.map_knowledge(p).known()
                || !_is_subbranch_entry(env.map_knowledge(p).feat()))
            {
                continue;
            }
            const int diff = _subbranch_difficulty(
                                  _subbranch_of(env.map_knowledge(p).feat()));
            if (diff < s_subbranch_diff)
            {
                s_subbranch_diff = diff;
                s_subbranch = level_pos(level_id::current(), p);
            }
        }
        const bool cleared_here = s_cleared_levels.count(level_id::current()) > 0;
        const coord_def down = _nearest_feat(_is_stone_down);
        const bool lair_bottom = cleared_here && down.origin(); // no deeper stairs
        const bool dive = you.experience_level >= cfg().dive_xl || lair_bottom;

        if (dive && s_subbranch.is_valid())
        {
            // Head to the CHOSEN (easiest) entrance specifically.
            if (s_subbranch.id == level_id::current())
            {
                if (you.pos() == s_subbranch.pos || _is_subbranch_entry(hf))
                {
                    if (you.hp < you.hp_max && !_nearest_hostile()
                        && _descend_rest_progresses())
                        return CMD_REST;          // top off before diving (never spin)
                    return CMD_GO_DOWNSTAIRS;
                }
                return _travel_to(s_subbranch.pos); // walk to the chosen entry
            }
            if (!_nearest_hostile())              // entry on another Lair level
            {
                start_translevel_travel(s_subbranch);
                if (you.running)
                    return CMD_NEXT_CMD;
            }
        }
        // Not diving yet: descend the next stone stairs to clear more Lair.
        if (!down.origin())
            return _travel_to(down);
        // Lair exhausted but no entry recorded (shouldn't happen): fall through.
    }

    if (take)
    {
        // Top off to full before diving into the unknown (only when safe, and never spin:
        // an invisible caster the hostile-scan misses makes CMD_REST a 0-turn no-op).
        if (you.hp < you.hp_max && !_nearest_hostile() && _descend_rest_progresses())
        {
            _ap_why("descend: rest to full before taking this downstair");
            return CMD_REST;
        }
        _ap_why(make_stringf("descend: take downstair here (%s)",
                hf == DNGN_ENTER_LAIR ? "Lair entrance" : "deeper"));
        return CMD_GO_DOWNSTAIRS;
    }

    coord_def t;
    // In the Dungeon: make for the Lair entrance -- but DEFER it to grind the deeper
    // Dungeon first (corridors, where a MiFi fights far better than the open Lair).
    // The bot was diving the Lair at xl10 and dying at Lair:2 to komodo dragons /
    // packs it's too weak for; the winning MiFi morgues cleared the deeper Dungeon to
    // ~xl15 BEFORE the Lair. So: record the entrance, keep descending the Dungeon
    // while xl < AP_LAIR_XL (13) and deeper stone stairs remain, then translevel-
    // travel back to the entrance and enter. (No deeper stairs -> enter now.)
    if (br == BRANCH_DUNGEON)
    {
        static const int lair_xl = []{
            const char *e = getenv("AP_LAIR_XL"); int v = e ? atoi(e) : 10;
            return v > 0 ? v : 13;
        }();
        const coord_def le = _nearest_feat([](dungeon_feature_type f)
                                           { return f == DNGN_ENTER_LAIR; });
        if (!le.origin())
            s_lair_pos = level_pos(level_id::current(), le);
        const bool deeper = !_nearest_feat(_is_stone_down).origin();
        const bool defer = you.experience_level < lair_xl && deeper;
        if (!defer && s_lair_pos.is_valid())
        {
            if (s_lair_pos.id == level_id::current())
                return _travel_to(s_lair_pos.pos);   // entrance on this level
            if (!_nearest_hostile())                 // entrance on a passed level
            {
                start_translevel_travel(s_lair_pos);
                if (you.running)
                    return CMD_NEXT_CMD;
            }
        }
        // Deferring (or entrance not found yet): descend the deeper Dungeon for XP.
    }
    // Otherwise keep descending (deeper Dungeon, or down a rune branch toward its
    // rune). Stone stairs only -- never hatches, which skip levels and underlevel us.
    // Prefer a down-stair we have NOT fled a nasty pack through (lands us elsewhere).
    t = _nearest_down_avoiding();
    if (!t.origin())
    {
        const command_type c = _travel_to(t);
        if (c != CMD_NO_CMD)
        {
            _ap_why(make_stringf("descend: travel to downstair @(%d,%d)", t.x, t.y));
            return c;
        }
    }

    // DIAGNOSTIC (AP_DESCEND_DIAG): we are about to give up descending. Log what
    // down-routes exist on this level and whether they are pathable, so the
    // cleared-but-can't-descend oscillation (seeds 3/6) can be root-caused.
    if (getenv("AP_DESCEND_DIAG"))
    {
        int stone_known = 0, stone_reach = 0, hatch_known = 0, hatch_reach = 0;
        for (rectangle_iterator ri(1); ri; ++ri)
        {
            if (!env.map_knowledge(*ri).known())
                continue;
            const dungeon_feature_type f = env.map_knowledge(*ri).feat();
            const bool stone = _is_stone_down(f);
            const bool hatch = (f == DNGN_ESCAPE_HATCH_DOWN);
            if (!stone && !hatch)
                continue;
            const bool reach = _step_toward(*ri) != CMD_NO_CMD;
            if (stone) { ++stone_known; stone_reach += reach; }
            if (hatch) { ++hatch_known; hatch_reach += reach; }
        }
        if (FILE *f = _telem_file())
            fprintf(f, "{\"k\":\"descdiag\",\"turn\":%d,\"place\":%s,\"cleared\":%d,"
                       "\"stone_known\":%d,\"stone_reach\":%d,"
                       "\"hatch_known\":%d,\"hatch_reach\":%d}\n",
                    you.num_turns, _json_str(level_id::current().describe()).c_str(),
                    (int) (s_cleared_levels.count(level_id::current()) > 0),
                    stone_known, stone_reach, hatch_known, hatch_reach);
    }

    return CMD_NO_CMD;
}

// ----------------------------------------------------------------------------
// Run-log — human-readable, per-turn, multi-system event log. One line per event:
//   <num_turns> [<SYSTEM>] <text>
// Systems: GAME (engine message stream), DAMAGE (measured), ENEMY (roster diff),
// DECISION (policy+why+model), EQUIP (gear actions), SKILL (training flips), plus a
// rich death dump (DEATH/INVENTORY/WORN/TABLES). Off unless CRAWL_AP_RUNLOG=<path>.
// Read-only except this file write; must not perturb the per-seed trajectory.
// ----------------------------------------------------------------------------

static FILE *_runlog_file()
{
    static FILE *f = nullptr;
    static bool tried = false;
    if (!tried)
    {
        tried = true;
        if (const char *path = getenv("CRAWL_AP_RUNLOG"))
            f = fopen(path, "a");
    }
    return f;
}

static void _runlog(const char *sys, const char *fmt, ...)
{
    FILE *f = _runlog_file();
    if (!f)
        return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(f, "%d [%s] %s\n", you.num_turns, sys, buf);
    static int since_flush = 0;
    if (++since_flush >= 16) { since_flush = 0; fflush(f); }
}

// Short lowercase name for the message channel, for GAME lines.
static const char *_msgch_name(msg_channel_type ch)
{
    switch (ch)
    {
    case MSGCH_PLAIN:        return "plain";
    case MSGCH_PROMPT:       return "prompt";
    case MSGCH_GOD:          return "god";
    case MSGCH_DURATION:     return "duration";
    case MSGCH_DANGER:       return "danger";
    case MSGCH_WARN:         return "warn";
    case MSGCH_RECOVERY:     return "recovery";
    case MSGCH_SOUND:        return "sound";
    case MSGCH_TALK:         return "talk";
    case MSGCH_TALK_VISUAL:  return "talk_vis";
    case MSGCH_INTRINSIC_GAIN: return "gain";
    case MSGCH_MONSTER_SPELL: return "mon_spell";
    case MSGCH_MONSTER_ENCHANT: return "mon_ench";
    case MSGCH_MONSTER_DAMAGE: return "mon_dmg";
    case MSGCH_MONSTER_TARGET: return "mon_target";
    case MSGCH_FLOOR_ITEMS:  return "floor";
    case MSGCH_EQUIPMENT:    return "equip";
    case MSGCH_DGL_MESSAGE:  return "dgl";
    case MSGCH_TUTORIAL:     return "tut";
    case MSGCH_ORB:          return "orb";
    case MSGCH_TIMED_PORTAL: return "portal";
    case MSGCH_HELL_EFFECT:  return "hell";
    case MSGCH_MONSTER_WARNING: return "mon_warn";
    case MSGCH_FRIEND_SPELL: return "friend_spell";
    case MSGCH_FRIEND_ENCHANT: return "friend_ench";
    case MSGCH_FRIEND_ACTION: return "friend_act";
    case MSGCH_BANISHMENT:   return "banish";
    case MSGCH_DIAGNOSTICS:  return "diag";
    default:                 return "msg";
    }
}

// A long-lived tee: the engine broadcasts every mpr() to all registered tees, so this
// captures exactly what a human sees, with the correct live num_turns, including during
// multi-turn autoexplore/travel. Installed once, never destroyed.
struct ap_runlog_tee : public msg::tee
{
    // The engine broadcasts each message via append() (with a trailing '\n'); trim it.
    void append(const string &s, msg_channel_type ch) override
    {
        string line = s;
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
            line.pop_back();
        if (!line.empty())
            _runlog("GAME", "(%s) %s", _msgch_name(ch), line.c_str());
    }
};

// Install the GAME tee exactly once, only when the run-log is enabled.
static void _runlog_install_tee()
{
    static ap_runlog_tee *t = nullptr;
    if (!t && _runlog_file())
        t = new ap_runlog_tee();   // registers itself in current_message_tees; intentionally leaked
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

// FEATURE-9: a wand whose evocation buys an escape / disengage (creates distance
// or breaks pursuit), so its charges count toward the escape-options tally.
static bool _is_escape_wand(int sub)
{
    return sub == WAND_DIGGING       // tunnel a fresh exit through rock
        || sub == WAND_WARPING;      // banish a pursuer (teleport the monster away)
}

// FEATURE-9: the escape-kit summary -- the survival consumables/wands the player has
// to respond with at a handoff, computed at handoff/Ctrl-D (never per turn). Mirrors the
// item-detection idioms the survival/read-id policies use (you.inv[] / base_type /
// sub_type / is_identified() / quantity). Only IDENTIFIED items land in the typed
// heal/escape/buff buckets; unknown potions/scrolls are counted as "unidentified"
// (an unid scroll/potion MIGHT be an escape, so it is decision-relevant). Hand-rolled
// JSON like the rest of state.json; wand names run through _json_str.
// FEATURE-9 / FEATURE-10: the escape-kit snapshot as a struct, so BOTH the kit-panel
// JSON and the FEATURE-10 advisory read the SAME counts (no second inventory scan, no
// drift). _ap_collect_kit scans you.inv[] once with the same item idioms as the
// survival/read-id policies; ONLY identified items land in the typed buckets.
struct ap_kit
{
    int heal_wounds = 0, curing = 0;                  // heal potions
    int tele = 0, blink = 0, fog = 0, fear = 0;       // escape scrolls
    int wand_escape = 0;                              // escape-wand charges
    int haste = 0, might = 0, berserk = 0;            // buff potions
    int unid_pot = 0, unid_scroll = 0;
    struct wand_row { string name; int charges; bool escape; };
    vector<wand_row> wands;
    // derived
    int  escape_options = 0, heal_options = 0;
    bool has_teleport = false, has_emergency = false;
};

static ap_kit _ap_collect_kit()
{
    ap_kit k;
    for (int i = 0; i < ENDOFPACK; ++i)
    {
        const item_def &it = you.inv[i];
        if (!it.defined())
            continue;
        if (it.base_type == OBJ_POTIONS)
        {
            if (!it.is_identified()) { k.unid_pot += it.quantity; continue; }
            switch (it.sub_type)
            {
            case POT_HEAL_WOUNDS:  k.heal_wounds += it.quantity; break;
            case POT_CURING:       k.curing      += it.quantity; break;
            case POT_HASTE:        k.haste       += it.quantity; break;
            case POT_MIGHT:        k.might       += it.quantity; break;
            case POT_BERSERK_RAGE: k.berserk     += it.quantity; break;
            default: break;
            }
        }
        else if (it.base_type == OBJ_SCROLLS)
        {
            if (!it.is_identified()) { k.unid_scroll += it.quantity; continue; }
            switch (it.sub_type)
            {
            case SCR_TELEPORTATION: k.tele  += it.quantity; break;
            case SCR_BLINKING:      k.blink += it.quantity; break;
            case SCR_FOG:           k.fog   += it.quantity; break;
            case SCR_FEAR:          k.fear  += it.quantity; break;
            default: break;
            }
        }
        else if (it.base_type == OBJ_WANDS)
        {
            ap_kit::wand_row wr;
            wr.name    = it.name(DESC_BASENAME);   // "wand of digging" (no charge suffix)
            wr.charges = it.charges;
            wr.escape  = it.is_identified() && _is_escape_wand(it.sub_type);
            if (wr.escape)
                k.wand_escape += max(0, (int) it.charges);
            k.wands.push_back(wr);
        }
    }
    k.escape_options = k.tele + k.blink + k.fog + k.fear + k.wand_escape;
    k.heal_options   = k.heal_wounds + k.curing;
    k.has_teleport   = k.tele > 0;
    k.has_emergency  = k.escape_options > 0 || k.heal_options > 0;
    return k;
}

static string _ap_kit_json(const ap_kit &k)
{
    string j = "{";
    j += make_stringf("\"heal\":{\"heal_wounds\":%d,\"curing\":%d},",
                      k.heal_wounds, k.curing);
    j += make_stringf("\"escape\":{\"teleport\":%d,\"blink\":%d,\"fog\":%d,"
                      "\"fear\":%d,\"wand\":%d},",
                      k.tele, k.blink, k.fog, k.fear, k.wand_escape);
    j += make_stringf("\"buff\":{\"haste\":%d,\"might\":%d,\"berserk\":%d},",
                      k.haste, k.might, k.berserk);
    j += "\"other_wands\":[";
    for (size_t i = 0; i < k.wands.size(); ++i)
    {
        if (i) j += ",";
        j += "{\"name\":" + _json_str(k.wands[i].name) + ",";
        j += make_stringf("\"charges\":%d,\"escape\":%s}",
                          k.wands[i].charges, k.wands[i].escape ? "true" : "false");
    }
    j += "],";
    j += make_stringf("\"unidentified\":{\"potions\":%d,\"scrolls\":%d},",
                      k.unid_pot, k.unid_scroll);
    j += make_stringf("\"summary\":{\"escape_options\":%d,\"heal_options\":%d,"
                      "\"has_teleport\":%s,\"has_emergency\":%s}",
                      k.escape_options, k.heal_options,
                      k.has_teleport ? "true" : "false",
                      k.has_emergency ? "true" : "false");
    j += "}";
    return j;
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
            || _ap_harmless(m))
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
// Investigative connectivity dump (one per level). env.grid is the REAL level
// layout (even unexplored), so a raw walkable BFS from our position shows whether
// the level's stairs are REACHABLE regardless of how much we've explored. This
// distinguishes "down-stairs unreachable (water-locked)" from "down-stairs simply
// not explored yet (we die first)". real_* = total features on the level;
// bfs_* = reachable from us over non-solid, non-deep-water, non-lava tiles.
static void _emit_connectivity(FILE *f)
{
    int real_down = 0, real_up = 0, real_branch = 0, deep_water = 0, lava = 0;
    int shops = 0, orc = 0;
    for (rectangle_iterator ri(1); ri; ++ri)
    {
        const dungeon_feature_type rf = env.grid(*ri);
        if (_is_stone_down(rf)) ++real_down;
        else if (rf == DNGN_STONE_STAIRS_UP_I || rf == DNGN_STONE_STAIRS_UP_II
                 || rf == DNGN_STONE_STAIRS_UP_III) ++real_up;
        if (_is_subbranch_entry(rf)) ++real_branch;
        if (rf == DNGN_DEEP_WATER) ++deep_water;
        if (rf == DNGN_LAVA) ++lava;
        if (rf == DNGN_ENTER_SHOP) ++shops;
        if (rf == DNGN_ENTER_ORC) ++orc;
    }
    int bfs_reach = 0, bfs_down = 0, bfs_up = 0, bfs_branch = 0;
    set<coord_def> seen;
    vector<coord_def> q{you.pos()};
    seen.insert(you.pos());
    for (size_t qi = 0; qi < q.size(); ++qi)
    {
        const coord_def c = q[qi];
        ++bfs_reach;
        const dungeon_feature_type cf = env.grid(c);
        if (_is_stone_down(cf)) ++bfs_down;
        if (cf == DNGN_STONE_STAIRS_UP_I || cf == DNGN_STONE_STAIRS_UP_II
            || cf == DNGN_STONE_STAIRS_UP_III) ++bfs_up;
        if (_is_subbranch_entry(cf)) ++bfs_branch;
        for (adjacent_iterator ai(c); ai; ++ai)
        {
            const coord_def n = *ai;
            if (!in_bounds(n) || seen.count(n))
                continue;
            const dungeon_feature_type nf = env.grid(n);
            if (cell_is_solid(n) || nf == DNGN_DEEP_WATER || nf == DNGN_LAVA)
                continue;
            seen.insert(n);
            q.push_back(n);
        }
    }
    fprintf(f, "{\"k\":\"conn\",\"turn\":%d,\"place\":%s,\"gold\":%d,\"shops\":%d,"
               "\"orc\":%d,\"real_down\":%d,"
               "\"real_up\":%d,\"real_branch\":%d,\"deep_water\":%d,\"lava\":%d,"
               "\"bfs_reach\":%d,\"bfs_down\":%d,\"bfs_up\":%d,\"bfs_branch\":%d}\n",
            you.num_turns, _json_str(level_id::current().describe()).c_str(),
            you.gold, shops, orc,
            real_down, real_up, real_branch, deep_water, lava,
            bfs_reach, bfs_down, bfs_up, bfs_branch);
    fflush(f);
}

// Investigative consumables dump (one per level): every scroll/potion carried, by
// its TRUE identity (3rd name arg ident=true), so we see what the bot actually has
// even when unidentified -- crucially whether it owns a TELEPORT scroll (the escape
// tool the Lair:2 surround needs).
static void _emit_consumables(FILE *f)
{
    string c;
    for (int i = 0; i < ENDOFPACK; ++i)
    {
        const item_def &it = you.inv[i];
        if (!it.defined())
            continue;
        if (it.base_type != OBJ_SCROLLS && it.base_type != OBJ_POTIONS)
            continue;
        if (!c.empty())
            c += " | ";
        c += make_stringf("%dx ", it.quantity) + it.name(DESC_PLAIN, false, true);
    }
    fprintf(f, "{\"k\":\"consum\",\"turn\":%d,\"place\":%s,\"items\":%s}\n",
            you.num_turns, _json_str(level_id::current().describe()).c_str(),
            _json_str(c).c_str());
    fflush(f);
}

// Investigative shop-stock dump: for each KNOWN shop on the level, log its stock
// with prices (true identities). Shows whether a teleport/heal scroll is BUYABLE --
// a bought escape is already IDENTIFIED, so it sidesteps the read-ID/immolation trap.
static void _emit_shops(FILE *f)
{
    for (rectangle_iterator ri(1); ri; ++ri)
    {
        if (!env.map_knowledge(*ri).known()
            || env.map_knowledge(*ri).feat() != DNGN_ENTER_SHOP)
        {
            continue;
        }
        shop_struct *shop = shop_at(*ri);
        if (!shop)
            continue;
        string st;
        for (const item_def &it : shop->stock)
        {
            if (!st.empty())
                st += " ; ";
            st += it.name(DESC_PLAIN, false, true)
                  + make_stringf(" (%d)", item_price(it, *shop));
        }
        fprintf(f, "{\"k\":\"shop\",\"turn\":%d,\"place\":%s,\"gold\":%d,\"stock\":%s}\n",
                you.num_turns, _json_str(level_id::current().describe()).c_str(),
                you.gold, _json_str(st).c_str());
    }
    fflush(f);
}

static void _telemetry_tick(command_type chosen, const char *policy)
{
    FILE *f = _telem_file();
    if (!f)
        return;

    // One connectivity + consumables + shop dump per level (investigation), plus a
    // periodic shop re-dump (shops become KNOWN during exploration, after arrival).
    static level_id s_conn_level;
    static int s_shop_turn = -9999;
    if (level_id::current() != s_conn_level)
    {
        s_conn_level = level_id::current();
        _emit_connectivity(f);
        _emit_consumables(f);
        _emit_shops(f);
    }
    if (you.num_turns - s_shop_turn >= 100)
    {
        s_shop_turn = you.num_turns;
        _emit_shops(f);
    }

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

    // Damage-model snapshot: only when a hostile is in view (else all zero).
    // Gated by env during bring-up so we can verify it is side-effect/RNG-free
    // (the deterministic per-seed trajectory must be identical with it on or off).
    fight_eval fe;
    static const bool model_on = getenv("CRAWL_AP_NOMODEL") == nullptr;
    if (model_on)
        if (monster *prim = _nearest_hostile())
            fe = _eval_fight(prim);

    fprintf(f,
        "{\"k\":\"t\",\"turn\":%d,\"place\":%s,\"br\":%d,\"lvl\":%d,\"xl\":%d,"
        "\"runes\":%d,\"god\":%d,\"piety\":%d,"
        "\"hp\":%d,\"mhp\":%d,\"mp\":%d,\"mmp\":%d,"
        "\"ac\":%d,\"ev\":%d,\"sh\":%d,\"str\":%d,\"int\":%d,\"dex\":%d,"
        "\"pois\":%d,\"psurv\":%d,\"st\":%s,"
        "\"nh\":%d,\"adj\":%d,\"near\":%d,\"mthr\":%d,\"sthr\":%d,\"mons\":%s,"
        "\"odpr\":%.1f,\"idpr\":%.1f,\"unav\":%.1f,\"kr\":%.1f,\"dr\":%.1f,\"pk\":%d,\"win\":%d,\"opn\":%d,"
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
        fe.our_dpr, fe.incoming, fe.unavoidable, fe.clear_rounds, fe.die_rounds,
        fe.pack, fe.winnable ? 1 : 0, _open_neighbors(you.pos()),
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

// Per-decision run-log tick: measured DAMAGE (player HP delta + per-monster HP delta keyed
// by mid), ENEMY roster diff (appeared/gone), and the DECISION line with the fight-model
// snapshot. Combat is turn-by-turn, so a decision boundary equals a turn during any fight
// (autoexplore halts on monster sighting), which is the only time damage occurs.
static void _runlog_tick(command_type chosen, const char *policy)
{
    if (!_runlog_file())
        return;

    // --- FEATURE discovery: newly-known portals / branch entrances / Temple / altars ---
    // Scans map memory (env.map_knowledge), so it fires the moment a feature is REMEMBERED,
    // independent of LOS / autoexplore message wording. Deduped by level+coord (a feature is
    // logged once per level position, even across revisits / reloads within a run).
    {
        static set<string> s_feat_seen;
        const string lv = level_id::current().describe();
        for (rectangle_iterator ri(0); ri; ++ri)
        {
            const dungeon_feature_type f = env.map_knowledge(*ri).feat();
            if (f == DNGN_UNSEEN)
                continue;
            const bool portal = feat_is_portal_entrance(f);
            const bool branch = feat_is_branch_entrance(f) || f == DNGN_ENTER_TEMPLE;
            const bool altar  = feat_is_altar(f);
            if (!portal && !branch && !altar)
                continue;
            const string key = make_stringf("%s@%d,%d", lv.c_str(), ri->x, ri->y);
            if (!s_feat_seen.insert(key).second)
                continue;
            _runlog("FEATURE", "%s %s on %s (%d,%d)",
                    portal ? "PORTAL" : branch ? "BRANCH" : "ALTAR",
                    dungeon_feature_name(f), lv.c_str(), ri->x, ri->y);
        }
    }

    // --- ENEMY roster diff + DAMAGE dealt (per-monster hp delta) ---
    static map<int, pair<int,string>> s_seen; // mid -> (hp, name)
    map<int, pair<int,string>> now;
    string appeared, dealt;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE || _ap_harmless(m))
            continue;
        const int id = m->mid;
        const string nm = m->name(DESC_PLAIN, true);
        now[id] = { m->hit_points, nm };
        auto it = s_seen.find(id);
        if (it == s_seen.end())
        {
            appeared += make_stringf("%s+%s @%d thr%d", appeared.empty() ? "" : ", ",
                nm.c_str(), grid_distance(you.pos(), m->pos()),
                (int) mons_threat_level(*m, false));
        }
        else if (m->hit_points < it->second.first)
        {
            dealt += make_stringf("%sdealt %d to %s (%d->%d)", dealt.empty() ? "" : "; ",
                it->second.first - m->hit_points, nm.c_str(),
                it->second.first, m->hit_points);
        }
    }
    string gone;
    for (auto &kv : s_seen)
        if (!now.count(kv.first))
            gone += make_stringf("%s-%s gone", gone.empty() ? "" : ", ",
                                 kv.second.second.c_str());
    s_seen = now;
    if (!appeared.empty()) _runlog("ENEMY", "%s", appeared.c_str());
    if (!gone.empty())     _runlog("ENEMY", "%s", gone.c_str());

    // --- DAMAGE taken (player hp delta; heals/regen raise hp -> not logged) ---
    static int s_last_hp = -1;
    string taken;
    if (s_last_hp >= 0 && you.hp < s_last_hp)
        taken = make_stringf("took %d (hp %d->%d)", s_last_hp - you.hp, s_last_hp, you.hp);
    s_last_hp = you.hp;
    if (!dealt.empty() || !taken.empty())
        _runlog("DAMAGE", "%s%s%s", dealt.c_str(),
                (!dealt.empty() && !taken.empty()) ? "; " : "", taken.c_str());

    // --- DECISION (+ fight-model snapshot when a hostile is in view) ---
    string line = make_stringf("%s -> cmd#%d", policy ? policy : "?", (int) chosen);
    if (!g_ap_why.empty())
        line += make_stringf(" | why=\"%s\"", g_ap_why.c_str());
    if (monster *prim = _nearest_hostile())
    {
        const fight_eval fe = _eval_fight(prim);
        line += make_stringf(" model:odpr=%.1f incoming=%.1f", fe.our_dpr, fe.incoming);
    }
    _runlog("DECISION", "%s", line.c_str());
}

// Shared run-log end-state dump: every carried item by true identity (equipped marked),
// the equipped set (WORN), and the full force-recomputed benefit-projection tables. Called
// on real death AND on a watchdog/terminate exit (a wedge is an end-of-run too), so the
// equip/drop/skill audit always has the final inventory + what the bot SHOULD have worn.
static void _runlog_endstate()
{
    if (!_runlog_file())
        return;

    string worn;
    for (int i = 0; i < ENDOFPACK; ++i)
    {
        const item_def &it = you.inv[i];
        if (!it.defined())
            continue;
        const bool eq = item_is_equipped(it);
        _runlog("INVENTORY", "%s%s", it.name(DESC_INVENTORY, false, true).c_str(),
                eq ? "  [equipped]" : "");
        if (eq)
            worn += make_stringf("%s%s", worn.empty() ? "" : " | ",
                                 it.name(DESC_PLAIN, false, true).c_str());
    }
    _runlog("WORN", "%s", worn.empty() ? "(nothing equipped)" : worn.c_str());

    autopilot_recompute_projections(true);
    const spawn_pop &P = _spawn_population();
    int kid = 0, kun = 0; vector<known_item> kn; _all_known_items(kn);
    for (const known_item &k : kn)
        if (k.it.base_type == OBJ_ARMOUR || k.it.base_type == OBJ_WEAPONS
            || k.it.base_type == OBJ_JEWELLERY)
            (k.it.is_identified() ? kid : kun)++;
    _runlog("TABLES", "metric spawn-weighted vs %s (%d spawns)  "
            "w_surv/kill/res=%.2g/%.2g/%.2g  [known %d id + %d unid]",
            P.place.c_str(), (int) P.mons.size(),
            _w("AP_W_SURVIVE", "AP_SKW_SURVIVE", 1.0),
            _w("AP_W_KILL", "AP_SKW_KILL", 20.0),
            _w("AP_W_RESIST", "AP_ARM_RESIST", 0.5), kid, kun);
    for (int di = 0; di < AP_NDOM; ++di)
    {
        const string &t = s_dom_table[di];
        size_t pos = 0;
        while (pos < t.size())
        {
            size_t nl = t.find('\n', pos);
            if (nl == string::npos) nl = t.size();
            if (nl > pos)
                _runlog("TABLES", "%s", t.substr(pos, nl - pos).c_str());
            pos = nl + 1;
        }
    }
    if (FILE *rf = _runlog_file()) fflush(rf);
}

void autopilot_record_death(const scorefile_entry &se)
{
    FILE *f = _telem_file();
    // The JSONL telemetry record and the human-readable run-log death dump are gated
    // independently; bail only if NEITHER sink is enabled.
    if (!f && !_runlog_file())
        return;

    const level_id here = level_id::current();
    const danger_info d = _danger_summary();
    // Public accessors only (the score fields are private and not yet
    // serialized at this point); the rest comes from still-valid live state.
    const int dtype = se.get_death_type();
    const string cause = se.death_description(scorefile_entry::DDV_LOGVERBOSE);

    if (f)
    {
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

    // Rich human-readable end-state dump for the equip/drop/skill audit (CRAWL_AP_RUNLOG).
    if (_runlog_file())
    {
        _runlog("DEATH", "%s | turn %d %s XL%d HP%d/%d AC%d EV%d SH%d str%d int%d dex%d",
                cause.c_str(), you.num_turns, here.describe().c_str(),
                you.experience_level, you.hp, you.hp_max,
                you.armour_class(), you.evasion(), player_shield_class(1, false),
                you.strength(), you.intel(), you.dex());
        _runlog_endstate();
    }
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
        // LEGAL BFS: identical, but it forbids the illegal diagonal "squeeze"
        // between two solid cells (the player can't move diagonally if both
        // orthogonally-shared cells are solid). If legal_down < bfs_down, the
        // down-stairs are isolated behind squeeze gaps the bot can never cross --
        // the level is genuinely unwinnable from here (the seed-3 D:1 mechanism).
        int legal_reach = 0, legal_down = 0, legal_up = 0;
        {
            set<coord_def> seen2;
            vector<coord_def> q{you.pos()};
            seen2.insert(you.pos());
            for (size_t qi = 0; qi < q.size(); ++qi)
            {
                const coord_def c = q[qi];
                ++legal_reach;
                const dungeon_feature_type cf = env.grid(c);
                if (_is_stone_down(cf)) ++legal_down;
                if (cf == DNGN_STONE_STAIRS_UP_I || cf == DNGN_STONE_STAIRS_UP_II
                    || cf == DNGN_STONE_STAIRS_UP_III) ++legal_up;
                for (adjacent_iterator ai(c); ai; ++ai)
                {
                    const coord_def n = *ai;
                    if (!in_bounds(n) || seen2.count(n))
                        continue;
                    const dungeon_feature_type nf = env.grid(n);
                    if (cell_is_solid(n) || nf == DNGN_DEEP_WATER || nf == DNGN_LAVA)
                        continue;
                    const coord_def d = n - c;
                    if (d.x != 0 && d.y != 0
                        && cell_is_solid(c + coord_def(d.x, 0))
                        && cell_is_solid(c + coord_def(0, d.y)))
                    {
                        continue;          // illegal diagonal squeeze
                    }
                    seen2.insert(n);
                    q.push_back(n);
                }
            }
        }
        // DRY-only reach: same legal BFS but ALSO blocks SHALLOW water. If this is
        // far below legal_reach, the unreached area (incl. the down-stairs) is gated
        // by shallow water -- i.e. the bot's explore/travel is (wrongly) avoiding
        // safe shallow water and stranding itself on the dry side.
        int dry_reach = 0, dry_down = 0;
        {
            set<coord_def> seen3;
            vector<coord_def> q{you.pos()};
            seen3.insert(you.pos());
            for (size_t qi = 0; qi < q.size(); ++qi)
            {
                const coord_def c = q[qi];
                ++dry_reach;
                if (_is_stone_down(env.grid(c))) ++dry_down;
                for (adjacent_iterator ai(c); ai; ++ai)
                {
                    const coord_def n = *ai;
                    if (!in_bounds(n) || seen3.count(n))
                        continue;
                    const dungeon_feature_type nf = env.grid(n);
                    if (cell_is_solid(n) || nf == DNGN_DEEP_WATER || nf == DNGN_LAVA
                        || nf == DNGN_SHALLOW_WATER)
                    {
                        continue;
                    }
                    const coord_def d = n - c;
                    if (d.x != 0 && d.y != 0
                        && cell_is_solid(c + coord_def(d.x, 0))
                        && cell_is_solid(c + coord_def(0, d.y)))
                    {
                        continue;
                    }
                    seen3.insert(n);
                    q.push_back(n);
                }
            }
        }
        // KNOWN-map permissive flood from us (mirrors what explore can traverse):
        // allow anything not KNOWN-solid/deep-water/lava (traps/doors/shallow OK),
        // expand only KNOWN tiles. kpass_frontier = how many unseen tiles touch it.
        // frontier==0 => we're in a known-SEALED pocket (explore correctly gives up,
        // the rest connects only via tiles we've never seen); frontier>0 => explore
        // is leaving reachable frontier unexplored (a real explore bug). Also log a
        // few sample frontier coords + the boundary feature histogram.
        int kpass_reach = 0, kpass_frontier = 0;
        string fsample, bound;
        {
            auto kblock = [](const coord_def &p) {
                if (!env.map_knowledge(p).known()) return false;
                const dungeon_feature_type ft = env.map_knowledge(p).feat();
                return feat_is_solid(ft) || ft == DNGN_DEEP_WATER || ft == DNGN_LAVA;
            };
            set<coord_def> seen4;
            vector<coord_def> q{you.pos()};
            seen4.insert(you.pos());
            int boundN = 0;
            for (size_t qi = 0; qi < q.size(); ++qi)
            {
                const coord_def c = q[qi];
                ++kpass_reach;
                for (adjacent_iterator ai(c); ai; ++ai)
                {
                    const coord_def n = *ai;
                    if (!in_bounds(n) || seen4.count(n))
                        continue;
                    if (!env.map_knowledge(n).known())
                    {
                        ++kpass_frontier;
                        if (kpass_frontier <= 6)
                            fsample += make_stringf("%d,%d ", n.x, n.y);
                        seen4.insert(n);   // count once
                        continue;
                    }
                    if (kblock(n))
                    {
                        if (boundN < 8)
                        {
                            bound += make_stringf("%d ", (int) env.map_knowledge(n).feat());
                            ++boundN;
                        }
                        continue;
                    }
                    seen4.insert(n);
                    q.push_back(n);
                }
            }
        }
        if (FILE *mf = f)
            fprintf(mf, "{\"k\":\"dryreach\",\"dry_reach\":%d,\"dry_down\":%d,"
                    "\"legal_reach\":%d,\"legal_down\":%d,\"kpass_reach\":%d,"
                    "\"kpass_frontier\":%d,\"fsample\":\"%s\",\"bound_feats\":\"%s\"}\n",
                    dry_reach, dry_down, legal_reach, legal_down,
                    kpass_reach, kpass_frontier, fsample.c_str(), bound.c_str());
        // ASCII dump of the bot's KNOWN map and the REAL map (gated by AP_MAPDUMP)
        // so a trap can be eyeballed: why the known-passable region has no frontier
        // while legal_reach escapes it. '@'=bot '>'=down '<'=up '#'=wall 'W'=deep
        // water 'x'=lava '.'=floor ' '=unseen(known map only).
        if (getenv("AP_MAPDUMP"))
        {
            auto chr = [](dungeon_feature_type ft) -> char {
                if (_is_stone_down(ft)) return '>';
                if (ft == DNGN_STONE_STAIRS_UP_I || ft == DNGN_STONE_STAIRS_UP_II
                    || ft == DNGN_STONE_STAIRS_UP_III) return '<';
                if (ft == DNGN_DEEP_WATER) return 'W';
                if (ft == DNGN_LAVA) return 'x';
                if (ft == DNGN_SHALLOW_WATER) return 'w';
                if (feat_is_solid(ft)) return '#';
                return '.';
            };
            for (int pass = 0; pass < 2; ++pass)   // 0 = known map, 1 = real map
            {
                fprintf(f, "{\"k\":\"map\",\"which\":\"%s\",\"rows\":[",
                        pass == 0 ? "known" : "real");
                bool first_row = true;
                for (int y = 0; y < GYM; ++y)
                {
                    string row;
                    bool any = false;
                    for (int x = 0; x < GXM; ++x)
                    {
                        const coord_def p(x, y);
                        char c;
                        if (p == you.pos()) c = '@';
                        else if (pass == 0)
                        {
                            if (!env.map_knowledge(p).known()) c = ' ';
                            else c = chr(env.map_knowledge(p).feat());
                        }
                        else
                            c = in_bounds(p) ? chr(env.grid(p)) : ' ';
                        if (c != ' ') any = true;
                        row += c;
                    }
                    if (!any) continue;            // skip empty rows
                    fprintf(f, "%s%s", first_row ? "" : ",",
                            _json_str(make_stringf("%3d %s", y, row.c_str())).c_str());
                    first_row = false;
                }
                fprintf(f, "]}\n");
            }
            fflush(f);
        }
        fprintf(f, "{\"k\":\"trapped\",\"reason\":%s,\"turn\":%d,\"place\":%s,"
                   "\"xl\":%d,\"hp\":%d,\"mhp\":%d,\"zot_turns\":%d,"
                   "\"known_tiles\":%d,\"down\":%d,\"up\":%d,\"hatch\":%d,\"branch\":%d,"
                   "\"real_down\":%d,\"real_up\":%d,\"deep_water\":%d,\"lava\":%d,"
                   "\"runed\":%d,\"sealed\":%d,\"transporter\":%d,\"grate\":%d,"
                   "\"bfs_reach\":%d,\"bfs_down\":%d,\"bfs_up\":%d,"
                   "\"legal_reach\":%d,\"legal_down\":%d,\"legal_up\":%d}\n",
                _json_str(why).c_str(), you.num_turns,
                _json_str(here.describe()).c_str(), you.experience_level,
                you.hp, you.hp_max, turns_until_zot(),
                known, down, up, hatch, branch,
                real_down, real_up, deep_water, lava,
                runed, sealed, transporter, grate,
                bfs_reach, bfs_down, bfs_up,
                legal_reach, legal_down, legal_up);
        fflush(f);
    }
    // Run-log end-state dump on a watchdog/terminate exit too (a wedge is an end-of-run):
    // captures the final inventory + WORN + projection tables for the equip/drop audit,
    // independent of the JSONL telemetry sink.
    if (_runlog_file())
    {
        _runlog("TERMINATE", "%s | turn %d %s XL%d HP%d/%d AC%d EV%d SH%d",
                why, you.num_turns, level_id::current().describe().c_str(),
                you.experience_level, you.hp, you.hp_max,
                you.armour_class(), you.evasion(), player_shield_class(1, false));
        // RNG-pure NAV census: distinguishes the wedge causes. cleared=is this level marked
        // explored; known/real_down = stone down-stairs in our map vs truly on the level;
        // reach_down = real down-stairs reachable by a legal flood from us; frontier =
        // reachable-but-unseen tiles (explore left work undone). cleared+reach_down=0 with
        // real_down>0 => explore quit early & mislabeled cleared; frontier>0 => same.
        {
            int known_down = 0, real_down = 0, reach_down = 0, frontier = 0;
            for (rectangle_iterator ri(1); ri; ++ri)
            {
                if (_is_stone_down(env.grid(*ri))) ++real_down;
                if (env.map_knowledge(*ri).known()
                    && _is_stone_down(env.map_knowledge(*ri).feat())) ++known_down;
            }
            // Legal flood over known-passable tiles (mirrors what travel can cross), also
            // counting reachable down-stairs and unseen-frontier touches.
            auto kblock = [](const coord_def &p) {
                if (!env.map_knowledge(p).known()) return true;     // unseen: a frontier, not crossed here
                const dungeon_feature_type ft = env.map_knowledge(p).feat();
                return feat_is_solid(ft) || ft == DNGN_DEEP_WATER || ft == DNGN_LAVA;
            };
            set<coord_def> seen; vector<coord_def> q{you.pos()}; seen.insert(you.pos());
            for (size_t qi = 0; qi < q.size(); ++qi)
            {
                const coord_def c = q[qi];
                if (_is_stone_down(env.grid(c))) ++reach_down;
                for (adjacent_iterator ai(c); ai; ++ai)
                {
                    const coord_def n = *ai;
                    if (!in_bounds(n) || seen.count(n)) continue;
                    if (!env.map_knowledge(n).known()) { ++frontier; seen.insert(n); continue; }
                    if (kblock(n)) continue;
                    seen.insert(n); q.push_back(n);
                }
            }
            // 8-way flood over the REAL grid (full level, exploration aside). Diagonals are
            // legitimate moves, so this is the true reachability: real_reach_down/up = stairs
            // the bot could actually walk to if it knew the way. real_reach_down>0 while
            // reach_down(known)==0 => autoexplore quit early (explore bug), not a trap.
            int real_reach = 0, real_reach_down = 0, real_reach_up = 0;
            {
                auto is_up = [](dungeon_feature_type f) {
                    return f == DNGN_STONE_STAIRS_UP_I || f == DNGN_STONE_STAIRS_UP_II
                        || f == DNGN_STONE_STAIRS_UP_III; };
                set<coord_def> seen2; vector<coord_def> q2{you.pos()}; seen2.insert(you.pos());
                for (size_t qi = 0; qi < q2.size(); ++qi)
                {
                    const coord_def c = q2[qi]; ++real_reach;
                    if (_is_stone_down(env.grid(c))) ++real_reach_down;
                    if (is_up(env.grid(c))) ++real_reach_up;
                    for (adjacent_iterator ai(c); ai; ++ai)
                    {
                        const coord_def n = *ai;
                        if (!in_bounds(n) || seen2.count(n)) continue;
                        const dungeon_feature_type nf = env.grid(n);
                        if (cell_is_solid(n) || nf == DNGN_DEEP_WATER || nf == DNGN_LAVA)
                            continue;
                        seen2.insert(n); q2.push_back(n);
                    }
                }
            }
            _runlog("NAV", "cleared=%d known_down=%d real_down=%d reach_down=%d frontier=%d "
                    "real_reach=%d real_reach_down=%d real_reach_up=%d",
                    (int) (s_cleared_levels.count(level_id::current()) > 0),
                    known_down, real_down, reach_down, frontier,
                    real_reach, real_reach_down, real_reach_up);
        }
        // RNG-pure ASCII map (AP_RUNLOG_MAP=1): known map then real map, both centered, so
        // a nav wedge can be eyeballed. @=us >=down <=up #=wall W=deep w=shallow x=lava .=floor
        // S=shop space=unseen(known map). Bounding box trimmed to the explored/real extent.
        if (getenv("AP_RUNLOG_MAP"))
        {
            auto chr = [](dungeon_feature_type ft) -> char {
                if (_is_stone_down(ft)) return '>';
                if (ft == DNGN_STONE_STAIRS_UP_I || ft == DNGN_STONE_STAIRS_UP_II
                    || ft == DNGN_STONE_STAIRS_UP_III) return '<';
                if (ft == DNGN_ENTER_SHOP) return 'S';
                if (ft == DNGN_DEEP_WATER) return 'W';
                if (ft == DNGN_SHALLOW_WATER) return 'w';
                if (ft == DNGN_LAVA) return 'x';
                if (feat_is_solid(ft)) return '#';
                return '.';
            };
            for (int pass = 0; pass < 2; ++pass)
            {
                _runlog("MAP", "--- %s map ---", pass == 0 ? "known" : "real");
                for (int y = 0; y < GYM; ++y)
                {
                    string row; bool any = false;
                    for (int x = 0; x < GXM; ++x)
                    {
                        const coord_def p(x, y); char c;
                        if (p == you.pos()) { c = '@'; any = true; }
                        else if (pass == 0)
                            c = env.map_knowledge(p).known()
                                ? chr(env.map_knowledge(p).feat()) : ' ';
                        else c = in_bounds(p) ? chr(env.grid(p)) : ' ';
                        if (c != ' ' && c != '#') any = true;
                        row += c;
                    }
                    // rtrim; skip blank rows
                    while (!row.empty() && row.back() == ' ') row.pop_back();
                    if (any && !row.empty())
                        _runlog("MAP", "%3d %s", y, row.c_str());
                }
            }
        }
        _runlog_endstate();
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

// Env-gated Lair survival tactics, for FIXED-STATE A/B from the Lair:2 checkpoint
// (CRAWL_AP_SAVE_AT). Set AP_T to a combination of: "bsk" (Berserk when surrounded),
// "bline" (B-line to the nearest reachable down-stair = escape + progress). "nopeel"
// (handled in _mode_peel_herd) disables peeling so we fight/escape instead. Runs
// high (above peel_herd). Lair-chain only.
static command_type _policy_lair_test()
{
    const char *t = getenv("AP_T");
    if (!t)
        return CMD_NO_CMD;
    const branch_type br = level_id::current().branch;
    if (br == BRANCH_DUNGEON || br == BRANCH_TEMPLE)
        return CMD_NO_CMD;
    const string mode = t;
    const threat_survey s = _survey();
    // "scroll": when surrounded (>=3 adjacent), read unidentified scrolls -- seed 30
    // OWNS a scroll of teleportation + blinking (escape) and 4x immolation (AoE that
    // hits the surround); it just never IDs/uses them. Reading aggressively the
    // moment we're surrounded (not at HP-crit, which gives only 1-2 reads) maximises
    // the chance of escaping or AoE-clearing before the pack kills us.
    if (mode.find("scroll") != string::npos && s.adjacent >= 1 && !you.confused()
        && !you.duration[DUR_TELEPORT] && you.hp * 100 >= you.hp_max * 55)
    {
        // Read EARLY (first adjacency, HP>=55%) so the first immolation's explosion
        // is small + survivable; once it IDs immolation the other copies are skipped
        // (_find_unid_scroll), so later reads draw from the remaining unid scrolls
        // (teleport/blink) and can escape.
        if (item_def *sc = _find_unid_scroll())
        {
            const command_type r = _read_or_handoff(sc);
            if (r != CMD_NO_CMD) return r;
        }
    }
    if (mode.find("bsk") != string::npos && s.adjacent >= 3
        && you.hp * 100 >= you.hp_max * 50 && !you.berserk()
        && !you.duration[DUR_EXHAUSTED] && _can_invoke(ABIL_TROG_BERSERK))
    {
        const command_type r = _invoke_or_handoff(ABIL_TROG_BERSERK, "berserk (Trog)");
        if (r != CMD_NO_CMD) return r;
    }
    if (mode.find("sub") != string::npos && br == BRANCH_LAIR)
    {
        // B-line to the reachable sub-branch entrance and ENTER it: escapes the
        // Lair surround onto a fresh level AND is the direct rune path.
        const dungeon_feature_type hf = env.grid(you.pos());
        if (_is_subbranch_entry(hf))
            return CMD_GO_DOWNSTAIRS;
        const coord_def e = _nearest_feat(_is_subbranch_entry);
        if (!e.origin())
        {
            const command_type c = _travel_to(e);
            if (c != CMD_NO_CMD)
                return c;
        }
    }
    if (mode.find("bline") != string::npos)
    {
        const dungeon_feature_type hf = env.grid(you.pos());
        if (_is_stone_down(hf))
            return CMD_GO_DOWNSTAIRS;
        const coord_def d = _nearest_feat(_is_stone_down);
        if (!d.origin())
        {
            const command_type c = _travel_to(d);
            if (c != CMD_NO_CMD)
                return c;
        }
    }
    return CMD_NO_CMD;
}

// ---- Persist/restore the autopilot's navigation memory in the GAME SAVE --------
// Ascending, peeling crowds and stairdancing are core play, and they all gate on
// which levels we've CLEARED (plus the recorded sub-branch/Lair entrances and the
// fled-stair avoid-set). That memory lives in file-statics that reset whenever the
// process restarts -- so a save/reload (a real user resume, OR a death-checkpoint
// test that resumes from a saved game) used to lose it and disable those tactics.
// We mirror the whole nav-state into you.props (which IS marshalled into the save)
// once per turn, and restore it once on reload, so the escapes survive a reload.
static string _ser_lp(const level_pos &lp)
{
    if (!lp.is_valid())
        return "";
    return make_stringf("%s:%d:%d", lp.id.describe().c_str(), lp.pos.x, lp.pos.y);
}
static level_pos _parse_lp(const string &s)
{
    if (s.empty())
        return level_pos();
    const size_t p2 = s.rfind(':');
    if (p2 == string::npos || p2 == 0)
        return level_pos();
    const size_t p1 = s.rfind(':', p2 - 1);
    if (p1 == string::npos)
        return level_pos();
    const level_id id = level_id::parse_level_id(s.substr(0, p1));
    const int x = atoi(s.substr(p1 + 1, p2 - p1 - 1).c_str());
    const int y = atoi(s.substr(p2 + 1).c_str());
    return level_pos(id, coord_def(x, y));
}
static void _persist_ap_state()
{
    string cl;
    for (const level_id &l : s_cleared_levels)
        cl += (cl.empty() ? "" : ",") + l.describe();
    you.props["ap_cleared"] = cl;
    string av;
    for (const level_pos &lp : s_avoid_down)
        av += (av.empty() ? "" : ";") + _ser_lp(lp);
    you.props["ap_avoid_down"] = av;
    string vd;
    for (const level_pos &lp : s_visited_down)
        vd += (vd.empty() ? "" : ";") + _ser_lp(lp);
    you.props["ap_visited_down"] = vd;
    string pd;
    for (const level_pos &lp : s_portals_done)
        pd += (pd.empty() ? "" : ";") + _ser_lp(lp);
    you.props["ap_portals_done"] = pd;
    you.props["ap_subbranch"] = _ser_lp(s_subbranch);
    you.props["ap_subbranch_diff"] = s_subbranch_diff;
    you.props["ap_lair_pos"] = _ser_lp(s_lair_pos);
    you.props["ap_temple_done"] = s_temple_done;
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
    // FEATURE-7: handoff-history. Records joined by RS (\x1e), fields by US (\x1f) --
    // control chars that never appear in level/monster names or reasons, so the encoding
    // is unambiguous without escaping.
    {
        const char FS = '\x1f';
        string hh;
        for (const handoff_record &r : s_handoff_history)
        {
            if (!hh.empty()) hh += '\x1e';
            hh += make_stringf("%d", r.turn); hh += FS;
            hh += r.place;                    hh += FS;
            hh += r.reason;                   hh += FS;
            hh += r.trigger;                  hh += FS;
            hh += make_stringf("%d", r.hp);   hh += FS;
            hh += make_stringf("%d", r.mhp);  hh += FS;
            hh += make_stringf("%d", r.hp_pct); hh += FS;
            hh += r.top_threat;
        }
        you.props["ap_handoff_hist"] = hh;
    }
    // R2: out-of-LOS monster memory -- mid/type/name/level/pos/turn/hd/flags/incoming,
    // records joined by RS (\x1e), fields by US (\x1f), exactly like the history above.
    {
        const char FS = '\x1f';
        string mm;
        for (const auto &kv : s_mon_mem)
        {
            const mon_mem &e = kv.second;
            if (!mm.empty()) mm += '\x1e';
            mm += make_stringf("%u", (unsigned) e.mid);               mm += FS;
            mm += make_stringf("%d", (int) e.type);                   mm += FS;
            mm += e.name;                                             mm += FS;
            mm += e.level.describe();                                 mm += FS;
            mm += make_stringf("%d,%d", e.last_pos.x, e.last_pos.y);  mm += FS;
            mm += make_stringf("%d", e.last_seen_turn);               mm += FS;
            mm += make_stringf("%d", e.hd);                           mm += FS;
            mm += make_stringf("%d%d%d%d", (int) e.unique, (int) e.caster,
                               (int) e.nasty, (int) e.ranged);        mm += FS;
            mm += make_stringf("%.3f", e.incoming_dpr);
        }
        you.props["ap_mon_mem"] = mm;
    }
}
static void _restore_ap_state()
{
    if (you.props.exists("ap_cleared"))
        for (const string &t : split_string(",", you.props["ap_cleared"].get_string()))
            if (!t.empty())
                s_cleared_levels.insert(level_id::parse_level_id(t));
    if (you.props.exists("ap_avoid_down"))
        for (const string &t : split_string(";", you.props["ap_avoid_down"].get_string()))
        {
            const level_pos lp = _parse_lp(t);
            if (lp.is_valid()) s_avoid_down.insert(lp);
        }
    if (you.props.exists("ap_visited_down"))
        for (const string &t : split_string(";", you.props["ap_visited_down"].get_string()))
        {
            const level_pos lp = _parse_lp(t);
            if (lp.is_valid()) s_visited_down.insert(lp);
        }
    if (you.props.exists("ap_portals_done"))
        for (const string &t : split_string(";", you.props["ap_portals_done"].get_string()))
        {
            const level_pos lp = _parse_lp(t);
            if (lp.is_valid()) s_portals_done.insert(lp);
        }
    if (you.props.exists("ap_subbranch"))
        s_subbranch = _parse_lp(you.props["ap_subbranch"].get_string());
    if (you.props.exists("ap_subbranch_diff"))
        s_subbranch_diff = you.props["ap_subbranch_diff"].get_int();
    if (you.props.exists("ap_lair_pos"))
        s_lair_pos = _parse_lp(you.props["ap_lair_pos"].get_string());
    if (you.props.exists("ap_temple_done"))
        s_temple_done = you.props["ap_temple_done"].get_bool();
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
    // FEATURE-7: restore the handoff-history timeline so it survives a save/reload.
    if (you.props.exists("ap_handoff_hist"))
    {
        s_handoff_history.clear();
        for (const string &rec : split_string("\x1e", you.props["ap_handoff_hist"].get_string(),
                                              false, true))
        {
            if (rec.empty()) continue;
            const vector<string> f = split_string("\x1f", rec, false, true);
            if (f.size() < 8) continue;
            handoff_record r;
            r.turn       = atoi(f[0].c_str());
            r.place      = f[1];
            r.reason     = f[2];
            r.trigger    = f[3];
            r.hp         = atoi(f[4].c_str());
            r.mhp        = atoi(f[5].c_str());
            r.hp_pct     = atoi(f[6].c_str());
            r.top_threat = f[7];
            s_handoff_history.push_back(r);
        }
    }
    // R2: out-of-LOS monster memory (mirrors the persist block above).
    if (you.props.exists("ap_mon_mem"))
    {
        s_mon_mem.clear();
        for (const string &rec : split_string("\x1e", you.props["ap_mon_mem"].get_string(),
                                              false, true))
        {
            if (rec.empty()) continue;
            const vector<string> f = split_string("\x1f", rec, false, true);
            if (f.size() < 9) continue;
            mon_mem e;
            e.mid  = (mid_t) strtoul(f[0].c_str(), nullptr, 10);
            e.type = (monster_type) atoi(f[1].c_str());
            e.name = f[2];
            e.level = level_id::parse_level_id(f[3]);
            {
                const vector<string> xy = split_string(",", f[4], false, true);
                if (xy.size() == 2)
                    e.last_pos = coord_def(atoi(xy[0].c_str()), atoi(xy[1].c_str()));
            }
            e.last_seen_turn = atoi(f[5].c_str());
            e.hd = atoi(f[6].c_str());
            if (f[7].size() >= 4)
            {
                e.unique = f[7][0] == '1';
                e.caster = f[7][1] == '1';
                e.nasty  = f[7][2] == '1';
                e.ranged = f[7][3] == '1';
            }
            e.incoming_dpr = atof(f[8].c_str());
            if (e.mid)
                s_mon_mem[e.mid] = e;
        }
    }
}

// B1 NEW-GAME LIFECYCLE RESET. Called from startup.cc _post_init() for BOTH a freshly
// created character AND a loaded save, ONCE as the game session begins (before the first
// _decide()). Without this, ALL the file-scope autopilot state below survives a same-
// process new game (death/quit -> menu -> new character, or load), so a second game would
// inherit the previous run's cleared-levels, handoff history, watchdog anchors, and (via
// the deepest-depth spawn cache) wrong-depth projections. We reset every per-game datum
// here and bump s_game_gen so the function-static gates/caches re-initialise too. The
// session engagement mode is preserved: an UNATTENDED -autopilot sweep keeps driving the
// new game; an interactive copilot hands the keyboard back (re-engage with Ctrl-A).
void autopilot_new_game()
{
    // B1 diagnostic (CRAWL_AP_RUNLOG only): report what the PREVIOUS game left behind
    // BEFORE we wipe it, so a two-games-in-one-process run visibly proves the reset --
    // nonzero counts here on a second game's start are exactly the leak this fixes.
    _runlog("SYSTEM", "new_game reset: cleared=%d nibbled=%d history=%d avoid=%d portals=%d",
            (int) s_cleared_levels.size(), (int) s_nibbled.size(),
            (int) s_handoff_history.size(), (int) s_avoid_down.size(),
            (int) s_portals_done.size());

    // Engagement: keep driving unattended sweeps; require a fresh Ctrl-A interactively.
    s_active        = s_unattended;
    s_fell_reanchor = true;                 // re-anchor the fall detector on the new game
    s_idle_after_handoff = 0;

    // Decision / debug-harness record.
    g_ap_why.clear();
    g_ap_last = ap_decision_record();

    // Profiling counters (per-game stats).
    s_decide_cpu = s_path_cpu = 0; s_decide_calls = s_path_calls = 0;

    // Pending-handoff + consumable-handoff request state.
    s_consume_handoff_req = false;          s_consume_handoff_reason.clear();
    s_pending_handoff_reason.clear();       s_pending_handoff_trigger.clear();
    s_handoff_history.clear();

    // Projection caches (tables/winners/json + the projection-only damage multiplier).
    s_proj_base_dmg_mult = 1.0;
    for (int i = 0; i < AP_NDOM; ++i)
    {
        s_dom_table[i].clear();
        s_dom_winner[i] = proj_winner();
        s_dom_has_winner[i] = false;
        s_dom_json[i] = dom_json();
    }

    // Combat / standoff / LOS-break / hunt state.
    s_temple_done = false;
    s_hp_drop_last_turn = 0;
    s_standoff = false;
    s_los_break_turn = -1; s_los_break_prev = coord_def();
    s_los_break_run = 0;   s_los_break_last = -1;
    s_hunt_mid = 0;        s_hunt_start = -1;

    // R2: out-of-LOS monster memory. R3: the stair-lure kill cycle.
    s_mon_mem.clear();
    s_lure_cycle = lure_cycle();

    // Navigation memory (cleared/avoid/visited/portals/subbranch/lair/strict-gate).
    s_cleared_levels.clear();
    s_subbranch = level_pos();  s_subbranch_diff = 999;
    s_lair_pos  = level_pos();
    s_reset_done_mid = 0;
    s_avoid_down.clear();   s_lure_fled = false;   s_visited_down.clear();
    s_portals_done.clear();
    s_strict_start.clear(); s_strict_charted.clear(); s_clear_label.clear();

    // Arrival shout/wait.
    s_pending_arrival = false; s_arrival_shouted = false; s_arrival_waits = 0;

    // Escape-hatch + shop return-trip memory.
    s_esc_lev = level_id(); s_esc_pos = coord_def(); s_esc_price = 99999;
    s_shop_back = level_pos(); s_shop_back_price = 0; s_shop_back_value = 0;

    // Stair-nibble routine.
    s_nibbled.clear();
    s_nib_level = level_id(); s_nib_phase = NIB_CLEAR; s_nib_anchor = coord_def();
    s_nib_used.clear();       s_nib_start_turn = 0;
    s_nib_arrived = false;    s_nib_need_mark = false;
    s_nib_prev_down = 0;      s_nib_parent_down.clear();

    // HP history ring (for telemetry).
    s_hist_head = 0; s_hist_count = 0; s_last_telem_turn = -1; s_last_telem_hp = -1;

    // Bump the generation so the function-static gates/caches that can't be reached from
    // here (the _restore gate, watchdog/standoff/arrival/turn-cap/checkpoint anchors in
    // _decide, the spawn-population + recompute + skill-focus caches) re-initialise on the
    // first decision of the new game -- in particular, _restore_ap_state() runs again so a
    // LOADED save's nav-memory is read back in.
    ++s_game_gen;
}

// ---- DEBUG HARNESS: state dump + snapshot (bound to keys in main.cc) ----------

// Recompute every projection domain and refresh its cached table + winner. Gated on a
// gear/skill change signature + the AP_ARM_RECONSIDER_TURNS cadence + branch change;
// force=true bypasses the gate (used by Ctrl-D / after an equip so the dump always
// reflects NOW). When due: re-pick the 100% skill, then re-render every domain.
void autopilot_recompute_projections(bool force)
{
    if (!you.on_current_level) return;
    static int last_recon = INT_MIN, last_sig = INT_MIN;
    static branch_type last_branch = NUM_BRANCHES;
    static unsigned int gen = ~0u;          // B1: force a recompute on a new game
    if (gen != s_game_gen)
    { gen = s_game_gen; last_recon = INT_MIN; last_sig = INT_MIN; last_branch = NUM_BRANCHES; }
    int recon = 200;
    if (const char *e = getenv("AP_ARM_RECONSIDER_TURNS")) { int v=atoi(e); if (v>0) recon=v; }
    const branch_type br = level_id::current().branch;
    const int sig = _gear_known_sig();
    const bool due = force || you.num_turns-last_recon>=recon || sig!=last_sig || br!=last_branch;
    if (!due) return;
    last_recon=you.num_turns; last_sig=sig; last_branch=br;
    _maybe_switch_skill();          // re-pick + set 100% training
    _recompute_all_domains();       // fill every domain's cached table + winner
}

// Dump the last decision + live state to <CRAWL_AP_DEBUG_DIR>/latest.txt (atomic,
// for a `watch cat` pane) and append a JSONL line to decisions.jsonl. Default dir
// is ../../util/ap_tests/.debug (relative to the crawl-ref/source run dir).
void autopilot_dump_state()
{
    const char *dbg_env = getenv("CRAWL_AP_DEBUG_DIR");
    string dir = dbg_env ? dbg_env : "../../util/ap_tests/.debug";
    if (!check_mkdir("Autopilot debug directory", &dir, true))
        return;                                   // dir now has a trailing separator

    const level_id here = level_id::current();
    const danger_info d = _danger_summary();
    const command_type cmd = g_ap_last.valid ? g_ap_last.command : CMD_NO_CMD;
    // command_to_name() returns "CMD_NO_CMD" for the synthetic dispatch values, which
    // is misleading (CMD_NEXT_CMD means the policy ALREADY acted directly). Label them
    // truthfully; fall back to a numeric tag for any real command without a key name.
    auto cmd_label = [](command_type c) -> string
    {
        if (c == CMD_NEXT_CMD) return "CMD_NEXT_CMD (policy acted directly this turn)";
        if (c == CMD_NO_CMD)   return "CMD_NO_CMD (passed to next policy)";
        const string n = command_to_name(c);
        return (n.empty() || n == "CMD_NO_CMD") ? make_stringf("cmd#%d", (int) c) : n;
    };
    const string cmdname = cmd_label(cmd);

    string body;
    body += make_stringf("turn %d   %s   XL%d   HP %d/%d   gold %d\n",
                you.num_turns, here.describe().c_str(), you.experience_level,
                you.hp, you.hp_max, you.gold);
    body += make_stringf("god %s (piety %d)   status [%s]   bezotted=%d\n",
                god_name(you.religion).c_str(), you.piety(),
                _status_flags().c_str(), bezotted() ? 1 : 0);

    body += "\n-- DECISION --\n";
    if (g_ap_last.valid)
        body += make_stringf("policy : %s\ncommand: %s\nwhy    : %s\n",
                    g_ap_last.pol.c_str(), cmdname.c_str(),
                    g_ap_last.why.empty()
                        ? "(policy name only -- this policy not yet instrumented)"
                        : g_ap_last.why.c_str());
    else
        body += "(no autopilot decision yet -- press the step key)\n";

    body += "\n-- THREAT --\n";
    body += make_stringf("hostiles %d  adjacent %d  nearest %d  maxthreat %d  sumthreat %d\n",
                d.n, d.adjacent, d.nearest, d.max_threat, d.sum_threat);
    body += make_stringf("nearest few: %s\n", d.list.c_str());

    body += "\n-- AUTOPILOT NAV-MEMORY --\n";
    string cl;
    for (const level_id &l : s_cleared_levels)
        cl += (cl.empty() ? "" : ", ") + l.describe();
    body += make_stringf("cleared: %s\n", cl.empty() ? "(none)" : cl.c_str());
    string av;
    for (const level_pos &lp : s_avoid_down)
        av += (av.empty() ? "" : "; ") + _ser_lp(lp);
    body += make_stringf("avoid_down: %s\n", av.empty() ? "(none)" : av.c_str());
    body += make_stringf("lair_pos: %s   subbranch: %s (diff %d)   temple_done: %d\n",
                _ser_lp(s_lair_pos).c_str(), _ser_lp(s_subbranch).c_str(),
                s_subbranch_diff, s_temple_done ? 1 : 0);
    body += make_stringf("standoff: %d   lure_fled: %d\n",
                s_standoff ? 1 : 0, s_lure_fled ? 1 : 0);

    {
        const spawn_pop &P = _spawn_population();
        int kid=0, kun=0; vector<known_item> kn; _all_known_items(kn);
        for (const known_item &k : kn)
            if (k.it.base_type==OBJ_ARMOUR||k.it.base_type==OBJ_WEAPONS||k.it.base_type==OBJ_JEWELLERY)
                (k.it.is_identified()?kid:kun)++;
        body += make_stringf(
            "\n-- BENEFIT PROJECTION (spawn-weighted vs %s, %d spawns; "
            "w_surv/kill/res = %.2g/%.2g/%.2g) [known: %d id + %d unid] --\n",
            P.place.c_str(), (int) P.mons.size(),
            _w("AP_W_SURVIVE","AP_SKW_SURVIVE",1.0), _w("AP_W_KILL","AP_SKW_KILL",20.0),
            _w("AP_W_RESIST","AP_ARM_RESIST",0.5), kid, kun);
        for (int di=0; di<AP_NDOM; ++di)
            body += s_dom_table[di];
    }

    // Atomic replace so a watching reader never sees a torn file.
    const string latest = dir + "latest.txt";
    const string tmp    = latest + ".tmp";
    if (FILE *f = fopen(tmp.c_str(), "w"))
    {
        fputs(body.c_str(), f);
        fclose(f);
        rename(tmp.c_str(), latest.c_str());
    }
    // FEATURE-7: latest.txt (the file above) stays for terminal/Ctrl-V debugging, but it no
    // longer feeds the dashboard -- emit the structured state.json alongside it. This is the
    // SINGLE place state.json is written, so it covers both Ctrl-D (main.cc calls
    // recompute+dump_state) and a handoff (_ap_handoff sets s_pending_handoff_reason then
    // calls dump_state). NOT per-turn: dump_state runs only on handoff / Ctrl-D / Ctrl-V /
    // AP_DUMP_EVERY.
    _ap_write_handoff_state(s_pending_handoff_reason, s_pending_handoff_trigger);
    s_pending_handoff_reason.clear();   // consumed; a later plain refresh is not a handoff
    s_pending_handoff_trigger.clear();

    const string log = dir + "decisions.jsonl";
    if (FILE *f = fopen(log.c_str(), "a"))
    {
        fprintf(f,
            "{\"turn\":%d,\"place\":%s,\"xl\":%d,\"hp\":%d,\"mhp\":%d,"
            "\"pol\":%s,\"cmd\":%s,\"why\":%s,"
            "\"nh\":%d,\"adj\":%d,\"near\":%d,\"mthr\":%d,\"mons\":%s}\n",
            you.num_turns, _json_str(here.describe()).c_str(),
            you.experience_level, you.hp, you.hp_max,
            _json_str(g_ap_last.valid ? g_ap_last.pol : "?").c_str(),
            _json_str(cmdname).c_str(), _json_str(g_ap_last.why).c_str(),
            d.n, d.adjacent, d.nearest, d.max_threat, d.list.c_str());
        fclose(f);
    }
    // (No in-game message: Ctrl-V/Ctrl-D dump every step and would spam the log.
    //  The file update is silent; watch it in another pane.)
}

// FEATURE-2 / QA-7: map a handoff reason string to the AP_HANDOFF_* trigger. This is now
// a FALLBACK only -- the structured trigger code is carried from the trigger site
// (s_pending_handoff_trigger / ap_danger::code / handoff_record::trigger) and preferred
// wherever available. Used for restored-from-save history records (which carry their own
// code) and as a defensive last resort if a code was somehow not set.
static string _handoff_trigger(const string &reason)
{
    if (reason.empty())
        return "";
    auto has = [&](const char *s){ return reason.find(s) != string::npos; };
    if (has("would quaff") || has("would read") || has("would ") )
                                      return "AP_HANDOFF_CONSUMABLE";  // FEATURE-3
    if (has("fell through"))          return "AP_HANDOFF_FELL";        // FEATURE-3
    if (has("invisible enemy"))       return "AP_HANDOFF_INVIS";       // FEATURE-3
    if (has("dangerous caster"))      return "AP_HANDOFF_CASTER";      // FEATURE-9
    if (has("unique"))                return "AP_HANDOFF_UNIQUE";
    if (has("HP ") && has("<="))      return "AP_HANDOFF_HP_PCT";
    if (has("tough pack"))            return "AP_HANDOFF_THREAT";
    if (has("nasty foe"))             return "AP_HANDOFF_NASTY";
    if (has("stuck"))                 return "AP_HANDOFF_STUCK";
    if (has("mesmerised") || has("confused") || has("paralysed")
        || has("petrifying") || has("poison"))
        return "AP_HANDOFF_STATUS";
    return "";
}

// FEATURE-4: per-monster fight projection (dashboard panel 3). Build the state.json
// "monsters" array by running the EXISTING RNG-free fight model over every HOSTILE in
// LOS (harmless firewood/butterflies skipped, per _ap_harmless). For each foe emit our
// single-target DPR, its incoming DPR, turns-to-kill / turns-to-die, a win/risky/lose
// verdict derived from the SAME clear-vs-die margin _eval_fight/_ap_danger use (so the
// panel agrees with the handoff trigger), plus unique/ranged flags. The array is ordered
// most-dangerous-first. Numbers reuse the model primitives -- NO second damage model.
// FEATURE-10 (qw finding 3): per-element resist-gap intel. qw monsters.lua
// fire/cold/elec/pois/acid_resistance_monsters[] + want_resistance() (plans-emergency.lua
// l.685-711) flags a LOS foe that deals an element we UNDER-resist and can reach/hit us.
// qw drinks resistance there; WE must not (FEATURE-3 consumable handoff) -- this is purely
// dashboard intel ("you're about to eat unresisted fire -- consider rF or retreat"). The
// curated scary elemental foes (fire crab / ice beast / freezing wraith / spark wasp) are
// ALREADY threat-amplified by FEATURE-9's _ap_scary_amp; this adds the broader element-list
// gap flags. Type lists ported from qw, restricted to the D/Lair/Orc/Swamp/early-Vaults band.
static const char *_ap_resist_gap_kind(monster_type t)
{
    switch (t)
    {
    case MONS_FIRE_CRAB:      case MONS_HELLEPHANT:  case MONS_XTAHUA:
        return "fire";
    case MONS_ICE_BEAST:      case MONS_FREEZING_WRAITH:
        return "cold";
    case MONS_BLACK_DRACONIAN: case MONS_STORM_DRAGON: case MONS_SPARK_WASP:
        return "elec";
    case MONS_SWAMP_DRAKE:
        return "pois";
    case MONS_ACID_BLOB:
        return "acid";
    default:
        return "";
    }
}

// True (and *kind set to fire/cold/elec/pois/acid) when m deals an element we under-resist
// at qw's want_resistance() thresholds (rF<3, rC<3, rElec<1, rPois<1, rCorr none) AND can
// reach/hit us (ranged, or a non-fleeing melee foe). RNG-free, read-only.
static bool _ap_resist_gap(const monster *m, string *kind)
{
    if (!m)
        return false;
    const char *k = _ap_resist_gap_kind(m->type);
    if (!*k)
        return false;
    bool under = false;
    if      (!strcmp(k, "fire")) under = player_res_fire() < 3;
    else if (!strcmp(k, "cold")) under = player_res_cold() < 3;
    else if (!strcmp(k, "elec")) under = player_res_electricity() < 1;
    else if (!strcmp(k, "pois")) under = player_res_poison() < 1;
    else if (!strcmp(k, "acid")) under = player_res_corrosion() <= 0;
    if (!under)
        return false;
    if (!_ranged_threat(m) && mons_is_fleeing(*m))   // can't reach/hit us right now
        return false;
    if (kind)
        *kind = k;
    return true;
}

// FEATURE-14 (qw monsters.lua monster_move_delay l.302-342): a monster's MOVE delay in
// aut -- the same quantity the engine compares in monster_info::speed_description (move
// energy * 10 / speed cadence). Smaller = the monster moves more often = it is faster than
// us. qw's haste/berserk (×2/3) and slow (×1.5) factors folded in. Read-only, RNG-free.
static double _mon_move_delay(const monster *m)
{
    if (!m)
        return 10.0;
    const int sp = m->speed > 0 ? m->speed : 10;
    double delay = (double) m->action_energy(EUT_MOVE) * 10.0 / sp;
    if (m->has_ench(ENCH_HASTE) || m->berserk()) delay *= 2.0 / 3.0;
    if (m->has_ench(ENCH_SLOW))                  delay *= 1.5;
    return delay;
}
// Our movement delay in aut (terrain-agnostic, matching the engine's own fast/slow
// reference baseline in speed_description -- player_movement_speed(false,false)). 10 = normal.
static double _player_move_delay()
{
    return (double) player_movement_speed(false, false);
}
// FEATURE-14: this LOS hostile moves more often than we do -> we cannot simply walk away
// from it (the "faster" chip + escape-feasibility input). Strict, with a small epsilon.
static bool _mon_faster_than_us(const monster *m)
{
    return _mon_move_delay(m) < _player_move_delay() - 0.01;
}

struct mon_proj
{
    string name, flags;
    string scary_reason;        // FEATURE-9: "rF gap"/"out-of-depth"/... ("" if none)
    string resist_gap;          // FEATURE-10: under-resisted element kind ("" if none)
    bool   faster = false;      // FEATURE-14: moves more often than us (can't outrun)
    int    dist = 0, hd = 0;
    double our_dpr = 0.0, incoming_dpr = 0.0;
    double clear_rounds = 0.0, die_rounds = 0.0;
    int    ttk = 0;             // ceil(monster_hp / our_dpr); 999 if we cannot hurt it
    int    ttd = -1;            // ceil(our_hp / incoming_dpr); -1 == "inf" (it cannot hurt us)
    const char *verdict = "win";
    bool   unique = false, ranged = false;
    double threat = 0.0;        // sort key (most dangerous first)
};
// FEATURE-4: collect the per-hostile fight projection ONCE (the RNG-free fight model
// over every non-harmless hostile in LOS), sorted most-dangerous-first. _ap_monsters_json
// serializes this same vector for the monsters[] panel.
static vector<mon_proj> _ap_collect_monsters()
{
    vector<mon_proj> mons;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || _ap_harmless(m))
        {
            continue;
        }
        mon_proj p;
        p.name   = m->name(DESC_PLAIN);
        p.dist   = grid_distance(you.pos(), m->pos());
        p.hd     = m->get_hit_dice();
        p.unique = mons_is_unique(m->type);
        p.ranged = _ranged_threat(m);
        p.faster = _mon_faster_than_us(m);      // FEATURE-14: can't outrun it

        // Our DPR vs THIS foe (single target -- no cleave): same swing/speed/hit-chance
        // primitives the pack model uses, just not summed over the pack.
        p.our_dpr = _our_swings_per_round()
                    * _post_ac(_our_swing_damage(), m->armour_class())
                    * _our_hit_chance(m);
        // Its incoming DPR vs us: melee + the single highest-expected spell/ranged option.
        const incoming_magic mag = _incoming_magic_dpr(m);
        p.incoming_dpr = _incoming_melee_dpr(m) + mag.unavoidable + mag.avoidable;

        p.clear_rounds = p.our_dpr > 0.01 ? m->hit_points / p.our_dpr : 999.0;
        p.die_rounds   = p.incoming_dpr > 0.01 ? you.hp / p.incoming_dpr : 999.0;
        p.ttk = p.our_dpr > 0.01
                ? (int) ceil(m->hit_points / p.our_dpr) : 999;
        p.ttd = p.incoming_dpr > 0.01
                ? (int) ceil(you.hp / p.incoming_dpr) : -1;

        // Verdict from the SAME clear-vs-die margin _eval_fight uses (margin 1.5): we
        // must clear it well before it clears us to call it a win. A unique is never a
        // comfortable auto-win in copilot mode (it triggers a handoff), so cap it at
        // "risky" -- keeps the panel consistent with the AP_HANDOFF_UNIQUE trigger.
        if (p.clear_rounds * 1.5 < p.die_rounds)      p.verdict = "win";
        else if (p.clear_rounds >= p.die_rounds)      p.verdict = "lose";
        else                                          p.verdict = "risky";
        if (p.unique && !strcmp(p.verdict, "win"))    p.verdict = "risky";

        if (m->is_actual_spellcaster() || m->has_spells()) p.flags += "caster ";
        if (m->is_priest())                                p.flags += "priest ";
        if (_is_hand_caster(m->type))                      p.flags += "hand_caster ";
        if (_is_los_danger(m->type))                       p.flags += "los_danger ";  // FEATURE-12
        if (find_player_stab_type(*m) != STAB_NO_STAB)     p.flags += "stab ";         // FEATURE-12
        if (_is_kiter(m))                                  p.flags += "kiter ";
        if (p.faster)                                      p.flags += "faster ";   // FEATURE-14
        if (mons_is_fleeing(*m))                           p.flags += "fleeing ";
        if (m->asleep())                                   p.flags += "asleep ";
        if (m->berserk())                                  p.flags += "berserk ";
        if (!p.flags.empty()) p.flags.pop_back();   // trim trailing space

        // FEATURE-9: scary-monster amplification reason (independent of distance, so
        // a far out-of-depth foe still surfaces on the panel before it engages).
        {
            string sr;
            if (_ap_scary_amp(m, &sr) > 1.0)
                p.scary_reason = sr;
        }

        // FEATURE-10: per-element resist-gap intel (independent of the scary amp; the
        // broader qw resistance-monster lists). Surfaced as a row chip + panel header.
        {
            string rg;
            if (_ap_resist_gap(m, &rg))
                p.resist_gap = rg;
        }

        // Sort key: most dangerous first. A lost/risky fight outranks a won one; uniques
        // float to the top; ties break on raw incoming DPR then proximity.
        const double vrank = !strcmp(p.verdict, "lose") ? 2000.0
                           : !strcmp(p.verdict, "risky") ? 1000.0 : 0.0;
        p.threat = vrank + (p.unique ? 5000.0 : 0.0)
                   + (_is_hand_caster(m->type) ? 1500.0 : 0.0)   // FEATURE-9
                   + (_is_los_danger(m->type) ? 600.0 : 0.0)     // FEATURE-12 (kill-first)
                   + (!p.scary_reason.empty() ? 800.0 : 0.0)     // FEATURE-9
                   + p.incoming_dpr + (10 - min(10, p.dist));
        mons.push_back(p);
    }
    sort(mons.begin(), mons.end(),
         [](const mon_proj &a, const mon_proj &b) { return a.threat > b.threat; });
    return mons;
}

static string _ap_monsters_json(const vector<mon_proj> &mons)
{
    auto jnum = [](double v){ return make_stringf("%.4g", v); };
    string j = "[";
    for (size_t i = 0; i < mons.size(); ++i)
    {
        const mon_proj &p = mons[i];
        if (i) j += ",";
        j += "{";
        j += "\"name\":" + _json_str(p.name) + ",";
        j += make_stringf("\"dist\":%d,\"hd\":%d,", p.dist, p.hd);
        j += "\"our_dpr\":" + jnum(p.our_dpr) + ",";
        j += "\"incoming_dpr\":" + jnum(p.incoming_dpr) + ",";
        j += make_stringf("\"turns_to_kill\":%d,", p.ttk);
        if (p.ttd < 0) j += "\"turns_to_die\":\"inf\",";
        else           j += make_stringf("\"turns_to_die\":%d,", p.ttd);
        j += "\"verdict\":" + _json_str(p.verdict) + ",";
        j += make_stringf("\"unique\":%s,\"ranged\":%s,\"faster\":%s,",
                          p.unique ? "true" : "false", p.ranged ? "true" : "false",
                          p.faster ? "true" : "false");        // FEATURE-14
        j += "\"flags\":" + _json_str(p.flags) + ",";
        j += "\"scary_reason\":" + _json_str(p.scary_reason) + ",";   // FEATURE-9
        j += "\"resist_gap\":" + _json_str(p.resist_gap);             // FEATURE-10
        j += "}";
    }
    j += "]";
    return j;
}

// FEATURE-5: the branch spawn table -- which monsters can SPAWN at the current
// branch:depth and their relative chance, sourced from the engine population
// tables (mon-pick.cc spawn_weights_at over the per-branch population_ arrays),
// NOT invented. Weight is the engine's depth-scaled rarity (rarity_at) normalized
// to a 0-100% selection probability -- exactly what pick_monster() would roll.
// Built only at handoff/Ctrl-D write time (like _ap_monsters_json). Capped to the
// top SPAWN_CAP rows; *truncated reports whether the cap clipped the list. Verdict
// is OMITTED: the FEATURE-4 fight model needs a live monster* (our_dpr/incoming_dpr
// read a real monster instance), and constructing a representative one per type is
// not cheap/side-effect-free here -- we expose engine hd as a cheap difficulty hint
// instead and leave the per-instance verdict to the monsters[] panel (live LOS).
static string _ap_spawns_json(bool *truncated, int *total)
{
    const level_id here = level_id::current();
    const vector<spawn_weight_entry> sp = spawn_weights_at(here);
    const size_t SPAWN_CAP = 40;
    if (total)     *total = (int) sp.size();
    if (truncated) *truncated = sp.size() > SPAWN_CAP;

    string j = "[";
    for (size_t i = 0; i < sp.size() && i < SPAWN_CAP; ++i)
    {
        const spawn_weight_entry &s = sp[i];
        if (i) j += ",";
        j += "{";
        j += "\"name\":" + _json_str(mons_type_name(s.mons, DESC_PLAIN)) + ",";
        j += make_stringf("\"rarity\":%d,", s.rarity);
        j += "\"weight\":" + make_stringf("%.1f", s.weight / 10.0) + ","; // per-mille -> %
        j += make_stringf("\"min_depth\":%d,\"max_depth\":%d,", s.minr, s.maxr);
        j += make_stringf("\"hd\":%d", mons_class_hit_dice(s.mons));
        j += "}";
    }
    j += "]";
    return j;
}

// ===========================================================================
// FEATURE-14 -- strategic recommendation + escape-feasibility + invis intel.
// All READ-ONLY advisory: the copilot does NOT act on any of it (the player drives
// branch choice / fleeing). Built only in the dump pass (handoff / Ctrl-D), so cost
// is irrelevant to pacing. (qw goals.lua goal_normal_next + ready_for_lair;
// move-flee.lua enemy_can_flee_attack; monsters.lua update_invis_monsters.)
// ===========================================================================

// A level we have marked fully-cleared (the autoexplore "Done exploring" set).
static bool _ap_lvl_cleared(branch_type br, int d)
{
    return s_cleared_levels.count(level_id(br, d)) > 0;
}
// Every existing depth lo..hi of a branch cleared (qw explored_level_range). A branch with
// brdepth 0 isn't generated/known yet -> not cleared.
static bool _ap_range_cleared(branch_type br, int lo, int hi)
{
    if (brdepth[br] <= 0)
        return false;
    hi = min(hi, (int) brdepth[br]);
    if (lo > hi)
        return false;
    for (int d = lo; d <= hi; ++d)
        if (!_ap_lvl_cleared(br, d))
            return false;
    return true;
}
static bool _ap_branch_fully_cleared(branch_type br)
{
    return brdepth[br] > 0 && _ap_range_cleared(br, 1, brdepth[br]);
}
// We know where this branch's entrance is (qw branch_found): discovered on the map or
// already entered.
static bool _ap_branch_found(branch_type br)
{
    return brdepth[br] > 0 && (branch_entered(br) || is_known_branch_id(br));
}

struct ap_lair_ready { bool verdict = false; vector<string> reasons; };
// qw ready_for_lair (goals.lua l.663-688): a god-based dive-readiness gate, plus a soft
// XL/"gear-ish" floor (the brief's XL gate -- a barely-levelled char shouldn't dive Lair
// even with a dive-ready god). Reasons explain each clause for the dashboard.
static ap_lair_ready _ap_ready_for_lair()
{
    ap_lair_ready r;
    const god_type g = you.religion;
    bool god_ok = false;
    if (g == GOD_NO_GOD)
        r.reasons.push_back("no god yet (pick one first)");
    else
    {
        switch (g)
        {
        case GOD_TROG: case GOD_OKAWARU: case GOD_CHEIBRIADOS:
        case GOD_SHINING_ONE: case GOD_LUGONU: case GOD_USKAYAW:
        case GOD_XOM: case GOD_ZIN: case GOD_QAZLAL: case GOD_IGNIS:
            god_ok = true;
            r.reasons.push_back(god_name(g) + " ready to dive");
            break;
        case GOD_BEOGH: case GOD_MAKHLEB: case GOD_YREDELEMNUL:
            god_ok = piety_rank() >= 4;
            r.reasons.push_back(make_stringf("%s piety %s 4",
                god_name(g).c_str(), god_ok ? ">=" : "<"));
            break;
        case GOD_RU: case GOD_ELYVILON:
            god_ok = piety_rank() >= 3;
            r.reasons.push_back(make_stringf("%s piety %s 3",
                god_name(g).c_str(), god_ok ? ">=" : "<"));
            break;
        case GOD_HEPLIAKLQANA:
            god_ok = piety_rank() >= 2;
            r.reasons.push_back(make_stringf("%s piety %s 2",
                god_name(g).c_str(), god_ok ? ">=" : "<"));
            break;
        default:
            r.reasons.push_back(god_name(g) + ": no early-dive gate");
            break;
        }
    }
    const bool xl_ok = you.experience_level >= 7;
    r.reasons.push_back(make_stringf("XL %d %s", you.experience_level,
                                     xl_ok ? "ok" : "(<7, build up first)"));
    r.verdict = god_ok && xl_ok;
    return r;
}

// FEATURE-14 (qw goal_normal_next l.4-133): the strategic next-destination ladder, built
// from data we already track (cleared-levels set, branch discovery, XL, god/piety). Purely
// advisory -- emitted to the state.json "plan" key + dashboard Plan panel; the copilot
// never routes on it. Degrades gracefully for branches we have not seen (found=false).
static string _ap_plan_json()
{
    const branch_type D = BRANCH_DUNGEON, LAIR = BRANCH_LAIR, ORC = BRANCH_ORC;
    const level_id here = level_id::current();

    const bool d_1_11    = _ap_range_cleared(D, 1, 11);
    const bool d_all     = _ap_branch_fully_cleared(D);
    const bool lair_found = _ap_branch_found(LAIR);
    const bool lair_done  = _ap_branch_fully_cleared(LAIR);
    const bool orc_found  = _ap_branch_found(ORC);
    const bool orc_done   = _ap_branch_fully_cleared(ORC);
    const ap_lair_ready lr = _ap_ready_for_lair();

    // Lair sub-branches (qw lair_branch_order) -- first found-and-unfinished one.
    static const branch_type LB[] =
        { BRANCH_SWAMP, BRANCH_SNAKE, BRANCH_SHOALS, BRANCH_SPIDER };
    bool lairbr_found = false, lairbr_done = true;
    branch_type lairbr_next = NUM_BRANCHES;
    for (branch_type b : LB)
    {
        if (_ap_branch_found(b))
        {
            lairbr_found = true;
            if (!_ap_branch_fully_cleared(b))
            {
                lairbr_done = false;
                if (lairbr_next == NUM_BRANCHES) lairbr_next = b;
            }
        }
        else
            lairbr_done = false;     // an undiscovered Lair branch isn't done
    }
    const bool vaults_found = _ap_branch_found(BRANCH_VAULTS);
    const bool vaults_done  = _ap_branch_fully_cleared(BRANCH_VAULTS);
    const bool depths_found = _ap_branch_found(BRANCH_DEPTHS);
    const bool depths_done  = _ap_branch_fully_cleared(BRANCH_DEPTHS);

    // Recommended next destination, mirroring qw's ladder but tolerant of unknown branches.
    string next, why;
    if (!d_1_11)
    {
        if (lair_found && !lair_done && lr.verdict)
            { next = "Lair:1"; why = "you out-level D and Lair is found -- dive Lair now"; }
        else if (lair_found && !lair_done)
            { next = "explore D (deeper)";
              why = "Lair found but not dive-ready yet -- build up in D"; }
        else
            { next = "explore D (deeper)";
              why = "clear D:1-11 (Lair entrance not found yet)"; }
    }
    else if (lair_found && !lair_done)
        { next = "Lair:1"; why = "D:1-11 cleared -- clear the Lair"; }
    else if (!lair_found && !d_all)
        { next = "explore D (find Lair)";
          why = "D:1-11 done but no Lair entrance seen -- keep exploring D"; }
    else if (!d_all)
    {
        if (orc_found && !orc_done)
            { next = "Orc:1"; why = "do Orc before deeper D"; }
        else
            { next = "D (deeper)"; why = "continue clearing the Dungeon"; }
    }
    else if (orc_found && !orc_done)
        { next = "Orc:1"; why = "Orc not yet cleared"; }
    else if (lairbr_found && !lairbr_done && lairbr_next != NUM_BRANCHES)
        { next = string(branches[lairbr_next].abbrevname) + ":1";
          why = "main branches done -- take a Lair sub-branch rune"; }
    else if (vaults_found && !vaults_done)
        { next = "Vaults:1"; why = "head into early Vaults"; }
    else if (depths_found && !depths_done)
        { next = "Depths:1"; why = "head into the Depths"; }
    else
        { next = "explore deeper / Vaults rune / Zot";
          why = "no nearer milestone left to recommend from what we've seen"; }

    auto jbool = [](bool b){ return b ? "true" : "false"; };
    string j = "{";
    j += "\"next\":" + _json_str(next) + ",";
    j += "\"why\":" + _json_str(why) + ",";
    j += "\"current\":{\"place\":" + _json_str(here.describe()) + ",";
    j += string("\"cleared\":") + jbool(s_cleared_levels.count(here) > 0) + "},";
    // ready_for_lair verdict + reasons.
    j += "\"ready_for_lair\":{";
    j += string("\"verdict\":") + jbool(lr.verdict) + ",\"reasons\":[";
    for (size_t i = 0; i < lr.reasons.size(); ++i)
        { if (i) j += ","; j += _json_str(lr.reasons[i]); }
    j += "]},";
    // ladder: ordered milestones with done + found flags (found omitted -> always true for
    // the D ranges). known=false marks a branch we have not discovered (dashboard "unknown").
    j += "\"ladder\":[";
    struct le { const char *dest; bool done; bool found; bool needs_find; };
    const le ladder[] = {
        { "D:1-11",         d_1_11,      true,         false },
        { "Lair",           lair_done,   lair_found,   true  },
        { "D:12+",          d_all,       true,         false },
        { "Orc",            orc_done,    orc_found,    true  },
        { "Lair branch",    lairbr_done, lairbr_found, true  },
        { "Vaults",         vaults_done, vaults_found, true  },
        { "Depths",         depths_done, depths_found, true  },
    };
    for (size_t i = 0; i < ARRAYSZ(ladder); ++i)
    {
        const le &e = ladder[i];
        if (i) j += ",";
        j += "{\"dest\":" + _json_str(e.dest) + ",";
        j += string("\"done\":") + jbool(e.done) + ",";
        j += string("\"found\":") + jbool(e.found) + ",";
        j += string("\"known\":") + jbool(!e.needs_find || e.found) + "}";
    }
    j += "]";
    j += "}";
    return j;
}

// FEATURE-14 (qw move-flee.lua enemy_can_flee_attack l.116-146): escape feasibility -- can
// we reach the nearest reachable up-stair / branch-exit before the FASTEST LOS pursuer
// catches us? Uses the engine travel flood for the stair distance and qw's distance-gain
// math (over the flee path the pursuer closes stair_dist·(our_delay − its_delay)/its_delay;
// if that's still less than the current gap we make it). Advisory only.
static string _ap_escape_json()
{
    fill_travel_point_distance(you.pos());
    int stair_dist = -1;
    for (rectangle_iterator ri(1); ri; ++ri)
    {
        const coord_def p = *ri;
        if (!env.map_knowledge(p).known()
            || !_is_up_or_exit(env.map_knowledge(p).feat()))
        {
            continue;
        }
        if (p == you.pos())                            // standing on a stair already
            { stair_dist = 0; break; }
        const int td = travel_point_distance[p.x][p.y];
        if (td <= 0)
            continue;                       // unreachable (0) / sentinel -- not pathable
        if (stair_dist < 0 || td < stair_dist)
            stair_dist = td;
    }
    const bool have_stair = stair_dist >= 0;

    // The fastest LOS pursuer (smallest move delay).
    const double pdelay = _player_move_delay();
    monster *fast = nullptr;
    double fast_delay = 1e9;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE
            || _ap_harmless(m))
        {
            continue;
        }
        const double md = _mon_move_delay(m);
        if (md < fast_delay) { fast_delay = md; fast = m; }
    }

    bool reachable;
    if (!fast)              reachable = true;          // nothing chasing -> trivially safe
    else if (!have_stair)   reachable = false;         // pursued with nowhere to run
    else
    {
        const int gap = grid_distance(you.pos(), fast->pos())
                        - (_ranged_threat(fast) ? 4 : 0);
        const double closed = stair_dist * (pdelay - fast_delay) / fast_delay;
        reachable = closed < gap;                      // pursuer doesn't close first
    }

    string j = "{";
    j += string("\"stairs_reachable\":") + (reachable ? "true" : "false") + ",";
    if (have_stair) j += make_stringf("\"nearest_upstair_dist\":%d,", stair_dist);
    else            j += "\"nearest_upstair_dist\":null,";
    j += "\"fastest_pursuer\":";
    if (fast)
    {
        j += "{\"name\":" + _json_str(fast->name(DESC_PLAIN)) + ",";
        j += string("\"faster\":") + (_mon_faster_than_us(fast) ? "true" : "false") + ",";
        j += make_stringf("\"move_delay\":%.4g", fast_delay);
        j += "}";
    }
    else
        j += "null";
    j += "}";
    return j;
}

// FEATURE-14 (qw monsters.lua update_invis_monsters l.243-297): the nearest cell where the
// engine has SENSED an invisible hostile we cannot see (MAP_INVISIBLE_MONSTER -- the same
// signal the AP_HANDOFF_INVIS trigger uses). Returns false if none. Used to tell the player
// which way to swing at an invis handoff.
static bool _ap_nearest_invis(coord_def *out)
{
    coord_def best;
    int bd = INT_MAX;
    for (monster_near_iterator mi(you.pos(), LOS_NO_TRANS); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || m->attitude != ATT_HOSTILE || _ap_harmless(m))
            continue;
        if (!m->visible_to(&you)
            && (env.map_knowledge(m->pos()).flags & MAP_INVISIBLE_MONSTER))
        {
            const int d = grid_distance(you.pos(), m->pos());
            if (d < bd) { bd = d; best = m->pos(); }
        }
    }
    if (bd == INT_MAX)
        return false;
    if (out) *out = best;
    return true;
}
// The invis-intel JSON for the handoff payload: last-sensed direction + distance + a
// "likely Sigmund" guess (qw heuristic: XL<10 on early D -- the classic invis-ish unique
// the player should expect). sensed=false (other fields null) when nothing is sensed.
static string _ap_invis_json()
{
    coord_def cell;
    const bool sensed = _ap_nearest_invis(&cell);
    string j = "{";
    j += string("\"sensed\":") + (sensed ? "true" : "false");
    if (sensed)
    {
        const coord_def delta = cell - you.pos();
        const int dist = grid_distance(you.pos(), cell);
        const level_id here = level_id::current();
        const bool sigmund = you.experience_level < 10
                             && here.branch == BRANCH_DUNGEON && here.depth <= 8;
        j += ",\"dir\":" + _json_str(_dir_label(delta)) + ",";
        j += make_stringf("\"dist\":%d,", dist);
        j += string("\"likely_sigmund\":") + (sigmund ? "true" : "false");
    }
    j += "}";
    return j;
}

// R2: the out-of-LOS monster-memory key -- what we remember but cannot see. `here` =
// out-of-sight remembered hostiles on the CURRENT level (newest-first, cap 20; the
// visibly-present ones are the monsters[] panel's job); `elsewhere` = per-level counts
// of remembered hostiles on OTHER levels (e.g. "8 left below" mid stair-lure).
static string _ap_memory_json()
{
    const level_id here = level_id::current();
    vector<const mon_mem *> rows;
    map<string, int> elsewhere;
    for (const auto &kv : s_mon_mem)
    {
        const mon_mem &e = kv.second;
        if (e.level == here)
        {
            if (!_mem_visible_now(e))
                rows.push_back(&e);
        }
        else
            elsewhere[e.level.describe()]++;
    }
    sort(rows.begin(), rows.end(), [](const mon_mem *a, const mon_mem *b)
         { return a->last_seen_turn > b->last_seen_turn; });
    if (rows.size() > 20)
        rows.resize(20);
    string j = "{";
    j += make_stringf("\"enabled\":%s,", _mem_on() ? "true" : "false");
    j += make_stringf("\"window\":%d,", _mem_window());
    j += "\"here\":[";
    for (size_t i = 0; i < rows.size(); ++i)
    {
        const mon_mem &e = *rows[i];
        if (i) j += ",";
        j += "{";
        j += "\"name\":" + _json_str(e.name) + ",";
        j += make_stringf("\"ago\":%d,", you.num_turns - e.last_seen_turn);
        j += make_stringf("\"dist\":%d,", grid_distance(you.pos(), e.last_pos));
        j += make_stringf("\"hd\":%d,", e.hd);
        j += make_stringf("\"incoming_dpr\":%.3g,", e.incoming_dpr);
        j += make_stringf("\"unique\":%s,\"caster\":%s,\"nasty\":%s,\"ranged\":%s",
                          e.unique ? "true" : "false", e.caster ? "true" : "false",
                          e.nasty  ? "true" : "false", e.ranged ? "true" : "false");
        j += "}";
    }
    j += "],";
    j += "\"lure_cycle\":{";
    j += make_stringf("\"active\":%s", s_lure_cycle.active ? "true" : "false");
    if (s_lure_cycle.active)
    {
        j += ",\"below\":" + _json_str(s_lure_cycle.below.describe());
        j += make_stringf(",\"rounds\":%d,\"remaining\":%d", s_lure_cycle.rounds,
                          _mem_count_near(s_lure_cycle.below, s_lure_cycle.below_stair, 12));
    }
    j += "},";
    j += "\"elsewhere\":[";
    bool first = true;
    for (const auto &kv : elsewhere)
    {
        if (!first) j += ",";
        first = false;
        j += "{\"level\":" + _json_str(kv.first)
           + make_stringf(",\"count\":%d}", kv.second);
    }
    j += "]}";
    return j;
}

// FEATURE-2: serialize ONE structured state.json (the dashboard data document) into
// CRAWL_AP_DEBUG_DIR, ATOMICALLY (tmp + rename, so a poller never reads a torn file).
// One top-level key per dashboard panel; numbers/marks are the SAME ones the text
// projection table (s_dom_json, filled by _render_domain) prints. Hand-rolled JSON
// (no deps); every string runs through _json_str. Written only on handoff / Ctrl-D /
// Ctrl-V / AP_DUMP_EVERY -- never per turn -- so its cost is irrelevant to pacing.
static void _ap_write_handoff_state(const string &reason, const string &trigger)
{
    const char *dbg_env = getenv("CRAWL_AP_DEBUG_DIR");
    string dir = dbg_env ? dbg_env : "../../util/ap_tests/.debug";
    if (!check_mkdir("Autopilot debug directory", &dir, true))
        return;                                   // dir now has a trailing separator

    const level_id here = level_id::current();
    const int hp_pct = you.hp_max > 0 ? (you.hp * 100) / you.hp_max : 0;
    const danger_info d = _danger_summary();
    // FEATURE-6: the metric label for the projection section (was the single-archetype
    // "yardstick"; now the spawn-weighted whole-level metric at the deepest depth reached).
    const spawn_pop &P = _spawn_population();
    const string metric = make_stringf("spawn-weighted vs %s (%d spawns)",
                                       P.place.c_str(), (int) P.mons.size());
    auto jnum = [](double v){ return make_stringf("%.4g", v); };

    // Collect the live signals ONCE so every key (and the FEATURE-10 advisory) reads the
    // SAME data -- the fight projection over LOS hostiles, the escape-kit counts, and the
    // set of triggers still blocking resume. No second scan / no drift between panels.
    const vector<mon_proj> mons     = _ap_collect_monsters();
    const ap_kit           kit      = _ap_collect_kit();
    vector<ap_danger>      blocking;
    _ap_danger_all(blocking);
    // QA-7: the trigger code of THIS handoff -- prefer the structured code carried from
    // the trigger site; fall back to classifying the prose only if none was set.
    const string trig = !trigger.empty() ? trigger : _handoff_trigger(reason);
    // QA-1: the stuck/no-progress trigger (AP_HANDOFF_STUCK) lives in _decide()'s watchdog,
    // NOT in _ap_danger_all (it needs per-level no-progress state the read-only re-eval
    // can't reconstruct). So at a STUCK handoff `blocking` is empty -> resume would falsely
    // read safe=true. Inject it here so resume.safe=false + still_blocking=[the stuck
    // reason] at the handoff moment (matching FEATURE-8: "at a handoff still_blocking
    // contains the trigger that fired"). A later clean Ctrl-D refresh carries no trigger,
    // so resume correctly flips green once the player has made progress.
    // FEATURE-3: AP_HANDOFF_CONSUMABLE (the bot WOULD have self-used a consumable/escape/buff)
    // and AP_HANDOFF_FELL (an uninitiated level change) are likewise NOT re-derivable read-only
    // by _ap_danger_all -- the consumable decision depends on transient policy state, the fall
    // already happened. So, exactly like STUCK, inject the carried trigger into still_blocking
    // at the handoff moment (resume.safe=false there); a later clean Ctrl-D re-eval carries no
    // trigger, so resume flips green once the player has resolved it.
    if (trig == "AP_HANDOFF_STUCK" || trig == "AP_HANDOFF_CONSUMABLE"
        || trig == "AP_HANDOFF_FELL")
    {
        bool present = false;
        for (const ap_danger &b : blocking)
            if (b.code == trig) { present = true; break; }
        if (!present)
            blocking.push_back({trig,
                reason.empty() ? trig : reason});
    }

    string j = "{";

    // -- meta -- (QA-6: `ts` dropped -- it was just you.num_turns again, not a wall-clock
    // timestamp, and was shown twice on the dashboard. `turn` is the single source.)
    j += "\"meta\":{";
    j += "\"place\":" + _json_str(here.describe()) + ",";
    j += make_stringf("\"turn\":%d,", you.num_turns);
    j += make_stringf("\"seed\":%llu,", (unsigned long long) crawl_state.seed);
    j += make_stringf("\"hp\":%d,\"mhp\":%d,\"hp_pct\":%d", you.hp, you.hp_max, hp_pct);
    j += "},";

    // -- handoff --
    j += "\"handoff\":{";
    j += make_stringf("\"active\":%s,", s_active ? "true" : "false");
    j += "\"reason\":" + _json_str(reason) + ",";
    j += "\"trigger\":" + _json_str(trig) + ",";
    j += "\"status_flags\":{";
    j += make_stringf("\"mesmerised\":%s,", you.beheld() ? "true" : "false");
    j += make_stringf("\"confused\":%s,",   you.confused() ? "true" : "false");
    j += make_stringf("\"paralysed\":%s,",  you.paralysed() ? "true" : "false");
    j += make_stringf("\"petrifying\":%s,", (you.petrifying() || you.petrified()) ? "true" : "false");
    j += make_stringf("\"berserk\":%s,",    you.berserk() ? "true" : "false");
    j += make_stringf("\"slowed\":%s,",     you.duration[DUR_SLOW] ? "true" : "false");
    j += make_stringf("\"poisoned\":%s,",   get_player_poisoning() > 0 ? "true" : "false");
    // FEATURE-10: the engine projections the poison/corrosion handoff thresholds read --
    // poison_survival() = HP we'd be left with after all queued poison; corrosion amount.
    j += make_stringf("\"poison_survival\":%d,", poison_survival());
    j += make_stringf("\"poison_margin\":%d,", _ap_poison_margin());
    j += make_stringf("\"corrosion\":%d,", you.corrosion_amount());
    // FEATURE-13: the pure-downside debuff the rest policy would wait off when safe (or ""
    // / null when none or AP_REST_STATUS is off) -- mirrors the "rest: clearing <status>" why.
    {
        const char *cd = _clearable_debuff_name();
        j += "\"clearing_debuff\":" + _json_str(cd ? cd : "") + ",";
    }
    j += "\"code\":" + _json_str(_status_flags());
    j += "},";
    j += "\"threats_summary\":{";
    j += make_stringf("\"n\":%d,\"adjacent\":%d,\"nearest\":%d,"
                      "\"max_threat\":%d,\"sum_threat\":%d,",
                      d.n, d.adjacent, d.nearest, d.max_threat, d.sum_threat);
    j += "\"nearest_list\":" + d.list;   // d.list is already a JSON array of strings
    j += "}";
    // FEATURE-14: invis intel -- last-sensed invisible-hostile direction/distance + a
    // "likely Sigmund" guess, for the AP_HANDOFF_INVIS pause (sensed=false when none).
    j += ",\"invis\":" + _ap_invis_json();
    j += "},";

    // -- resume (FEATURE-8): a fresh "safe to resume?" read on EVERY dump (handoff AND
    // Ctrl-D). Re-evaluates every enabled AP_HANDOFF_* trigger read-only via
    // _ap_danger_all -- safe==true iff no trigger is currently active. At a handoff
    // moment safe is false and still_blocking contains the trigger that fired; after the
    // player clears the threat and presses Ctrl-D, a clean re-eval yields safe==true. --
    {
        j += "\"resume\":{";
        j += make_stringf("\"safe\":%s,", blocking.empty() ? "true" : "false");
        j += "\"still_blocking\":[";
        for (size_t i = 0; i < blocking.size(); ++i)
        {
            if (i) j += ",";
            j += _json_str(blocking[i].text);
        }
        j += "],";
        j += make_stringf("\"evaluated_at_turn\":%d", you.num_turns);
        j += "},";
    }

    // -- plan (FEATURE-14): the strategic next-destination recommendation (qw goal ladder
    // + ready-for-lair verdict). Purely advisory -- the player drives branch choice. --
    j += "\"plan\":" + _ap_plan_json() + ",";

    // -- escape (FEATURE-14): flee feasibility -- can we reach the nearest up-stair before
    // the fastest LOS pursuer catches us (qw enemy_can_flee_attack distance-gain). --
    j += "\"escape\":" + _ap_escape_json() + ",";

    // -- memory (R2): remembered-but-out-of-sight hostiles ("seen N turns ago") on this
    // level + per-level counts elsewhere (the stair-lure "8 left below" ledger). --
    j += "\"memory\":" + _ap_memory_json() + ",";

    // -- decision (FEATURE-7): the copilot's current/last decision as structured fields --
    // policy that fired, its human-readable reason (g_ap_why), the resolved command, and
    // the turn it was reached. This REPLACES the old verbatim latest_txt dump the dashboard
    // used to parse: panel 1 now reads these typed fields instead of scraping the text. --
    {
        const command_type dcmd = g_ap_last.valid ? g_ap_last.command : CMD_NO_CMD;
        // Truthful label for the synthetic dispatch values (mirrors the latest.txt dump).
        string dcmdname;
        if (dcmd == CMD_NEXT_CMD)      dcmdname = "CMD_NEXT_CMD (policy acted directly)";
        else if (dcmd == CMD_NO_CMD)   dcmdname = "CMD_NO_CMD";
        else
        {
            const string n = command_to_name(dcmd);
            dcmdname = (n.empty() || n == "CMD_NO_CMD") ? make_stringf("cmd#%d", (int) dcmd) : n;
        }
        j += "\"decision\":{";
        j += make_stringf("\"valid\":%s,", g_ap_last.valid ? "true" : "false");
        j += "\"policy\":" + _json_str(g_ap_last.valid ? g_ap_last.pol : "") + ",";
        j += "\"why\":" + _json_str(g_ap_last.why) + ",";
        j += "\"command\":" + _json_str(dcmdname) + ",";
        j += make_stringf("\"turn\":%d", g_ap_last.valid ? g_ap_last.turn : you.num_turns);
        j += "},";
    }

    // -- projection (structured benefit-projection tables, same numbers as the text dump) --
    j += "\"projection\":[";
    for (int di = 0; di < AP_NDOM; ++di)
    {
        const dom_json &dj = s_dom_json[di];
        if (di) j += ",";
        j += "{";
        j += "\"domain\":" + _json_str(dj.domain) + ",";
        j += "\"kind\":" + _json_str(dj.kind) + ",";
        j += "\"metric\":" + _json_str(metric) + ",";
        j += "\"columns\":[\"name\",\"loc\",\"dieR\",\"killR\",\"score\",\"mark\",\"ego_note\",\"worn\",\"ided\"],";
        j += "\"rows\":[";
        for (size_t i = 0; i < dj.rows.size(); ++i)
        {
            const dom_row &r = dj.rows[i];
            if (i) j += ",";
            j += "{";
            j += "\"name\":" + _json_str(r.name) + ",";
            j += "\"loc\":" + _json_str(r.loc) + ",";
            j += "\"dieR\":" + jnum(r.dieR) + ",";
            j += "\"killR\":" + jnum(r.killR) + ",";
            j += "\"score\":" + jnum(r.score) + ",";
            j += "\"mark\":" + _json_str(r.mark) + ",";
            j += "\"ego_note\":" + _json_str(r.ego_note) + ",";
            j += make_stringf("\"worn\":%s,\"ided\":%s",
                              r.worn ? "true" : "false", r.ided ? "true" : "false");
            j += "}";
        }
        j += "]}";
    }
    j += "],";

    // -- monsters (FEATURE-4): per-hostile fight projection, most-dangerous-first --
    j += "\"monsters\":" + _ap_monsters_json(mons) + ",";
    // -- monsters_meta (FEATURE-6): the LOS-AGGREGATE counters -- "how do I stand vs what is
    // in front of me NOW", alongside the per-monster rows. killR = total turns-to-clear-ALL
    // (Σ per-monster clear_rounds -- we fight them down one cleave-cluster at a time, so the
    // honest aggregate is the sum); dieR = turns-to-die vs the COMBINED incoming DPR (they
    // all hit us at once, so Σ incoming_dpr is the honest denominator). incoming_dpr/our_dpr
    // are the summed totals the two derive from. Empty LOS -> count 0, killR 0, dieR "inf". --
    {
        double agg_clear = 0.0, agg_inc = 0.0, agg_our = 0.0;
        // FEATURE-10: distinct under-resisted elements across LOS hostiles (de-duped, in
        // first-seen order) -> drives the panel-4 "⚠ unresisted <elem> in LOS" header.
        vector<string> gaps;
        for (const mon_proj &m : mons)
        {
            agg_clear += m.clear_rounds;
            agg_inc   += m.incoming_dpr;
            agg_our   += m.our_dpr;
            if (!m.resist_gap.empty()
                && find(gaps.begin(), gaps.end(), m.resist_gap) == gaps.end())
            {
                gaps.push_back(m.resist_gap);
            }
        }
        j += "\"monsters_meta\":{";
        j += make_stringf("\"count\":%d,", (int) mons.size());
        j += "\"killR\":" + jnum(agg_clear) + ",";
        if (agg_inc > 0.01) j += "\"dieR\":" + jnum(you.hp / agg_inc) + ",";
        else                j += "\"dieR\":\"inf\",";
        j += "\"total_incoming_dpr\":" + jnum(agg_inc) + ",";
        j += "\"total_our_dpr\":" + jnum(agg_our) + ",";
        // FEATURE-12: simultaneous-attacker geometry -- how many LOS hostiles can melee us
        // HERE vs at the best reachable adjacent tile (and which direction it lies in). The
        // number the dashboard shows to justify a reposition / handoff.
        {
            coord_def bestdir(0, 0);
            const int att_here = mons.empty() ? 0 : _max_attackers_at(you.pos());
            const int att_best = mons.empty() ? 0 : _best_attackers_nearby(&bestdir);
            j += make_stringf("\"attackers_here\":%d,", att_here);
            j += make_stringf("\"attackers_best_nearby\":%d,", att_best);
            j += "\"attackers_best_dir\":" + _json_str(_dir_label(bestdir)) + ",";
        }
        j += "\"resist_gaps\":[";
        for (size_t i = 0; i < gaps.size(); ++i)
        {
            if (i) j += ",";
            j += _json_str(gaps[i]);
        }
        j += "]";
        j += "},";
    }
    // -- spawns (FEATURE-5): branch spawn table from the engine population tables --
    bool spawns_trunc = false; int spawns_total = 0;
    j += "\"spawns\":" + _ap_spawns_json(&spawns_trunc, &spawns_total) + ",";
    j += "\"spawns_meta\":{";
    j += make_stringf("\"truncated\":%s,\"total\":%d,\"cap\":40,",
                      spawns_trunc ? "true" : "false", spawns_total);
    j += "\"weighting\":" + _json_str("engine rarity_at depth-scaled, normalized to % of level total") + ",";
    j += "\"verdict_included\":false";
    j += "},";

    // -- history (FEATURE-7): session timeline of every handoff, NEWEST-FIRST. The
    // current/last handoff is also in the "handoff" key above; this is the running log,
    // mirrored into you.props so it survives a save/reload (see _persist_ap_state). --
    j += "\"history\":[";
    for (size_t i = 0; i < s_handoff_history.size(); ++i)
    {
        const handoff_record &r = s_handoff_history[s_handoff_history.size() - 1 - i];
        if (i) j += ",";
        j += "{";
        j += make_stringf("\"turn\":%d,", r.turn);
        j += "\"place\":" + _json_str(r.place) + ",";
        j += "\"reason\":" + _json_str(r.reason) + ",";
        j += "\"trigger\":" + _json_str(r.trigger) + ",";
        j += make_stringf("\"hp\":%d,\"mhp\":%d,\"hp_pct\":%d,", r.hp, r.mhp, r.hp_pct);
        j += "\"top_threat\":" + _json_str(r.top_threat);
        j += "}";
    }
    j += "],";

    // -- kit (FEATURE-9): escape-kit / consumables summary -- the survival resources the
    // player has to respond with, with a readiness summary (escape_options / heal_options
    // / has_emergency). Drives the dashboard "Escape kit" panel. --
    j += "\"kit\":" + _ap_kit_json(kit) + ",";

    // -- raw: the debug panel (config knobs in effect + nav-memory + current decision) --
    j += "\"raw\":{";
    j += "\"config\":{";
    {
        static const char *KNOBS[] = {
            "AP_HANDOFF_UNIQUE", "AP_HANDOFF_HP_PCT", "AP_HANDOFF_THREAT",
            "AP_HANDOFF_NASTY", "AP_HANDOFF_STATUS", "AP_HANDOFF_STUCK",
            "AP_HANDOFF_CONSUMABLE", "AP_HANDOFF_FELL", "AP_HANDOFF_INVIS",
            "AP_HANDOFF_CASTER", "AP_STRICT_EXPLORED", "AP_STUCK_HATCH",
            "AP_W_SURVIVE", "AP_W_KILL", "AP_W_RESIST",
            "AP_NO_ARMOR_PROJ", "AP_NO_AUTO_SKILLS", "AP_DUMP_EVERY",
            "CRAWL_AP_DEBUG_DIR", "CRAWL_AUTOPILOT_DELAY",
        };
        bool first = true;
        for (const char *k : KNOBS)
        {
            const char *v = getenv(k);
            if (!first) j += ",";
            first = false;
            j += _json_str(k) + ":" + (v ? _json_str(v) : "null");
        }
    }
    // FEATURE-2: the LIVE per-decision delay (ms) -- adjustable at runtime with +/-, so
    // this reflects NOW, not just the CRAWL_AUTOPILOT_DELAY env source above.
    j += make_stringf(",\"delay_ms\":%d", _delay_ms());
    j += "},";
    j += "\"nav\":{";
    j += make_stringf("\"cleared_count\":%d,", (int) s_cleared_levels.size());
    j += make_stringf("\"avoid_count\":%d,", (int) s_avoid_down.size());
    j += "\"subbranch\":" + _json_str(_ser_lp(s_subbranch)) + ",";
    j += "\"lair_pos\":" + _json_str(_ser_lp(s_lair_pos)) + ",";
    j += make_stringf("\"temple_done\":%s,", s_temple_done ? "true" : "false");
    // FEATURE-15: rigorous-explored state of the CURRENT level. strict_explored = does the
    // level pass qw's all-stairs-seen-and-reachable invariant right now; clear_label = how it
    // was finally accepted ("strict" / "budget-accepted: <gap>"), empty until cleared.
    {
        string sw;
        const bool sx = _ap_strict_explored(&sw);
        const level_id cur = level_id::current();
        const string lbl = s_clear_label.count(cur) ? s_clear_label[cur] : "";
        j += make_stringf("\"strict_explored\":%s,", sx ? "true" : "false");
        j += "\"strict_gap\":" + _json_str(sx ? "" : sw) + ",";
        j += "\"clear_label\":" + _json_str(lbl);
    }
    j += "}";                 // close nav (FEATURE-7: raw.decision moved to top-level "decision")
    j += "}";                 // close raw (the last top-level key)

    j += "}\n";

    // Atomic replace: write a temp then rename so a polling reader never sees a torn file.
    const string out = dir + "state.json";
    const string tmp = out + ".tmp";
    if (FILE *f = fopen(tmp.c_str(), "w"))
    {
        fputs(j.c_str(), f);
        fclose(f);
        rename(tmp.c_str(), out.c_str());
    }
}

// Snapshot the whole game + autopilot nav-memory aside (immutable copy), so an
// exact situation can be replayed by hand after a logic change. Resume a throwaway
// copy via util/ap_tests/play_snapshot.sh. Default dir ../../util/ap_tests/.snapshots.
void autopilot_snapshot()
{
    if (!you.on_current_level || !you.save)
    {
        if (crawl_state.io_inited)
            mpr("autopilot: no live game to snapshot.");
        return;
    }
    _persist_ap_state();        // mirror nav-memory into you.props (rides in the save)
    save_game_state();          // commit the save package to disk WITHOUT exiting
    const string src = you.save->get_filename();      // the committed .cs package
    if (src.empty() || !file_exists(src))
    {
        if (crawl_state.io_inited)
            mpr("autopilot: snapshot failed (no save file).");
        return;
    }
    const string fname = src.substr(src.find_last_of("/\\") + 1);  // e.g. "s1.cs"

    const char *snap_env = getenv("CRAWL_AP_SNAP_DIR");
    const string base = snap_env ? snap_env : "../../util/ap_tests/.snapshots";
    // A readable, NEVER-overwritten label: seed<seed>_<place>_t<turn>[_N] (seed FIRST so
    // snapshots group by seed: seed-depth-turn).
    string place = level_id::current().describe();  // e.g. "D:4"
    for (char &c : place) if (c == ':' || c == ' ') c = '-';
    string label = make_stringf("seed%llu_%s_t%d",
                       (unsigned long long) crawl_state.seed, place.c_str(), you.num_turns);
    string snapdir = base + "/" + label;
    for (int n = 2; dir_exists(snapdir); ++n)        // collision -> suffix, never clobber
        snapdir = base + "/" + label + make_stringf("_%d", n);

    string savedir = snapdir + "/saves";
    if (!check_mkdir("Autopilot snapshot directory", &savedir, true))
    {
        if (crawl_state.io_inited)
            mpr("autopilot: snapshot failed (mkdir).");
        return;
    }
    const string dst = savedir + fname;              // savedir has a trailing sep
    bool ok = false;
    if (FILE *in = fopen(src.c_str(), "rb"))
    {
        if (FILE *out = fopen(dst.c_str(), "wb"))
        {
            char buf[65536];
            size_t r;
            ok = true;
            while ((r = fread(buf, 1, sizeof buf, in)) > 0)
                if (fwrite(buf, 1, r, out) != r) { ok = false; break; }
            fclose(out);
        }
        fclose(in);
    }
    if (crawl_state.io_inited)
    {
        if (ok)
            mprf(MSGCH_PLAIN, "autopilot: snapshot saved -> %s", snapdir.c_str());
        else
            mpr("autopilot: snapshot copy failed.");
    }
}

static command_type _decide();

// FEATURE-7: the single most-dangerous hostile in LOS (highest threat, tie -> nearest)
// for the handoff-history "top_threat" field. Reuses the same harmless filter + threat
// metric as _danger_summary. Empty when nothing hostile is in view.
static string _ap_top_threat()
{
    string best; int best_thr = -1, best_dist = 99;
    for (monster_near_iterator mi(&you); mi; ++mi)
    {
        monster *m = *mi;
        if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE || _ap_harmless(m))
            continue;
        const int dist = grid_distance(you.pos(), m->pos());
        const int thr  = (int) mons_threat_level(*m, false);
        if (thr > best_thr || (thr == best_thr && dist < best_dist))
        {
            best_thr = thr; best_dist = dist;
            best = m->name(DESC_PLAIN, true);
        }
    }
    return best;
}

// FEATURE-7: append one record to the session handoff-history at each handoff, then
// persist (the per-turn _persist_ap_state stops once s_active=false, so mirror NOW so
// the timeline rides into the save). Capped to the last AP_HISTORY_CAP records.
static void _ap_history_push(const string &reason, const string &trigger)
{
    handoff_record r;
    r.turn       = you.num_turns;
    r.place      = level_id::current().describe();
    r.reason     = reason;
    // QA-7: prefer the structured trigger code carried from the trigger site; fall back
    // to classifying the prose only if none was provided.
    r.trigger    = !trigger.empty() ? trigger : _handoff_trigger(reason);
    r.hp         = you.hp;
    r.mhp        = you.hp_max;
    r.hp_pct     = you.hp_max > 0 ? (you.hp * 100) / you.hp_max : 0;
    r.top_threat = _ap_top_threat();
    s_handoff_history.push_back(r);
    if (s_handoff_history.size() > AP_HISTORY_CAP)
        s_handoff_history.erase(s_handoff_history.begin(),
            s_handoff_history.begin() + (s_handoff_history.size() - AP_HISTORY_CAP));
    _persist_ap_state();
}

// COPILOT HANDOFF (FEATURE-1): disengage, tell the player why, and leave a hook for
// the dashboard state.json. Resume is manual only (Ctrl-A => autopilot_toggle).
static void _ap_handoff(const string &reason, const string &trigger)
{
    s_active = false;
    // FEATURE-7: record this handoff in the session timeline before the state.json write.
    _ap_history_push(reason, trigger);
    if (crawl_state.io_inited)
        mprf(MSGCH_PLAIN, "⏸ Copilot paused: %s", reason.c_str());
    // FEATURE-2 / QA-7: carry the handoff reason AND its structured trigger code into the
    // next dump, then refresh latest.txt AND state.json in one pass. autopilot_dump_state()
    // consumes s_pending_handoff_reason/_trigger when it writes state.json (and clears
    // them), so a later plain Ctrl-D refresh records reason/trigger="". (dump_state never
    // calls back into _ap_handoff -- no recursion.)
    s_pending_handoff_reason  = reason;
    s_pending_handoff_trigger = trigger;
    autopilot_dump_state();
    // Headless evidence: record the handoff to the telemetry stream.
    if (FILE *f = _telem_file())
    {
        fprintf(f, "{\"k\":\"handoff\",\"turn\":%d,\"place\":%s,\"hp\":%d,\"mhp\":%d,"
                   "\"reason\":%s}\n",
                you.num_turns, _json_str(level_id::current().describe()).c_str(),
                you.hp, you.hp_max, _json_str(reason).c_str());
        fflush(f);   // persist immediately: nothing else writes until manual resume
    }
}

// FEATURE-2: manual stop -- the player halted the copilot mid-run (Ctrl-A toggle-off or
// ESC). Disengage and refresh the dashboard the SAME way a handoff does (latest.txt +
// state.json in one pass, here with trigger="manual_stop") so the paused banner shows.
// Deliberately NOT a danger handoff: no history push, no telemetry "handoff" line, no
// suicide -- just hand the keyboard back. The resume re-eval still runs in the dump, so
// if nothing is actually dangerous the dashboard reads SAFE TO RESUME immediately.
static void _ap_manual_stop(const char *how)
{
    s_active = false;
    if (crawl_state.io_inited)
        mprf(MSGCH_PLAIN, "⏸ Copilot stopped (%s)", how);
    s_pending_handoff_reason  = make_stringf("manual stop (%s)", how);
    s_pending_handoff_trigger = "manual_stop";
    autopilot_dump_state();
}

command_type autopilot_next_command()
{
    _runlog_install_tee();   // no-op unless CRAWL_AP_RUNLOG set; installs once
    const double t0 = _cpu();
    ++s_decide_calls;
    const command_type r = _decide();
    s_decide_cpu += _cpu() - t0;
    return r;
}

// QA-2: bound the post-handoff idle spin on an UNATTENDED (-autopilot) run. After a
// handoff the copilot is disengaged (s_active=false) and there is no human to press
// Ctrl-A, so the main loop reads input that never comes -- on EOF it re-issues an
// invalid command forever, emitting "Unknown command" each iteration WITHOUT advancing
// you.num_turns (so CRAWL_AP_MAX_TURNS, which checks num_turns, never trips). That floods
// the runlog (MBs of identical spam) and never self-terminates. Called from main.cc's
// _get_next_cmd() each loop iteration; counts consecutive idle iterations and, past a
// cap (CRAWL_AP_IDLE_CAP, default 200), terminates CLEANLY through _autopilot_terminate
// (which emits the SAME TERMINATE end-state runlog dump -- so QA-10 is fixed too). Inert
// in an interactive session: s_unattended is set only by the -autopilot CLI flag, never
// by the Ctrl-A toggle, so a real human's pause is never force-quit.
void autopilot_idle_after_handoff()
{
    if (!s_unattended || s_active)
    {
        s_idle_after_handoff = 0;   // reset while engaged (defensive; not reached when active)
        return;
    }
    _runlog_install_tee();          // ensure the tee is live so TERMINATE lands in the runlog
    const char *e = getenv("CRAWL_AP_IDLE_CAP");
    const int cap = e ? atoi(e) : 200;
    if (cap > 0 && ++s_idle_after_handoff >= cap)
    {
        _autopilot_terminate("handoff-idle (no human to resume)");
        // _autopilot_terminate only calls game_ended() in headless mode; for an
        // unattended run that is NOT headless, force the same clean exit so the process
        // can never spin on EOF. (In headless mode the call above already never returns.)
        game_ended(game_exit::leave, "autopilot handoff-idle: no human to resume");
    }
}

// FEATURE-15 STUCK ESCAPE-HATCH (qw plans-stuck.lua), UNATTENDED/LEGACY ONLY, behind
// AP_STUCK_HATCH (DEFAULT OFF). When the stuck watchdog would fire and the knob is set, try
// qw's self-rescue ladder BEFORE the normal stuck handling: (1) standing on an escape hatch ->
// take it; (2) travel to a known reachable escape hatch (up preferred, then down) and take it
// on arrival; (3) a BOUNDED (<=50) deterministic wander to break a local pocket. Returns a
// command if it can act, else CMD_NO_CMD -> the caller falls back to normal stuck handling
// (handoff in copilot / terminate in unattended). With the knob unset the caller never invokes
// this -> the default path is byte-identical. RNG-free (the autopilot keeps random2 out of its
// trajectory): the wander rotates through the 8 compass dirs from a static cursor.
static command_type _ap_stuck_hatch()
{
    const dungeon_feature_type here_f = env.grid(you.pos());
    if (here_f == DNGN_ESCAPE_HATCH_UP)
    {
        _ap_why("stuck-hatch: take the escape hatch up");
        _runlog("STUCK", "escape-hatch: ascend from hatch @(%d,%d)", you.pos().x, you.pos().y);
        return CMD_GO_UPSTAIRS;
    }
    if (here_f == DNGN_ESCAPE_HATCH_DOWN)
    {
        _ap_why("stuck-hatch: take the escape hatch down");
        _runlog("STUCK", "escape-hatch: descend from hatch @(%d,%d)", you.pos().x, you.pos().y);
        return CMD_GO_DOWNSTAIRS;
    }
    // Travel to a known reachable escape hatch (up first, then down).
    for (int pass = 0; pass < 2; ++pass)
    {
        const dungeon_feature_type want = pass == 0 ? DNGN_ESCAPE_HATCH_UP
                                                    : DNGN_ESCAPE_HATCH_DOWN;
        const coord_def h = _nearest_reachable_feat(
            [want](dungeon_feature_type f){ return f == want; });
        if (h.origin())
            continue;
        const command_type c = _travel_to(h);
        if (c != CMD_NO_CMD)
        {
            _ap_why(make_stringf("stuck-hatch: travel to escape hatch %s @(%d,%d)",
                                 pass == 0 ? "up" : "down", h.x, h.y));
            _runlog("STUCK", "escape-hatch: travel to %s hatch @(%d,%d)",
                    pass == 0 ? "up" : "down", h.x, h.y);
            return c;
        }
    }
    // Bounded deterministic wander (qw plan_stuck_initial, <=50 steps). Reset per level.
    static int       s_wander_steps = 0;
    static int       s_wander_cursor = 0;
    static level_id  s_wander_level;
    const level_id here = level_id::current();
    if (here != s_wander_level) { s_wander_level = here; s_wander_steps = 0; }
    if (s_wander_steps < 50)
    {
        static const coord_def DIRS[8] = {
            {1,0},{1,1},{0,1},{-1,1},{-1,0},{-1,-1},{0,-1},{1,-1} };
        for (int i = 0; i < 8; ++i)
        {
            const coord_def d = DIRS[(s_wander_cursor + i) % 8];
            const coord_def n = you.pos() + d;
            if (!in_bounds(n))
                continue;
            const dungeon_feature_type nf = env.grid(n);
            if (feat_is_solid(nf) || nf == DNGN_DEEP_WATER || nf == DNGN_LAVA)
                continue;
            if (monster_at(n))
                continue;
            const command_type c = _dir_cmd(d);
            if (c == CMD_NO_CMD)
                continue;
            s_wander_cursor = (s_wander_cursor + i + 1) % 8;
            ++s_wander_steps;
            _ap_why(make_stringf("stuck-hatch: wander step %d/50 toward (%d,%d)",
                                 s_wander_steps, n.x, n.y));
            return c;
        }
    }
    return CMD_NO_CMD;   // ladder exhausted -> caller does normal stuck handling
}

static command_type _decide()
{
    // Never block on a --more-- prompt while driving unattended. This engine
    // flag gates every more prompt (see message.cc more_enabled()); set it each
    // turn so per-turn restores can't re-enable blocking.
    crawl_state.show_more_prompt = false;

    // DEBUG HARNESS: clear last turn's reason so the policy that fires this turn
    // starts blank (an uninstrumented policy leaves it empty -> dump uses pol name).
    g_ap_why.clear();

    // Hard turn cap (CRAWL_AP_MAX_TURNS): end the run after N game turns from process
    // start so headless/test runs can never wait endlessly on a slow in-game loop.
    // Records a "trapped" telemetry event and terminates (headless) like the watchdog.
    if (const char *mt = getenv("CRAWL_AP_MAX_TURNS"))
    {
        static int cap_start = -1;
        static unsigned int gen = ~0u;       // B1: re-anchor the cap from the new game's turns
        if (gen != s_game_gen) { gen = s_game_gen; cap_start = -1; }
        if (cap_start < 0) cap_start = you.num_turns;
        const int cap = atoi(mt);
        if (cap > 0 && you.num_turns - cap_start >= cap)
        {
            _autopilot_terminate("turn-cap");
            return CMD_SAFE_WAIT;
        }
    }

    // RELOAD: restore the autopilot's nav-memory from the save (you.props) ONCE, so
    // ascend/peel/stairdance work from a resumed game; then keep the save in sync by
    // persisting once per game turn (cheap; before the CRAWL_AP_SAVE_AT save below so
    // a checkpoint captures the latest state).
    {
        static bool restored = false;
        static unsigned int gen = ~0u;       // B1: re-restore per game (loads read their props)
        if (gen != s_game_gen) { gen = s_game_gen; restored = false; }
        if (!restored)
        {
            restored = true;
            _restore_ap_state();
        }
    }
    {
        static int persist_turn = -1;
        static unsigned int gen = ~0u;       // B1: persist on the new game's first turn
        if (gen != s_game_gen) { gen = s_game_gen; persist_turn = -1; }
        if (you.num_turns != persist_turn)
        {
            persist_turn = you.num_turns;
            _persist_ap_state();
        }
    }

    // R2: refresh the out-of-LOS monster memory (once per game turn) before anything
    // reads it -- the danger gate, the rest gate, and the dump serializers below.
    _mem_update();

    // Track HP lost during the game turn that just completed (observation, not the
    // damage model) so the buff policy can rage when we're ACTUALLY bleeding out in a
    // fight the model wrongly thinks we're winning. Updated once per game turn.
    {
        static int gt = -1, gt_hp = 0;
        static unsigned int gen = ~0u;       // B1
        if (gen != s_game_gen) { gen = s_game_gen; gt = -1; gt_hp = 0; }
        if (you.num_turns != gt)
        {
            if (gt >= 0)
                s_hp_drop_last_turn = max(0, gt_hp - you.hp);
            gt = you.num_turns;
            gt_hp = you.hp;
        }
    }

    // STANDOFF detection (once per game turn): a fight makes "progress" if we have no
    // hostile, one is adjacent, we dealt it damage, we took damage, or we CLOSED on the
    // nearest one. None of those for ~8 turns while a hostile is in view = a stalemate
    // against unreachable foes -> set s_standoff so explore/clear/descend stop treating
    // them as blockers. Resets the instant any real progress resumes.
    {
        static int sg = -1, progress_turn = 0;
        static int prev_hp = -1, best_nd = INT_MAX, prev_near_harmless = -1;
        static unsigned int prev_xp = 0;
        static unsigned int gen = ~0u;       // B1
        if (gen != s_game_gen)
        { gen = s_game_gen; sg = -1; progress_turn = 0; prev_hp = -1;
          best_nd = INT_MAX; prev_near_harmless = -1; prev_xp = 0; s_standoff = false; }
        if (you.num_turns != sg)
        {
            sg = you.num_turns;
            int ecnt = 0, adj = 0, nd = INT_MAX, near_harmless = 0;
            for (monster_near_iterator mi(&you); mi; ++mi)
            {
                monster *m = *mi;
                if (!m || !m->visible_to(&you) || m->attitude != ATT_HOSTILE)
                    continue;
                if (_ap_harmless(m))
                {
                    if (grid_distance(you.pos(), m->pos()) <= 1)
                        ++near_harmless;   // a harmless blocker (butterfly) in melee reach
                    continue;
                }
                ++ecnt;
                const int d = grid_distance(you.pos(), m->pos());
                if (d <= 1) ++adj;
                if (d < nd) nd = d;
            }
            // Progress signals chosen to be IMMUNE to LOS churn (monsters bobbing in and
            // out of view as we oscillate one tile must NOT read as progress -- that
            // never let the standoff latch on seed 2 D:8): a KILL (XP up), taking damage
            // (real fight), being adjacent, or reaching a NEW closest distance ever
            // (genuine approach -- an unreachable-foe oscillation never beats its min).
            bool progress = false;
            if (ecnt == 0)                          { progress = true; best_nd = INT_MAX; }
            else
            {
                if (adj > 0)                          progress = true;  // engaged
                if (prev_hp >= 0 && you.hp < prev_hp) progress = true;  // took damage
                if (you.experience > prev_xp)       { progress = true; best_nd = INT_MAX; } // a KILL
                if (nd < best_nd)                   { progress = true; best_nd = nd; }      // closing
                if (prev_near_harmless >= 0 && near_harmless < prev_near_harmless)
                    progress = true;   // rammed/killed a harmless blocker (butterfly) in
                                       // melee -- grinding Jeremiah's screen IS progress
                                       // (it gives no XP and no HP-drop signal of its own)
            }
            if (progress)
                progress_turn = you.num_turns;
            prev_hp = you.hp; prev_xp = you.experience; prev_near_harmless = near_harmless;
            s_standoff = (you.num_turns - progress_turn) > 8;
        }
    }

    // ARRIVAL DETECTION (issue 4): flag when we just DESCENDED to a new, deeper level so
    // _mode_arrival_shout can pull near-stair packs onto the cleared arrival tile. Catches
    // every descent (Dungeon/Lair/sub-branch entry increases absdepth) without touching
    // each _policy_descend return; ascending (absdepth decreases) never triggers it.
    {
        static bool      have_prev = false;
        static level_id  prev_level;
        static unsigned int gen = ~0u;       // B1: no spurious arrival on the new game
        if (gen != s_game_gen) { gen = s_game_gen; have_prev = false; prev_level = level_id(); }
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

    // SKILL INVESTMENT (MiFi war-axe): the engine's default auto-training spreads XP
    // across everything we incidentally use, so Axes never reaches its min-delay
    // breakpoint -- the bot's swings stay slow and weak and it can't END fights (8
    // futile hits on a lone cane toad stung seed 30 to death at Lair:2). Switch to
    // MANUAL training and FOCUS Axes (to min-delay = the biggest DPR jump) + Fighting
    // (HP + accuracy + damage), keep Armour/Dodging/Shields enabled, disable the rest.
    // Re-assert if the engine flips back to auto (e.g. on a skill-menu interrupt).
    // OPT-IN (AP_SKILLS): correct in principle (a MiFi should rush Axes to min-delay)
    // but on seed 30 it RE-FORKS the deterministic path from turn 0 onto the D:7
    // wight-nest wall (dies D:7/xl9), SHALLOWER than the Lair:2 the default path
    // reaches. Net-negative for seed 30, so off by default until the D:7 fork is tuned.
    if (getenv("AP_SKILLS") && you.auto_training)
    {
        you.auto_training = false;
        for (int i = 0; i < NUM_SKILLS; ++i)
            you.train[(skill_type) i] = TRAINING_DISABLED;
        you.train[SK_AXES]     = TRAINING_FOCUSED;
        you.train[SK_FIGHTING] = TRAINING_FOCUSED;
        you.train[SK_ARMOUR]   = TRAINING_ENABLED;
        you.train[SK_DODGING]  = TRAINING_ENABLED;
        you.train[SK_SHIELDS]  = TRAINING_ENABLED;
        reset_training();
    }

    // SKILL AUTO-SWITCHER (default ON; AP_NO_AUTO_SKILLS disables): every ~200 turns,
    // train the single skill whose +N-XP projection most improves the survival/kill
    // margin vs the depth archetype. Runs after the AP_SKILLS block so that opt-in
    // static focus, if set, is superseded by the dynamic choice. Refresh the cached
    // skill table on the same trigger the switcher reconsiders on (not every dump).
    // Recompute every projection on its own change-signature/cadence (non-forcing).
    // The equip policy (in the dispatch below) acts on the cached winners.
    autopilot_recompute_projections(false);

    // If we just bailed UP a stair to dodge a nasty pack (stair_lure), we now stand
    // on the down-stair that leads back to it. Record it so the descend policy picks
    // a DIFFERENT stair and lands away from the pack instead of straight back into it.
    if (s_lure_fled)
    {
        s_lure_fled = false;
        // R3: while the lure cycle owns this stair, do NOT mark it avoided -- the whole
        // point is to re-descend it; the cycle erases/keeps the mark when it ends.
        if (_is_stone_down(env.grid(you.pos()))
            && !(s_lure_cycle.active && you.pos() == s_lure_cycle.above_stair))
        {
            s_avoid_down.insert(level_pos(level_id::current(), you.pos()));
        }
    }

    // Checkpoint ("time machine"): when first reaching the target place while safe,
    // save the game and exit (DCSS's own save/load). Relaunching with the same
    // -name/-dir reloads it, so a tactic can be A/B-tested from an IDENTICAL state.
    // Deterministic RNG makes every logic change fork the path, so fixed-state A/B
    // is the only reliable way to tell a real improvement from RNG noise.
    // Investigative: log the gods reachable (altars seen) on this level, once each.
    if (getenv("AP_ALTARDUMP"))
    {
        static set<level_id> dumped;
        const level_id here = level_id::current();
        if (!dumped.count(here))
        {
            string gods;
            for (rectangle_iterator ri(1); ri; ++ri)
            {
                if (!env.map_knowledge(*ri).known())
                    continue;
                const god_type g = feat_altar_god(env.map_knowledge(*ri).feat());
                if (g != GOD_NO_GOD)
                    gods += god_name(g) + ";";
            }
            if (!gods.empty())
            {
                dumped.insert(here);
                if (FILE *f = _telem_file())
                    fprintf(f, "{\"k\":\"altars\",\"turn\":%d,\"place\":%s,\"gods\":%s}\n",
                            you.num_turns, _json_str(here.describe()).c_str(),
                            _json_str(gods).c_str());
            }
        }
    }

    if (const char *at = getenv("CRAWL_AP_SAVE_AT"))
    {
        static bool saved = false;
        static unsigned int gen = ~0u;       // B1
        if (gen != s_game_gen) { gen = s_game_gen; saved = false; }
        // Save on FIRST arrival at the target place. (No "safe" guard: deep levels
        // always have a hostile in view on arrival, which used to mean the save
        // never fired; save_game persists monsters too, so reload restores the exact
        // situation -- which is what we want to A/B from.)
        if (!saved && level_id::current().describe() == at)
        {
            saved = true;
            save_game(true, "autopilot checkpoint");   // saves + exits
        }
    }

    // Configure pacing once: the engine's own travel/explore step delay tracks
    // our action delay so movement stays watchable (0 = maximum speed).
    static bool configured = false;
    if (!configured)
    {
        configured = true;
        // In headless SPEED mode use -1 ("don't redraw between steps") so the run
        // loop SKIPS the per-step viewwindow during autotravel/rest -- most of a fast
        // run is movement, and recomputing the view (full-map iterate + feature
        // lookup, ~5-10% in profiling) is pure waste with no terminal. Normal
        // watchable play keeps the configured delay (>=0) so movement renders.
        const bool fast = getenv("CRAWL_AUTOPILOT_FAST");
        const int step_delay = fast ? -1 : _delay_ms();
        Options.travel_delay = step_delay;
        Options.explore_delay = step_delay;
        Options.rest_delay = step_delay;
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

    // FEATURE-3: reset the per-decision consumable-handoff request (a survival/buff policy
    // sets it when it WOULD have self-used a consumable/escape/buff -- converted to a real
    // handoff after the dispatch chain below).
    s_consume_handoff_req = false;

    // FEATURE-3: FALL-THROUGH escalation. A level change we did NOT initiate via a deliberate
    // stair command (CMD_GO_DOWNSTAIRS/UPSTAIRS the copilot issued LAST decision) means the
    // character fell through a shaft / trap-door or was sent through a portal/trap -- hand off
    // so the human handles landing somewhere unplanned. The (place/depth) delta is the reliable
    // signal; we treat a change as deliberate only when our own previous command took a stair.
    // s_fell_reanchor skips the check for the FIRST decision after a (re)engage (the human may
    // have changed levels by hand while the copilot was paused). (AP_HANDOFF_FELL, default ON.)
    {
        static level_id fell_prev_level;
        static coord_def fell_prev_pos;
        if (s_fell_reanchor)
        {
            fell_prev_level = here;
            fell_prev_pos   = you.pos();
            s_fell_reanchor = false;
        }
        else if (here != fell_prev_level)
        {
            const bool deliberate = g_ap_last.valid
                && (g_ap_last.command == CMD_GO_DOWNSTAIRS
                    || g_ap_last.command == CMD_GO_UPSTAIRS);
            const level_id  from_level = fell_prev_level;
            const coord_def from_pos   = fell_prev_pos;
            fell_prev_level = here;              // re-anchor regardless of the outcome
            fell_prev_pos   = you.pos();
            if (s_active && !deliberate && _handoff_on("AP_HANDOFF_FELL"))
            {
                _ap_handoff("fell through shaft/portal — handing off", "AP_HANDOFF_FELL");
                return CMD_NO_CMD;
            }
            // R3: a deliberate ASCEND that left remembered survivors below near the
            // stair we took opens/continues the stair-lure kill cycle (the central
            // detection point -- covers stairdance/stair_lure/peel/retreat ascends).
            if (deliberate && g_ap_last.command == CMD_GO_UPSTAIRS
                && here.absdepth() < from_level.absdepth())
            {
                _lure_cycle_on_ascend(from_level, from_pos);
            }
        }
        else
            fell_prev_pos = you.pos();           // track our tile for the ascend hook
    }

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
    static unsigned int wd_gen = ~0u;  // B1: drop the prior game's anchors (same level_id reuse)
    if (wd_gen != s_game_gen)
    { wd_gen = s_game_gen; wd_level = level_id(); wd_spin = 0; wd_seen_turn = -1; }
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
    string dreason, dcode;
    // COPILOT DANGER GATE (FEATURE-1): pre-empts the WHOLE policy chain. A hostile
    // unique / low HP / status affliction / tough pack / nasty foe hands the keyboard
    // back to the player instead of acting autonomously. Runs above survival so we
    // pause (player resolves) rather than auto-quaff/teleport into a dangerous spot.
    if (s_active && _ap_danger(&dreason, &dcode))
    {
        _ap_handoff(dreason, dcode);   // QA-7: carry the structured trigger code
        result = CMD_NO_CMD, pol = "handoff";
    }
    else if ((c = _policy_survival()) != CMD_NO_CMD)
        result = c, pol = "survival";
    else if (stuck || doomed)
    {
        // FEATURE-15 (qw plans-stuck): optional self-rescue via the escape-hatch ladder,
        // UNATTENDED/LEGACY only (AP_STUCK_HATCH default OFF -> this block is skipped and
        // the path below is byte-identical). Try the bounded ladder before the normal stuck
        // handling; if it can act, take that command this turn (real progress resets the
        // watchdog next turn; if nothing helps the bounded ladder exhausts -> normal handling).
        command_type hc = CMD_NO_CMD;
        if (getenv("AP_STUCK_HATCH"))
            hc = _ap_stuck_hatch();
        if (hc != CMD_NO_CMD)
            result = hc, pol = "stuck_hatch";
        // COPILOT (FEATURE-1): a stuck/no-progress loop HANDS OFF to the player -- this
        // REPLACES the suicide watchdog (a stuck character is the player's to rescue,
        // not to kill). The legacy SUICIDE path stays available behind
        // AP_SUICIDE_ON_STUCK (default OFF) for unattended/legacy -autopilot sweeps,
        // where terminating at the stuck level keeps the stall VISIBLE for the harness.
        else if (!getenv("AP_SUICIDE_ON_STUCK") && _handoff_on("AP_HANDOFF_STUCK"))
        {
            _ap_handoff(doomed ? (bezotted() ? "stuck: bezotted"
                                             : "stuck: no progress (level-cap)")
                               : "stuck: no progress",
                        "AP_HANDOFF_STUCK");   // QA-7: structured trigger code
            result = CMD_NO_CMD, pol = "handoff";
        }
        else
        {
            _autopilot_terminate(doomed ? (bezotted() ? "bezotted" : "level-cap")
                                        : "stuck");
            result = CMD_SAFE_WAIT, pol = "stuck";
        }
    }
    else if ((c = _mode_confused_hold()) != CMD_NO_CMD)
        result = c, pol = "confused";
    // beheld: a merfolk siren has us mesmerised -- close on it or WAIT out the song; never
    // let a lower policy issue an away-move the engine refuses (0-turn spin -> suicide).
    else if ((c = _mode_beheld()) != CMD_NO_CMD)
        result = c, pol = "beheld";
    else if ((c = _policy_retreat()) != CMD_NO_CMD)
        result = c, pol = "retreat";
    // arrival_shout: just descended onto a clear level -> shout once + bounded wait to
    // pull near-stair packs onto the (peelable) arrival tile. Self-gates; inert otherwise.
    else if ((c = _mode_arrival_shout()) != CMD_NO_CMD)
        result = c, pol = "arrival";
    // unique-reset runs HIGH: on first meeting a hostile unique, ascend to heal+buff and
    // return to fight it fresh near the stair (Jeremiah), before any peel/combat engages it
    // hurt amid a pack. Yields once we've reset it (then buff+combat+hunt own the kill).
    else if ((c = _mode_unique_reset()) != CMD_NO_CMD)
        result = c, pol = "unique_reset";
    else if ((c = _mode_avoid_hydra()) != CMD_NO_CMD)
        result = c, pol = "avoid_hydra";
    else if ((c = _mode_rune_rush()) != CMD_NO_CMD)
        result = c, pol = "rune_rush";
    else if ((c = _policy_lair_test()) != CMD_NO_CMD)
        result = c, pol = "lair_test";
    // stairdance is the PRIMARY anti-surround tactic: vs a pack, lure them to an
    // up-stair and peel 1-2 at a time onto the cleared level above.
    else if ((c = _policy_stairdance()) != CMD_NO_CMD)
        result = c, pol = "stairdance";
    // stair_lure runs ABOVE combat/buff/position so a dangerous pack on a fresh
    // level is peeled one-at-a-time up a cleared level instead of open-charged.
    else if ((c = _mode_stair_lure()) != CMD_NO_CMD)
        result = c, pol = "stair_lure";
    // peel_herd runs ABOVE position so that in open Lair terrain it wins over
    // `position` (which finds no corner there and would oscillate against it). It
    // is Dungeon-gated (no-op in the Dungeon), so inserting it here leaves the
    // Dungeon's tuned order (position, buff, stairdance, combat) UNCHANGED.
    else if ((c = _mode_peel_herd()) != CMD_NO_CMD)
        result = c, pol = "peel_herd";
    // break_los runs ABOVE vs_summoner/combat so a far ranged/caster is met behind cover
    // (it must approach into melee) instead of charged across open ground (issue 7).
    else if ((c = _mode_break_los()) != CMD_NO_CMD)
        result = c, pol = "break_los";
    else if ((c = _mode_vs_summoner()) != CMD_NO_CMD)
        result = c, pol = "vs_summoner";
    else if ((c = _mode_reach_choke()) != CMD_NO_CMD)
        result = c, pol = "reach_choke";
    else if ((c = _policy_position()) != CMD_NO_CMD)
        result = c, pol = "position";
    else if ((c = _policy_buff()) != CMD_NO_CMD)
        result = c, pol = "buff";
    else if ((c = _policy_combat()) != CMD_NO_CMD)
        result = c, pol = "combat";
    // hunt_unique pursues a kiting hostile unique (Jeremiah) that has left our LOS, so we
    // finish it instead of exploring/descending away. Below combat (attack when visible),
    // above explore/descend (don't leave a live unique). Yields when the unique is in view.
    else if ((c = _mode_hunt_unique()) != CMD_NO_CMD)
        result = c, pol = "hunt_unique";
    else if ((c = _policy_equip_gear()) != CMD_NO_CMD)
        result = c, pol = "equip_gear";
    else if ((c = _policy_shop()) != CMD_NO_CMD)
        result = c, pol = "shop";
    else if ((c = _policy_god()) != CMD_NO_CMD)
        result = c, pol = "god";
    else if ((c = _policy_rest()) != CMD_NO_CMD)
        result = c, pol = "rest";
    // R3 lure-cycle: on the cleared level above, after followers are dead and HP is
    // topped off, re-descend the SAME stair into the remembered (thinned) pack.
    else if ((c = _mode_lure_cycle()) != CMD_NO_CMD)
        result = c, pol = "lure_cycle";
    // read-id runs once the level is safe (no hostile) -- below rest (top off first),
    // above explore -- so the escape kit is identified between fights, not mid-emergency.
    else if ((c = _policy_read_id()) != CMD_NO_CMD)
        result = c, pol = "read_id";
    else if ((c = _policy_buy_escape()) != CMD_NO_CMD)  // env-gated (AP_BUY_ESCAPE)
        result = c, pol = "buy_escape";
    else if ((c = _policy_seek_lair()) != CMD_NO_CMD)
        result = c, pol = "seek_lair";
    // stair-nibble: on a fresh multi-entrance level, work every parent down-stair entrance
    // (shout+radius-clear+ascend) before full-clearing. Owns navigation only; the combat
    // policies above still pre-empt every tick. Self-gates (inert once the level is nibbled).
    else if ((c = _policy_stair_nibble()) != CMD_NO_CMD)
        result = c, pol = "nibble";
    // stair_first runs just above explore: chart each reachable downstair (clearing
    // near-stair packs en route via the policies above) before the full-level sweep.
    else if ((c = _policy_stair_first()) != CMD_NO_CMD)
        result = c, pol = "stair_first";
    else if ((c = _policy_stair_sweep()) != CMD_NO_CMD)
        result = c, pol = "sweep";
    else if ((c = _policy_explore()) != CMD_NO_CMD)
        result = c, pol = "explore";
    else if ((c = _policy_shop_return()) != CMD_NO_CMD)
        result = c, pol = "shop_return";   // current level cleared: revisit a shop
    else if ((c = _policy_portal()) != CMD_NO_CMD)
        result = c, pol = "portal";        // detour into / clear / leave an XP portal
    else if ((c = _policy_descend()) != CMD_NO_CMD)
        result = c, pol = "descend";
    else
        result = CMD_WAIT, pol = "wait";  // CMD_WAIT elapses a turn even with a hostile
                                          // in view; CMD_SAFE_WAIT would no-op -> spin

    // FEATURE-3: a survival/buff policy asked to ESCALATE instead of self-using a consumable/
    // escape/buff (AP_HANDOFF_CONSUMABLE). It returned CMD_NEXT_CMD so the dispatch SHORT-
    // CIRCUITED to it (no lower policy ran / acted); convert that request into a real handoff
    // now, so the policy bodies stay side-effect-free. The carried code is injected into the
    // resume re-eval's still_blocking (it cannot be re-derived read-only) -- see _ap_write_handoff_state.
    if (s_active && s_consume_handoff_req)
    {
        _ap_handoff(s_consume_handoff_reason, "AP_HANDOFF_CONSUMABLE");
        result = CMD_NO_CMD, pol = "handoff";
    }

    _telemetry_tick(result, pol);

    // DEBUG HARNESS: record this decision for autopilot_dump_state().
    g_ap_last.valid   = true;
    g_ap_last.turn    = you.num_turns;
    g_ap_last.place   = here.describe();
    g_ap_last.xl      = you.experience_level;
    g_ap_last.hp      = you.hp;
    g_ap_last.hp_max  = you.hp_max;
    g_ap_last.command = result;
    g_ap_last.pol     = pol ? pol : "?";
    g_ap_last.why     = g_ap_why;
    _runlog_tick(result, pol);

    // PERIODIC CHECKPOINT: snapshot the live game every CRAWL_AP_CHECKPOINT_TURNS turns
    // (default 200; set 0 to disable -- e.g. unattended sweeps that shouldn't fill the
    // snapshot dir) so a bad decision can be replayed from the nearest prior checkpoint.
    // Fires once when the turn counter crosses a multiple of the interval (handles the
    // multi-turn jumps when the engine runs autoexplore/travel between autopilot calls).
    {
        static int s_chk_interval = -1;     // <0 = unread; resolved once from the env
        static int s_chk_last     = 0;      // turn of the last checkpoint
        if (s_chk_interval < 0)
        {
            const char *e = getenv("CRAWL_AP_CHECKPOINT_TURNS");
            s_chk_interval = e ? atoi(e) : 200;
            if (s_chk_interval < 0) s_chk_interval = 0;
        }
        if (s_chk_interval > 0 && you.num_turns - s_chk_last >= s_chk_interval)
        {
            s_chk_last = you.num_turns;
            autopilot_snapshot();
        }
    }

    // SPIN DIAGNOSTIC (AP_SPIN_DIAG): when the busy-loop counter climbs, dump the
    // exact refused command + situation so the wedge can be root-caused.
    if (getenv("AP_SPIN_DIAG") && wd_spin > 20)
    {
        const monster *nm = _nearest_hostile();
        if (FILE *f = _telem_file())
            fprintf(f, "{\"k\":\"spindiag\",\"turn\":%d,\"spin\":%d,\"pol\":\"%s\","
                       "\"cmd\":%d,\"pos\":\"%d,%d\",\"mon\":\"%s\","
                       "\"mdist\":%d,\"open\":%d,\"hp\":%d,\"mhp\":%d,"
                       "\"safe\":%d,\"zot\":%d,\"cloud\":%d}\n",
                    you.num_turns, wd_spin, pol, (int) result,
                    you.pos().x, you.pos().y,
                    nm ? nm->name(DESC_PLAIN).c_str() : "none",
                    nm ? grid_distance(you.pos(), nm->pos()) : -1,
                    _open_neighbors(you.pos()), you.hp, you.hp_max,
                    (int) i_feel_safe(false), (int) should_fear_zot(),
                    (int) (cloud_at(you.pos()) != nullptr));
    }

    // COMBAT DIAGNOSTIC (AP_COMBAT_DIAG): per turn with a non-adjacent hostile in
    // view, dump whether the nearest hostile is reachable (can _combat_step approach
    // it) -- to root-cause standoffs/oscillations where the bot can't close a fight.
    if (getenv("AP_COMBAT_DIAG"))
    {
        const monster *nm = _nearest_hostile();
        if (nm && grid_distance(you.pos(), nm->pos()) > 1)
        {
            const command_type cs = _combat_step(nm);
            if (FILE *f = _telem_file())
                fprintf(f, "{\"k\":\"cbtdiag\",\"turn\":%d,\"pol\":\"%s\",\"cmd\":%d,"
                           "\"pos\":\"%d,%d\",\"mon\":\"%s\",\"mpos\":\"%d,%d\","
                           "\"mdist\":%d,\"reach\":%d,\"open\":%d,\"hp\":%d,\"mhp\":%d,"
                           "\"standoff\":%d}\n",
                        you.num_turns, pol, (int) result, you.pos().x, you.pos().y,
                        nm->name(DESC_PLAIN).c_str(), nm->pos().x, nm->pos().y,
                        grid_distance(you.pos(), nm->pos()),
                        (int) (cs != CMD_NO_CMD), _open_neighbors(you.pos()),
                        you.hp, you.hp_max, (int) s_standoff);
        }
    }

    // Headless dump (AP_DUMP_EVERY=N): during full -autopilot the Ctrl-V/D debug
    // keys never fire, so latest.txt is never written. Set N>0 to emit the full
    // state dump (incl. the SKILL/ARMOR projection tables) every N decisions, so a
    // `watch cat latest.txt` pane works for unattended runs too.
    if (const char *e = getenv("AP_DUMP_EVERY"))
    {
        const int n = atoi(e);
        static int since = 0;
        if (n > 0 && ++since >= n) { since = 0; autopilot_dump_state(); }
    }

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
