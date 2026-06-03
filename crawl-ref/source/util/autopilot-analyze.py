#!/usr/bin/env python3
"""Death-forensics analyzer for the native autopilot.

Runs N seeds under the autopilot with structured telemetry enabled
(CRAWL_AUTOPILOT_TELEMETRY), then classifies *why* each character died and
aggregates the causes into actionable tags. This is the instrument we use to
find the deep reasons behind deaths instead of guessing at policy tweaks.

Per-run telemetry is JSONL:
  * {"k":"t", ...}     one snapshot per game turn (HP, danger, policy, resources)
  * {"k":"death", ...} authoritative death record (cause, final stats, hp window)

Usage: util/autopilot-analyze.py [n_seeds] [timeout_s] [workers]
       util/autopilot-analyze.py 48 40 16
Env:  AP_FIRST_SEED (default 1) to shift the seed range.
      AP_DUMP=<path> to also write the parsed per-seed records as JSONL.
"""
import os, sys, json, subprocess, tempfile, shutil, concurrent.futures
from collections import Counter

N        = int(sys.argv[1]) if len(sys.argv) > 1 else 48
TIMEOUT  = float(sys.argv[2]) if len(sys.argv) > 2 else 40.0
WORKERS  = int(sys.argv[3]) if len(sys.argv) > 3 else min(16, os.cpu_count() or 8)
FIRST    = int(os.environ.get("AP_FIRST_SEED", "1"))

SRC   = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CRAWL = os.path.join(SRC, "crawl")
SAVES = os.path.join(SRC, "saves")

# kill_method_type (kill-method-type.h), index == dtype int.
KILL_METHOD = [
    "monster","poison","cloud","beam","lava","water","stupidity","weakness",
    "clumsiness","trap","leaving","winning","quitting","wizmode","draining",
    "starvation","freezing","burning","wild_magic","xom","rotting","targeting",
    "death_explosion","tso_smiting","petrification","something",
    "falling_downstairs","acid","curare","beogh_smiting","divine_wrath","bounce",
    "reflection","self_aimed","falling_through_gate","disint","headbutt","rolling",
    "mirror_damage","spines","frailty","barbs","being_thrown","collision","zot",
    "constriction","exploring","blinking","death_curse",
]

def depth_rank(place):
    if place.startswith("Lair"): return 100 + int(place.split(":")[1])
    if place.startswith("D:"):   return int(place.split(":")[1])
    return 0

def run(seed):
    rd = tempfile.mkdtemp(prefix="crawl-an-")
    os.makedirs(os.path.join(rd, "saves"))
    for sub in ("db", "des"):
        os.symlink(os.path.join(SAVES, sub), os.path.join(rd, "saves", sub))
    tel = os.path.join(rd, "tel.jsonl")
    env = dict(os.environ)
    env["CRAWL_AUTOPILOT_FAST"]      = "1"
    env["CRAWL_AUTOPILOT_DELAY"]     = "0"
    env["CRAWL_AUTOPILOT_TELEMETRY"] = tel
    args = [CRAWL, "-name", "a%d" % seed, "-species", "Mi", "-background", "Fi",
            "-extra-opt-first", "weapon=war axe", "-autopilot",
            "-seed", str(seed), "-dir", rd + "/"]
    p = subprocess.Popen(args, env=env, stdin=subprocess.DEVNULL,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    timed_out = False
    try:
        p.wait(timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        p.kill(); p.wait(); timed_out = True
    ticks, death, trapped = [], None, None
    if os.path.exists(tel):
        for line in open(tel):
            try:
                o = json.loads(line)
            except Exception:
                continue
            k = o.get("k")
            if k == "t":
                ticks.append(o)
            elif k == "death":
                death = o
            elif k == "trapped":
                trapped = o
    shutil.rmtree(rd, ignore_errors=True)
    return classify(seed, ticks, death, timed_out, trapped)

def classify(seed, ticks, death, timed_out, trapped=None):
    """Reduce one run to a record of facts + boolean cause tags."""
    real_ticks = [t for t in ticks if t["turn"] > 0]
    reached = "D:1"
    if real_ticks:
        reached = max((t["place"] for t in real_ticks), key=depth_rank)
    if death:
        reached = max(reached, death["place"], key=depth_rank)

    last_turn = real_ticks[-1]["turn"] if real_ticks else 0
    n_places = len({t["place"] for t in real_ticks})
    rec = {"seed": seed, "reached": reached, "rank": depth_rank(reached),
           "timed_out": timed_out, "died": death is not None, "tags": [],
           "last_turn": last_turn, "n_places": n_places}

    if not death:
        if reached.startswith("Lair"):
            rec["outcome"] = "lair"
        elif trapped:
            rec["outcome"] = "trapped"
            rec["trap_reason"] = trapped.get("reason")
        elif timed_out:
            rec["outcome"] = "timeout"
        else:
            rec["outcome"] = "alive/other"
        return rec
    rec["outcome"] = "died"

    dtype  = death.get("dtype", -1)
    method = KILL_METHOD[dtype] if 0 <= dtype < len(KILL_METHOD) else "?"
    cause  = " ".join(death.get("cause", "").split())   # trim padding/newlines
    place  = death["place"]; depth = death.get("lvl", depth_rank(place))
    xl     = death.get("xl", 0)
    mhp    = death.get("mhp", 1) or 1
    adj    = death.get("adj", 0); nh = death.get("nh", 0)
    mthr   = death.get("mthr", -1)
    res    = death.get("res", {})
    hpwin  = death.get("hpwin", [])
    pois   = death.get("pois", 0)

    rec.update(method=method, cause=cause, death_place=place, depth=depth,
               xl=xl, ac=death.get("ac"), ev=death.get("ev"), nh=nh, adj=adj,
               mthr=mthr, turn=death.get("turn"))

    tags = rec["tags"]

    # --- trajectory: burst vs attrition (from the HP window) ---
    death_turn = death.get("turn", 0)
    final_hp   = death.get("hp", 0)
    burst_turns = None
    peak_frac = 0.0
    if hpwin:
        peak_frac = max(h[1] / (h[2] or 1) for h in hpwin)
        # latest sample at >= 50% HP; how many turns from there to death?
        half = [h for h in hpwin if h[1] / (h[2] or 1) >= 0.5]
        if half:
            burst_turns = death_turn - half[-1][0]
    rec["burst_turns"] = burst_turns
    rec["peak_frac"] = round(peak_frac, 2)

    # incoming-damage rate over the final window (HP lost per turn): high => we
    # are losing the HP race and should disengage/escape sooner.
    if len(hpwin) >= 2 and (hpwin[-1][0] - hpwin[0][0]) > 0:
        lost = max(0, hpwin[0][1] - final_hp)
        rec["dps"] = round(lost / (death_turn - hpwin[0][0] or 1), 2)

    if method == "poison" or (pois > 0 and final_hp <= 0):
        tags.append("poison")
    if burst_turns is not None and burst_turns <= 3 and peak_frac >= 0.6:
        tags.append("burst")          # healthy -> dead in <=3 turns
    elif burst_turns is not None and burst_turns >= 5:
        tags.append("attrition")      # ground down over many turns
    if adj >= 2:
        tags.append("surrounded")
    if mthr >= 3:
        tags.append("nasty_threat")   # individually nasty monster present

    # --- progression: underleveled for depth ---
    if xl < depth:
        tags.append("severely_underleveled")
    elif xl < depth + 2:
        tags.append("underleveled")

    # --- wasted resources at the moment of death ---
    heal = res.get("heal", 0) + res.get("cure", 0)
    esc  = res.get("tele", 0) + res.get("blink", 0) + res.get("fear", 0)
    unid = res.get("unid_pot", 0) + res.get("unid_scr", 0)
    if heal > 0: tags.append("wasted_heal")
    if esc  > 0: tags.append("wasted_escape")
    if unid > 0: tags.append("had_unid_consumables")

    # --- dove into danger: little time on the level it died on ---
    same_place = [t["turn"] for t in real_ticks if t["place"] == place]
    if same_place:
        rec["turns_on_death_level"] = death_turn - min(same_place)
        if rec["turns_on_death_level"] <= 8:
            tags.append("died_soon_after_arrival")
    return rec

# --------------------------------------------------------------------------
def main():
    seeds = range(FIRST, FIRST + N)
    with concurrent.futures.ThreadPoolExecutor(max_workers=WORKERS) as ex:
        recs = sorted(ex.map(run, seeds), key=lambda r: r["seed"])

    if os.environ.get("AP_DUMP"):
        with open(os.environ["AP_DUMP"], "w") as f:
            for r in recs:
                f.write(json.dumps(r) + "\n")

    ranks = sorted(r["rank"] for r in recs)
    median = ranks[len(ranks)//2]
    reach7 = sum(1 for r in ranks if r >= 7)
    lair   = sum(1 for r in recs if r["reached"].startswith("Lair"))
    best   = max(recs, key=lambda r: r["rank"])
    died   = [r for r in recs if r["died"]]
    other  = [r for r in recs if not r["died"]]

    print("=" * 72)
    print(f"AUTOPILOT DEATH FORENSICS   n={N} seeds {FIRST}..{FIRST+N-1}  "
          f"timeout={TIMEOUT}s")
    print("=" * 72)
    print(f"median_depth={median}  reach_D7+={reach7}/{N}  reach_Lair={lair}/{N}"
          f"  best={best['reached']}(seed {best['seed']})")
    print(f"died={len(died)}  not-died={len(other)} "
          f"({Counter(r['outcome'] for r in other)})")

    # depth reached histogram
    print("\n-- depth reached --")
    dh = Counter(r["reached"] for r in recs)
    for pl in sorted(dh, key=depth_rank):
        print(f"   {pl:>6}: {'#'*dh[pl]} {dh[pl]}")

    if other:
        print("\n-- non-died runs (timeout/other): seed reached @last_turn (#places) --")
        for r in sorted(other, key=lambda r: -r["rank"]):
            print(f"   seed {r['seed']:>3}: {r['reached']:>6} @t{r.get('last_turn',0):<6}"
                  f" places={r.get('n_places',0)}")

    if not died:
        return
    print(f"\n-- death depth (where {len(died)} deaths happened) --")
    ddh = Counter(r["death_place"] for r in died)
    for pl in sorted(ddh, key=depth_rank):
        print(f"   {pl:>6}: {'#'*ddh[pl]} {ddh[pl]}")

    print("\n-- kill method --")
    for m, c in Counter(r["method"] for r in died).most_common():
        print(f"   {c:>3}  {m}")

    print("\n-- top killers --")
    for k, c in Counter(r["cause"] for r in died).most_common(12):
        print(f"   {c:>3}  {k}")

    print("\n-- cause tags (share of deaths; tags overlap) --")
    tagc = Counter(t for r in died for t in r["tags"])
    for t, c in tagc.most_common():
        print(f"   {c:>3}/{len(died)} ({100*c//len(died):>3}%)  {t}")

    # progression curve: median XL at each death depth
    print("\n-- XL vs depth at death (median XL | n) --")
    bydepth = {}
    for r in died:
        bydepth.setdefault(r["depth"], []).append(r["xl"])
    for d in sorted(bydepth):
        xs = sorted(bydepth[d]); med = xs[len(xs)//2]
        print(f"   D:{d}  medXL={med}  (want >= {d+2})  n={len(xs)}")

    # quantitative summaries
    import statistics as st
    def med(xs): return st.median(xs) if xs else 0
    print("\n-- summary medians (deaths) --")
    print(f"   XL={med([r['xl'] for r in died])}  "
          f"AC={med([r['ac'] for r in died if r.get('ac') is not None])}  "
          f"EV={med([r['ev'] for r in died if r.get('ev') is not None])}  "
          f"adj_hostiles={med([r['adj'] for r in died])}  "
          f"turns_on_death_level="
          f"{med([r['turns_on_death_level'] for r in died if 'turns_on_death_level' in r])}")
    bt = [r['burst_turns'] for r in died if r.get('burst_turns') is not None]
    print(f"   burst_turns(50%->death) median={med(bt)}  "
          f"n_burst<=3={sum(1 for x in bt if x<=3)}/{len(bt)}")

if __name__ == "__main__":
    main()
