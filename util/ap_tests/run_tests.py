#!/usr/bin/env python3
"""Run the death-checkpoint test collection: for each case, copy its checkpoint into
an ISOLATED scratch dir (the save is consumed on load), reload + run the autopilot,
and PASS iff the death level gets FULLY EXPLORED (a {"k":"cleared","place":L} event)
before any death/trapped on it. Parallel across all cores, isolated dirs, scratch
cleared between runs.

Usage: run_tests.py [timeout_s=120] [workers=cores] [-v]
Exit code 0 iff ALL tests pass (so it doubles as a CI gate / tuning loop check).
"""
import os, sys, json, shutil, tempfile, subprocess, concurrent.futures as cf
import multiprocessing
import ap_common as C
from build_checkpoints import case_id, ckpt_save

TIMEOUT = float(next((a for a in sys.argv[1:] if a.replace('.', '').isdigit()), 120))
WORKERS = int(next((a for a in sys.argv[2:] if a.isdigit()), multiprocessing.cpu_count()))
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
        tel = os.path.join(scratch, "t.jsonl")
        env = C._base_env(tel)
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
        cleared = died = trapped = False
        for r in rows:
            k = r.get("k")
            if k == "cleared" and r.get("place") == c["place"]:
                cleared = True
                break                       # survived + fully explored the level
            if k == "death":
                died = True; break
            if k == "trapped":
                trapped = True; break
        ok = cleared
        why = ("cleared" if cleared else "died" if died else
               "trapped" if trapped else "timeout" if timed_out else "no-clear")
        return {"id": cid, "place": c["place"], "pass": ok, "why": why}
    finally:
        shutil.rmtree(scratch, ignore_errors=True)


def main():
    cases = C.load_cases()
    if not cases:
        print("no cases.json -- run collect_cases.py first"); sys.exit(2)
    results = []
    with cf.ProcessPoolExecutor(max_workers=WORKERS) as ex:
        for r in ex.map(run_one, cases):
            results.append(r)
            mark = "PASS" if r["pass"] else "FAIL"
            print("  [%s] %-22s %-8s (%s)" % (mark, r["id"], r["place"], r["why"]),
                  flush=True)
    npass = sum(1 for r in results if r["pass"])
    print("\n%d/%d PASS" % (npass, len(results)))
    if npass < len(results):
        print("FAIL:", ", ".join("%s/%s" % (r["id"], r["why"])
                                  for r in results if not r["pass"]))
    sys.exit(0 if npass == len(results) else 1)


if __name__ == "__main__":
    main()
