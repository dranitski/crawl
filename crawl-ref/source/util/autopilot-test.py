#!/usr/bin/env python3
"""Fast smoke test / benchmark for the native autopilot.

Runs a Minotaur Fighter (war axe) under the autopilot at full speed and reports
how deep it got and how fast. Two big speed measures make iteration quick:

  * Headless fast mode (CRAWL_AUTOPILOT_FAST=1): no rendering, no terminal
    needed, so we run as a plain subprocess (no pty) and read the progress log.
  * Prebuilt DB reuse: a fresh -dir would make crawl rebuild its whole sqlite
    database via Lua at startup (~7s). The repo's saves/db + saves/des (built
    once by `crawl --builddb`) are the canonical DB; we symlink those subdirs
    into <rundir>/saves, cutting startup to ~0.3s.

Usage: util/autopilot-test.py [seed] [timeout_seconds]
"""
import os, sys, time, subprocess, tempfile, shutil, re

seed = sys.argv[1] if len(sys.argv) > 1 else "1"
timeout = float(sys.argv[2]) if len(sys.argv) > 2 else 30.0

here = os.path.dirname(os.path.abspath(__file__))
src = os.path.dirname(here)
crawl = os.path.join(src, "crawl")
saves = os.path.join(src, "saves")

def ensure_db():
    """Build the sqlite DB once into the repo's saves/ (db/ + des/)."""
    if os.path.isdir(os.path.join(saves, "db")) and os.path.isdir(os.path.join(saves, "des")):
        return
    subprocess.run([crawl, "--builddb"], cwd=src, stdin=subprocess.DEVNULL,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)

ensure_db()
rundir = tempfile.mkdtemp(prefix="crawl-ap-")
os.makedirs(os.path.join(rundir, "saves"))
for sub in ("db", "des"):
    s = os.path.join(saves, sub)
    if os.path.isdir(s):
        os.symlink(s, os.path.join(rundir, "saves", sub))
log = os.path.join(rundir, "ap.log")

env = dict(os.environ)
env["CRAWL_AUTOPILOT_FAST"] = "1"
env["CRAWL_AUTOPILOT_DELAY"] = "0"
env["CRAWL_AUTOPILOT_LOG"] = log

args = [crawl, "-name", "autotest", "-species", "Mi", "-background", "Fi",
        "-extra-opt-first", "weapon=war axe", "-autopilot",
        "-seed", seed, "-dir", rundir + "/"]

t0 = time.time()
p = subprocess.Popen(args, env=env, stdin=subprocess.DEVNULL,
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
    p.wait(timeout=timeout)
    ended = "exited (death/goal)"
except subprocess.TimeoutExpired:
    p.kill(); p.wait()
    ended = "timeout"
wall = time.time() - t0

places, last_turns = [], 0
if os.path.exists(log):
    for l in open(log):
        m = re.search(r"turns=(\d+) place=(\S+)", l)
        if m:
            last_turns = int(m.group(1))
            if not places or places[-1][1] != m.group(2):
                places.append((int(m.group(1)), m.group(2)))

print(f"=== autopilot seed={seed} {ended} wall={wall:.2f}s "
      f"turns={last_turns} ({last_turns/wall:.0f}/s) ===")
for t, pl in places:
    print(f"  t={t} {pl}")
print("REACHED:", places[-1][1] if places else "(none)")
shutil.rmtree(rundir, ignore_errors=True)
