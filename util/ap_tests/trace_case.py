#!/usr/bin/env python3
"""Trace one (or all failing) checkpoint resume(s): dump the last turns + death.
Usage: trace_case.py <case_id|all> [tail=10] [timeout=120]
"""
import os, sys, json, shutil, tempfile, subprocess
import ap_common as C
from build_checkpoints import case_id, ckpt_save

WHICH = sys.argv[1] if len(sys.argv) > 1 else "all"
TAIL = int(sys.argv[2]) if len(sys.argv) > 2 else 10
TIMEOUT = float(sys.argv[3]) if len(sys.argv) > 3 else 120.0


def trace(c):
    cid = case_id(c); save = ckpt_save(c)
    if not os.path.exists(save):
        print(cid, "NO CHECKPOINT"); return
    scratch = tempfile.mkdtemp(prefix="ap-trace-%s-" % cid)
    shutil.copytree(os.path.join(C.CKPT_DIR, cid, "saves"),
                    os.path.join(scratch, "saves"), symlinks=True)
    tel = os.path.join(scratch, "t.jsonl")
    env = C._base_env(tel)
    p = subprocess.Popen(C._args("s%d" % c["seed"], scratch), env=env,
                         stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL)
    try: p.wait(timeout=TIMEOUT)
    except subprocess.TimeoutExpired: p.kill(); p.wait()
    rows = C._read_tel(tel)
    ticks = [r for r in rows if r.get("k") == "t"]
    death = next((r for r in rows if r.get("k") == "death"), None)
    trapped = next((r for r in rows if r.get("k") == "trapped"), None)
    cleared = [r for r in rows if r.get("k") == "cleared"]
    print("\n=== %s (%s) ticks=%d cleared=%s ===" %
          (cid, c["place"], len(ticks), [x.get("place") for x in cleared]))
    for o in ticks[-TAIL:]:
        print("  t%-5d %-7s xl%-2d hp%-3d/%-3d %-3s %-9s %s" %
              (o["turn"], o.get("place"), o.get("xl"), o.get("hp"), o.get("mhp"),
               (o.get("st", "") or "")[:3], o.get("pol"), (o.get("mons") or "")))
    if death: print("  DEATH:", death.get("cause"), "@", death.get("place"))
    if trapped: print("  TRAPPED:", trapped.get("reason"), "@", trapped.get("place"))
    shutil.rmtree(scratch, ignore_errors=True)


def main():
    cases = C.load_cases()
    if WHICH != "all":
        cases = [c for c in cases if case_id(c) == WHICH]
    for c in cases:
        trace(c)


if __name__ == "__main__":
    main()
