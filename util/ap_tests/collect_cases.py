#!/usr/bin/env python3
"""Collect death-level test cases: run many seeds in parallel, record where each
finally died, and pick up to N cases with DISTINCT death levels (place strings).
Writes cases.json = [{"seed":S,"place":P,"outcome":O}, ...].

Usage: collect_cases.py [num_cases=20] [max_seed=80] [timeout_s=240] [workers=cores]
"""
import sys, json, concurrent.futures as cf, multiprocessing
import ap_common as C

N        = int(sys.argv[1]) if len(sys.argv) > 1 else 20
MAX_SEED = int(sys.argv[2]) if len(sys.argv) > 2 else 80
TIMEOUT  = float(sys.argv[3]) if len(sys.argv) > 3 else 240.0
WORKERS  = int(sys.argv[4]) if len(sys.argv) > 4 else multiprocessing.cpu_count()


def _probe(seed):
    place, outcome, maxp, ticks = C.run_to_death(seed, TIMEOUT)
    return {"seed": seed, "place": place, "outcome": outcome,
            "maxp": maxp, "ticks": ticks}


# Levels where "fully explore the level" is meaningful + checkpointable. Excludes
# the Abyss/Pan/Hells (infinite/shifting, not reachable deterministically) and any
# malformed place string ("D:$" etc.).
def _testable(place):
    if not place or "$" in place:
        return False
    bad = ("Abyss", "Pan", "Hell", "Tartarus", "Cocytus", "Dis", "Gehenna")
    return not any(b in place for b in bad)


def main():
    seeds = list(range(1, MAX_SEED + 1))
    results = []
    with cf.ProcessPoolExecutor(max_workers=WORKERS) as ex:
        for r in ex.map(_probe, seeds):
            results.append(r)
            print("seed %3d -> %-10s %-7s ticks=%d"
                  % (r["seed"], r["place"], r["outcome"], r["ticks"]), flush=True)

    # Keep only real deaths/trapped on a concrete level; one case per DISTINCT level
    # (prefer 'died' over 'trapped'; prefer the deepest-feeling later seeds otherwise
    # just first-seen). Then fill toward N with extra seeds on already-seen levels.
    by_level = {}
    for r in results:
        if r["outcome"] not in ("died", "trapped") or not _testable(r["place"]):
            continue
        cur = by_level.get(r["place"])
        if cur is None or (cur["outcome"] == "trapped" and r["outcome"] == "died"):
            by_level[r["place"]] = r

    cases = list(by_level.values())
    # If fewer distinct levels than N, add more (seed,place) pairs on seen levels.
    if len(cases) < N:
        seen = {(c["seed"], c["place"]) for c in cases}
        for r in results:
            if len(cases) >= N:
                break
            if r["outcome"] in ("died", "trapped") and _testable(r["place"]) \
               and (r["seed"], r["place"]) not in seen:
                cases.append(r); seen.add((r["seed"], r["place"]))
    cases = cases[:N]
    cases.sort(key=lambda c: (c["place"], c["seed"]))
    out = [{"seed": c["seed"], "place": c["place"], "outcome": c["outcome"]}
           for c in cases]
    json.dump(out, open(C.CASES_FILE, "w"), indent=1)
    print("\nwrote %d cases to %s" % (len(out), C.CASES_FILE))
    for c in out:
        print("  seed %3d  %s  (%s)" % (c["seed"], c["place"], c["outcome"]))


if __name__ == "__main__":
    main()
