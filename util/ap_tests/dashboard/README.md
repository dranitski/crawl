# Crawl autopilot — browser dashboard

A static, offline browser dashboard the player opens **alongside the game** while the
copilot runs. It polls the structured `state.json` the autopilot writes into
`CRAWL_AP_DEBUG_DIR` (FEATURE-2) on each **handoff** and on **Ctrl-D**, and renders it
into independent panels. Pure HTML/JS/CSS — no framework, no build step, no CDN.

## Run

Zero-dependency Node static server (recommended — serves `/state.json` live from the
debug dir each request, so no copy step):

```bash
# from this directory
node server.js                  # http://localhost:8080, state = ../.debug/state.json
node server.js 9000             # custom port
AP_DASHBOARD_STATE=/abs/path/state.json node server.js 9000
node server.js 8080 /abs/path/state.json   # port + state path as CLI args
```

Or with `bunx http-server` (then the page expects a `state.json` reachable at
`/state.json` — copy or symlink your debug `state.json` next to `index.html`):

```bash
ln -s ../.debug/state.json state.json     # one-time
bunx http-server . -p 8080                # open http://localhost:8080
```

The `server.js` approach is cleaner: it reads the **real** `../.debug/state.json` on
every `/state.json` request, so the page always reflects NOW without any copying.

### State-file path resolution (server.js)
1. CLI arg 2 — `node server.js <port> <stateFile>`
2. env `AP_DASHBOARD_STATE`
3. default `../.debug/state.json` (relative to this dir = `CRAWL_AP_DEBUG_DIR` default)

## Panels

- **1 · Handoff & State** — big banner (GREEN "copilot running" / RED "PAUSED: <reason>
  (<trigger>)"), `meta` (place/turn/seed), a color-coded HP bar (green/yellow/red by
  `hp_pct`), `status_flags` as chips, the threat summary + nearest-monster list, and the
  current decision from the structured `decision` key (policy / command / turn / why).
- **2 · Gear / Skill Projection** — one table per `projection[]` domain (Skills, the 6
  armour slots, Weapon, Ring, Amulet) with its `yardstick` as caption; columns
  name/loc/dieR/killR/score/mark. The acted winner row (`would_train`/`would_wear`/
  `would_wield`) is highlighted with a `➜`; worn rows are dimmed; unidentified floor
  pieces are tagged `unid`.
- **3 · Monsters (LOS)** — FEATURE-4 placeholder. Shows a muted "no data" note when
  `monsters` is empty; renders a table of whatever keys the objects carry once F4 fills it.
- **4 · Branch Spawn Table** — FEATURE-5 placeholder, same forward-compatible behaviour
  for `spawns`.
- **5 · Raw Autopilot Vars** — collapsible `<details>` for `raw.config` (handoff knobs)
  and `raw.nav` (cleared/avoid counts, sub-branch/Lair/Temple). The current decision is a
  top-level `decision` key now (shown in panel 1), no longer under `raw`.

The header has a **⧉ Copy JSON** button that copies the entire current `state.json`
(pretty-printed) to the clipboard — paste it into Claude for a bug report.

The page re-renders only when the document changes (signature = turn + reason + active +
decision why/policy) and degrades gracefully while `state.json` does not yet exist
(before the first handoff) — the top bar shows "waiting for state.json".

## Generating a `state.json` to test against

Run the copilot headless until a handoff:

```bash
cd ../../../crawl-ref/source
CRAWL_AUTOPILOT_FAST=1 CRAWL_AP_MAX_TURNS=4000 \
  CRAWL_AP_DEBUG_DIR=../../util/ap_tests/.debug \
  ./crawl -autopilot -name s3 -species Mi -background Fi \
  -extra-opt-first "weapon=war axe" -seed 3
```

(`-extra-opt-first "weapon=..."` is required so headless start-up doesn't stall on the
weapon-choice menu.) `.debug/` is gitignored — generated `state.json` is never committed.

## Env knobs

| knob | meaning |
| --- | --- |
| `AP_DASHBOARD_STATE` | absolute path to the `state.json` server.js serves |
| `PORT` | listen port (default 8080; CLI arg 1 overrides) |
