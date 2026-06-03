#!/usr/bin/env python3
"""Fixed-seed rune push. Runs a small, FIXED set of seeds under the autopilot and
reports how far each got toward the first rune. We iterate the autopilot logic to
make these specific seeds shine -- not re-roll seeds -- so the seed set is stable.

Per seed it reports: deepest place reached (branch-aware), max XL, runes held,
outcome (RUNE!/died/trapped/alive), and the killer. Reads the JSONL telemetry
(CRAWL_AUTOPILOT_TELEMETRY) emitted by the autopilot.

Usage: util/autopilot-runes.py [timeout_s] [seeds_csv]
       util/autopilot-runes.py 120 1,2,3,4,5
"""
import os, sys, json, subprocess, tempfile, shutil, concurrent.futures

TIMEOUT = float(sys.argv[1]) if len(sys.argv) > 1 else 120.0
SEEDS   = [int(s) for s in (sys.argv[2].split(",") if len(sys.argv) > 2
                            else ["1", "2", "3", "4", "5"])]
SRC   = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CRAWL = os.path.join(SRC, "crawl")
SAVES = os.path.join(SRC, "saves")

# Cross-branch "how far" rank. Lair sub-branches and rune > Lair > Dungeon.
def place_rank(place):
    try:
        br, d = place.split(":"); d = int(d)
    except Exception:
        return 0
    base = {"D": 0, "Lair": 100, "Swamp": 200, "Snake": 200, "Shoals": 200,
            "Spider": 200, "Slime": 200, "Orc": 60, "Vaults": 300}.get(br, 0)
    return base + d

def run(seed):
    rd = tempfile.mkdtemp(prefix="crawl-rune-")
    os.makedirs(os.path.join(rd, "saves"))
    for sub in ("db", "des"):
        os.symlink(os.path.join(SAVES, sub), os.path.join(rd, "saves", sub))
    tel = os.path.join(rd, "t.jsonl")
    env = dict(os.environ)
    env["CRAWL_AUTOPILOT_FAST"] = "1"; env["CRAWL_AUTOPILOT_DELAY"] = "0"
    env["CRAWL_AUTOPILOT_TELEMETRY"] = tel
    args = [CRAWL, "-name", "r%d" % seed, "-species", "Mi", "-background", "Fi",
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
        for line in open(tel, errors="replace"):
            try:
                o = json.loads(line)
            except Exception:
                continue
            k = o.get("k")
            if k == "t": ticks.append(o)
            elif k == "death": death = o
            elif k == "trapped": trapped = o
    shutil.rmtree(rd, ignore_errors=True)

    real = [t for t in ticks if t["turn"] > 0]
    deepest = max((t["place"] for t in real), key=place_rank, default="D:1")
    max_xl = max((t["xl"] for t in real), default=1)
    runes = max((t.get("runes", 0) for t in real), default=0)
    last_turn = real[-1]["turn"] if real else 0
    if death: runes = max(runes, death.get("runes", 0))

    if runes > 0:
        outcome, extra = "RUNE!", "runes=%d" % runes
    elif death:
        outcome = "died"; extra = "%s @%s xl%d" % (
            " ".join(death.get("cause", "").split()), death["place"], death["xl"])
    elif trapped:
        outcome = "trapped"; extra = "%s @%s" % (trapped.get("reason"), trapped.get("place"))
    elif timed_out:
        outcome = "alive(timeout)"; extra = ""
    else:
        outcome = "ended"; extra = ""
    return dict(seed=seed, deepest=deepest, rank=place_rank(deepest), xl=max_xl,
                runes=runes, last_turn=last_turn, outcome=outcome, extra=extra)

def main():
    with concurrent.futures.ThreadPoolExecutor(max_workers=len(SEEDS)) as ex:
        recs = sorted(ex.map(run, SEEDS), key=lambda r: r["seed"])
    print("=" * 72)
    print("RUNE PUSH  seeds=%s  timeout=%gs" % (",".join(map(str, SEEDS)), TIMEOUT))
    print("=" * 72)
    for r in recs:
        print("  seed %-3d %-9s xl%-3d runes=%d  t%-6d %-14s %s" % (
            r["seed"], r["deepest"], r["xl"], r["runes"], r["last_turn"],
            r["outcome"], r["extra"]))
    got = sum(1 for r in recs if r["runes"] > 0)
    deepest = max(recs, key=lambda r: r["rank"])
    print("-" * 72)
    print("RUNES: %d/%d seeds  |  deepest: %s (seed %d, xl%d)" % (
        got, len(recs), deepest["deepest"], deepest["seed"], deepest["xl"]))

if __name__ == "__main__":
    main()
