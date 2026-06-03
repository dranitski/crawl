#!/usr/bin/env python3
"""Build a checkpoint for each test case: run the seed with CRAWL_AP_SAVE_AT=<place>
so the engine saves+exits on FIRST ENTRY of the death level. The checkpoint is the
resulting saves/ dir, cached under .checkpoints/<id>/ (gitignored, regenerated from
the committed cases.json recipe). Idempotent + parallel.

Usage: build_checkpoints.py [timeout_s=240] [workers=cores] [--force]
"""
import os, sys, json, shutil, subprocess, concurrent.futures as cf, multiprocessing
import ap_common as C

TIMEOUT = float(next((a for a in sys.argv[1:] if a.replace('.', '').isdigit()), 240))
WORKERS = int(next((a for a in sys.argv[2:] if a.isdigit()), multiprocessing.cpu_count()))
FORCE = "--force" in sys.argv


def case_id(c):
    return "s%d_%s" % (c["seed"], c["place"].replace(":", "-").replace("/", "_"))


def ckpt_save(c):
    return os.path.join(C.CKPT_DIR, case_id(c), "saves", "s%d.cs" % c["seed"])


def build(c):
    cid = case_id(c)
    run_dir = os.path.join(C.CKPT_DIR, cid)
    save = ckpt_save(c)
    if os.path.exists(save) and not FORCE:
        return (cid, "cached")
    shutil.rmtree(run_dir, ignore_errors=True)
    C._link_db(run_dir)
    tel = os.path.join(run_dir, "build.jsonl")
    env = C._base_env(tel)
    env["CRAWL_AP_SAVE_AT"] = c["place"]
    p = subprocess.Popen(C._args("s%d" % c["seed"], run_dir, c["seed"]), env=env,
                         stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL)
    try:
        p.wait(timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        p.kill(); p.wait()
    if os.path.exists(save):
        return (cid, "built")
    return (cid, "FAILED-no-save")


def main():
    cases = C.load_cases()
    if not cases:
        print("no cases.json -- run collect_cases.py first"); sys.exit(1)
    os.makedirs(C.CKPT_DIR, exist_ok=True)
    results = []
    with cf.ProcessPoolExecutor(max_workers=WORKERS) as ex:
        for r in ex.map(build, cases):
            results.append(r); print("  %-22s %s" % r, flush=True)
    bad = [r for r in results if r[1].startswith("FAILED")]
    print("\n%d/%d checkpoints ready%s"
          % (len(results) - len(bad), len(results),
             "" if not bad else "  (%d failed: %s)" % (len(bad), [b[0] for b in bad])))


if __name__ == "__main__":
    main()
