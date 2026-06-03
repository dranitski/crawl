#!/usr/bin/env python3
"""Benchmark the autopilot over many seeds: reports depth reached per seed and
a summary (how often it reaches the Lair-entrance range and the Lair itself).

Usage: util/autopilot-bench.py [n_seeds] [timeout_s]
"""
import os, sys, time, subprocess, tempfile, shutil, re, concurrent.futures

n = int(sys.argv[1]) if len(sys.argv) > 1 else 20
timeout = float(sys.argv[2]) if len(sys.argv) > 2 else 40.0
src = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
crawl = os.path.join(src, "crawl")
saves = os.path.join(src, "saves")

def depth_rank(place):
    # crude ordering: Lair deeper than any D; else use D number.
    if place.startswith("Lair"): return 100 + int(place.split(":")[1])
    if place.startswith("D:"): return int(place.split(":")[1])
    return 0

def run(seed):
    rd = tempfile.mkdtemp(prefix="crawl-bench-")
    os.makedirs(os.path.join(rd, "saves"))
    for sub in ("db", "des"):
        os.symlink(os.path.join(saves, sub), os.path.join(rd, "saves", sub))
    log = os.path.join(rd, "ap.log")
    env = dict(os.environ); env["CRAWL_AUTOPILOT_FAST"]="1"; env["CRAWL_AUTOPILOT_DELAY"]="0"; env["CRAWL_AUTOPILOT_LOG"]=log
    args=[crawl,"-name","b%d"%seed,"-species","Mi","-background","Fi","-extra-opt-first","weapon=war axe","-autopilot","-seed",str(seed),"-dir",rd+"/"]
    p=subprocess.Popen(args,env=env,stdin=subprocess.DEVNULL,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    try: p.wait(timeout=timeout)
    except subprocess.TimeoutExpired: p.kill(); p.wait()
    place="D:1"
    if os.path.exists(log):
        for l in open(log):
            m=re.search(r"place=(\S+)",l)
            if m: place=m.group(1)
    shutil.rmtree(rd,ignore_errors=True)
    return seed, place

with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
    res = sorted(ex.map(run, range(1, n+1)))
ranks = [depth_rank(p) for _, p in res]
print(" ".join(f"{s}:{p}" for s, p in res))
reach7 = sum(1 for r in ranks if r >= 7)
lair = sum(1 for r in ranks if r >= 100)
best = max(res, key=lambda x: depth_rank(x[1]))
ranks.sort()
median = ranks[len(ranks)//2]
print(f"n={n} median_rank={median} reach_D7+={reach7}/{n} reach_Lair={lair}/{n} best={best[1]}(seed {best[0]})")
