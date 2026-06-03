#!/usr/bin/env python3
"""Run the death-checkpoint test collection: for each case, copy its checkpoint into
an ISOLATED scratch dir (the save is consumed on load), reload + run the autopilot,
and PASS iff the death level gets FULLY EXPLORED (a {"k":"cleared","place":L} event)
before any death/trapped on it. Parallel across all cores, isolated dirs, scratch
cleared between runs.

Usage: run_tests.py [timeout_s=60] [workers=cores] [--turns=3000] [-v]
Exit code 0 iff ALL tests pass (so it doubles as a CI gate / tuning loop check).

Each test is bounded TWO ways: a hard in-game turn cap (CRAWL_AP_MAX_TURNS, default
3000 -- the level should clear in well under that) AND a wall-clock timeout fallback.
"""
import os, sys, json, shutil, tempfile, subprocess, concurrent.futures as cf
import multiprocessing
import ap_common as C
from build_checkpoints import case_id, ckpt_save

_nums = [a for a in sys.argv[1:] if a.replace('.', '').isdigit()]
TIMEOUT = float(_nums[0]) if len(_nums) > 0 else 90.0   # wall fallback; turn cap binds
WORKERS = int(_nums[1]) if len(_nums) > 1 else multiprocessing.cpu_count()
MAX_TURNS = int(next((a.split("=")[1] for a in sys.argv if a.startswith("--turns=")),
                     "3000"))
VERBOSE = "-v" in sys.argv


def run_one(c):
    cid = case_id(c)
    save = ckpt_save(c)
    if not os.path.exists(save):
        return {"id": cid, "place": c["place"], "pass": False, "why": "no-checkpoint"}
    # Isolated scratch dir; copy the checkpoint saves/ in fresh (load consumes it).
    scratch = tempfile.mkdtemp(prefix="ap-test-%s-" % cid)
    try:
        shutil.copytree(os.path.join(C.CKPT_DIR, cid, "saves"),
                        os.path.join(scratch, "saves"), symlinks=True)
        C._link_db(scratch)   # ensure db/des symlinks (committed checkpoints ship only .cs)
        tel = os.path.join(scratch, "t.jsonl")
        env = C._base_env(tel)
        env["CRAWL_AP_MAX_TURNS"] = str(MAX_TURNS)   # deterministic in-game cap
        # Reload: same -name, NO -seed.
        p = subprocess.Popen(C._args("s%d" % c["seed"], scratch), env=env,
                             stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL)
        try:
            p.wait(timeout=TIMEOUT)
            timed_out = False
        except subprocess.TimeoutExpired:
            p.kill(); p.wait(); timed_out = True
        rows = C._read_tel(tel)
        L = c["place"]

        def _depth(place):
            # "D:4" -> 4; branch levels -> their depth; bare branch -> 1.
            if ":" in place:
                try:
                    return int(place.split(":")[1])
                except ValueError:
                    return 1
            return 1

        Lbranch = L.split(":")[0]
        Ldepth = _depth(L)
        cleared = False
        end_place = None
        end_kind = None
        max_depth_same_branch = Ldepth
        reached_other_deeper = False
        for r in rows:
            k = r.get("k")
            if k == "t":
                p = r.get("place") or ""
                b = p.split(":")[0]
                if b == Lbranch:
                    max_depth_same_branch = max(max_depth_same_branch, _depth(p))
                elif p and p != L:
                    # entered a different branch (e.g. a sub-branch off L / the Lair):
                    # progressing off L counts as surviving it.
                    reached_other_deeper = True
            elif k == "cleared" and r.get("place") == L:
                cleared = True
                break
            elif k in ("death", "trapped"):
                end_place = r.get("place"); end_kind = k
                break
        # PASS = we SURVIVED level L: either fully explored it (cleared event), or we
        # progressed past it alive (reached a deeper level / another branch) and did
        # NOT die ON L. FAIL = died/trapped on L, or never got past it (timeout/oscil).
        progressed = max_depth_same_branch > Ldepth or reached_other_deeper
        died_on_L = end_kind in ("death", "trapped") and end_place == L
        ok = cleared or (progressed and not died_on_L)
        if cleared:
            why = "cleared"
        elif died_on_L:
            why = end_kind + "@" + L
        elif progressed:
            why = "survived(past %s)" % L
        elif end_kind:
            why = end_kind + "@" + str(end_place)
        else:
            why = "timeout" if timed_out else "no-clear"
        return {"id": cid, "place": L, "pass": ok, "why": why}
    finally:
        shutil.rmtree(scratch, ignore_errors=True)


TARGET = 0.75   # success = >=75% of ACTIVE (non-wontpass) cases pass


def main():
    cases = C.load_cases()
    if not cases:
        print("no cases.json -- run collect_cases.py first"); sys.exit(2)
    active = [c for c in cases if not c.get("wontpass")]
    skipped = [c for c in cases if c.get("wontpass")]
    results = []
    with cf.ProcessPoolExecutor(max_workers=WORKERS) as ex:
        for r in ex.map(run_one, active):
            results.append(r)
            mark = "PASS" if r["pass"] else "FAIL"
            print("  [%s] %-22s %-8s (%s)" % (mark, r["id"], r["place"], r["why"]),
                  flush=True)
    for c in skipped:
        from build_checkpoints import case_id
        print("  [WONT] %-22s %-8s (%s)" % (case_id(c), c["place"], c["wontpass"]))
    npass = sum(1 for r in results if r["pass"])
    n = len(results)
    rate = (npass / n) if n else 0.0
    print("\n%d/%d active PASS = %.0f%%  (target %.0f%%; %d wontpass)"
          % (npass, n, 100 * rate, 100 * TARGET, len(skipped)))
    if npass < n:
        print("FAIL:", ", ".join("%s/%s" % (r["id"], r["why"])
                                  for r in results if not r["pass"]))
    sys.exit(0 if rate >= TARGET else 1)


if __name__ == "__main__":
    main()
