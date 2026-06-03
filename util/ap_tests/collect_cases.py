#!/usr/bin/env python3
"""Collect death-level test cases: run many seeds in parallel, record where each
finally died. Each case is a UNIQUE (seed, place) pair -- same seed at different
depths is fine (seed3 D:4 + seed3 D:5), but never two identical (seed, place).

Default: overwrite cases.json with up to N cases (distinct levels first, then fill).
--append: ADD new unique (seed,place) cases to the existing cases.json, up to a cap
(40) -- use this to grow the suite AFTER the active set is >=75% passing.

Usage: collect_cases.py [num_cases=20] [max_seed=80] [timeout_s=240] [workers] [--append]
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
    new = [{"seed": c["seed"], "place": c["place"], "outcome": c["outcome"]}
           for c in cases]

    CAP = 40
    if "--append" in sys.argv:
        existing = C.load_cases()
        have = {(c["seed"], c["place"]) for c in existing}      # unique (seed,place)
        added = [c for c in new if (c["seed"], c["place"]) not in have]
        out = existing + added[:max(0, CAP - len(existing))]
        print("\nappended %d new unique (seed,place) cases (was %d, now %d, cap %d)"
              % (len(out) - len(existing), len(existing), len(out), CAP))
    else:
        # de-dup within the fresh set too (a seed dies once per level, but be safe)
        seen = set(); out = []
        for c in new:
            if (c["seed"], c["place"]) not in seen:
                seen.add((c["seed"], c["place"])); out.append(c)
    out.sort(key=lambda c: (c["seed"], c["place"]))
    json.dump(out, open(C.CASES_FILE, "w"), indent=1)
    print("\nwrote %d cases to %s" % (len(out), C.CASES_FILE))
    for c in out:
        print("  seed %3d  %-8s (%s)%s" % (c["seed"], c["place"], c.get("outcome", "?"),
              "  WONTPASS:" + c["wontpass"] if c.get("wontpass") else ""))


if __name__ == "__main__":
    main()
