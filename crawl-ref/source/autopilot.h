/**
 * @file
 * @brief Native C auto-player: decides one in-game action per turn.
 *
 * The autopilot is a self-contained decision module. The main input loop
 * (main.cc) asks it for the next command whenever the player is idle and
 * autopilot is active. It never touches game mechanics directly beyond
 * issuing the same commands and player actions a human would.
 */
#pragma once

#include "command-type.h"

class scorefile_entry;
class monster;

// Whether the autopilot is currently driving the game.
bool autopilot_active();

// Turn the autopilot on or off (used by the -autopilot flag and the toggle key).
void autopilot_set_active(bool on);
void autopilot_toggle();

// Whether the autopilot is running UNATTENDED (launched via the -autopilot CLI flag,
// not the interactive Ctrl-A copilot). Unattended means there is no human at the
// keyboard, so the bot must never open a menu it cannot drive (e.g. a shop).
bool autopilot_unattended();

// NEW-GAME LIFECYCLE RESET (B1). Resets EVERY piece of per-game autopilot state --
// nav-memory, handoff history, watchdog/standoff anchors, projection/spawn caches,
// pending-handoff flags, the once-per-process restore gate, etc. -- so a second game in
// the same process (death/quit -> new character, or loading a save) starts CLEAN and
// _restore_ap_state re-runs for the loaded game. Called from the engine new-game/load
// path (startup.cc _post_init). The session engagement mode (unattended) is preserved.
void autopilot_new_game();

// Decide and return the next command to feed into the normal command pipeline.
// May also perform a direct parametrized action (e.g. quaff a potion) and
// return CMD_NEXT_CMD to indicate the turn is already handled.
command_type autopilot_next_command();

// QA-2: called from the main input loop each iteration when the autopilot is NOT
// driving. On an UNATTENDED (-autopilot) run that has handed off, there is no human to
// resume; reading input spins forever on EOF. This counts consecutive idle iterations
// and, past a cap, terminates the run cleanly (with the TERMINATE end-state dump).
// Inert during interactive play (the run was engaged via Ctrl-A, not the CLI flag).
void autopilot_idle_after_handoff();

// Sleep for the configured per-action delay so console rendering stays
// watchable. Controlled by the CRAWL_AUTOPILOT_DELAY env var (milliseconds,
// default 50). Set to 0 for maximum speed.
void autopilot_pace();

// Non-blocking drain of buffered keys while the autopilot is driving. FEATURE-2:
// Ctrl-A or ESC => manual stop (disengage + write state.json, trigger="manual_stop");
// any other key is ignored (the delay is set only via ./ap --delay / CRAWL_AUTOPILOT_DELAY). Returns
// true iff the copilot was disengaged (so the caller can abort a multi-turn run). Also
// called from travel() so a deliberate stop halts an in-flight explore/travel/rest run.
bool autopilot_poll_input();

// DEBUG HARNESS (interactive tune-by-hand): dump the autopilot's most recent
// decision (policy + reason + chosen command) and live state to a human-readable
// file (CRAWL_AP_DEBUG_DIR/latest.txt) plus an appended JSONL log. Bound to a key
// in main.cc so a human single-stepping the bot can see what it decided and why.
void autopilot_dump_state();

// Recompute every projection (skills + all gear domains) and refresh their cached
// tables. force=true bypasses the per-domain change-signature/cadence gates (Ctrl-D);
// force=false honours them (the per-turn _decide path).
void autopilot_recompute_projections(bool force);

// DEBUG HARNESS: snapshot the full game + autopilot nav-memory aside (a non-exit
// save copied into CRAWL_AP_SNAP_DIR), so an exact situation can be replayed by
// hand after a logic change. Bound to a key in main.cc.
void autopilot_snapshot();

// Write an authoritative structured death record to the telemetry log (gated by
// CRAWL_AUTOPILOT_TELEMETRY). Called from end_game() with the final scorefile
// entry so post-run analysis can classify the cause of death. No-op when
// telemetry is disabled.
void autopilot_record_death(const scorefile_entry &se);

// R2 OUT-OF-LOS MONSTER MEMORY: called from mon-death.cc monster_die() for every real
// monster death (any level, any killer) so the remembered-monsters registry forgets it.
// Cheap no-op when the registry is empty / the autopilot has never run.
void autopilot_note_monster_death(const monster &mons);
