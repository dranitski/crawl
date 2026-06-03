"""Shared helpers for the autopilot death-checkpoint test harness.

A *test case* is (seed, place) where `place` is the level the autopilot finally
died (or got trapped) on -- e.g. "D:7", "Lair:2". The harness:
  1. builds a CHECKPOINT at the FIRST ENTRY of that level (CRAWL_AP_SAVE_AT), then
  2. reloads it and runs the autopilot; the test PASSES when that level is fully
     explored (a {"k":"cleared"} telemetry event for it) and FAILS on death/trapped
     on that level or on timeout.

Determinism note: telemetry emission is NOT RNG-pure, so EVERYTHING here runs with
telemetry ON (collection, checkpoint build, and test) to stay on one path.
"""
import os, sys, json, subprocess, tempfile, shutil

SRC = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SRC = os.path.join(SRC, "crawl-ref", "source")
CRAWL = os.path.join(SRC, "crawl")
SAVES = os.path.join(SRC, "saves")
# Checkpoints cache (gitignored): regenerated from the (seed,place) recipe on demand.
CKPT_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), ".checkpoints")
CASES_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "cases.json")


def _base_env(tel_path):
    e = dict(os.environ)
    e["CRAWL_AUTOPILOT_FAST"] = "1"
    e["CRAWL_AUTOPILOT_DELAY"] = "0"
    e["CRAWL_AUTOPILOT_TELEMETRY"] = tel_path
    return e


def _link_db(run_dir):
    os.makedirs(os.path.join(run_dir, "saves"), exist_ok=True)
    for sub in ("db", "des"):
        dst = os.path.join(run_dir, "saves", sub)
        if not os.path.exists(dst):
            os.symlink(os.path.join(SAVES, sub), dst)


def _args(name, run_dir, seed=None):
    a = [CRAWL, "-name", name, "-species", "Mi", "-background", "Fi",
         "-extra-opt-first", "weapon=war axe", "-autopilot", "-dir", run_dir + "/"]
    if seed is not None:
        a += ["-seed", str(seed)]
    return a


def _read_tel(path):
    out = []
    try:
        for line in open(path, errors="replace"):
            line = line.strip()
            if not line:
                continue
            try:
                out.append(json.loads(line))
            except Exception:
                pass
    except FileNotFoundError:
        pass
    return out


def run_to_death(seed, timeout=240, extra_env=None):
    """Run a full game for `seed`; return (death_place, outcome, max_place, ticks).

    death_place is the level string the run ENDED on (death or trapped); None if it
    survived/timed out without an end record.
    """
    rd = tempfile.mkdtemp(prefix="ap-collect-s%s-" % seed)
    _link_db(rd)
    tel = os.path.join(rd, "t.jsonl")
    env = _base_env(tel)
    if extra_env:
        env.update(extra_env)
    p = subprocess.Popen(_args("s%s" % seed, rd, seed), env=env,
                         stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL)
    try:
        p.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        p.kill(); p.wait()
    rows = _read_tel(tel)
    death_place = None
    outcome = "alive"
    ticks = sum(1 for r in rows if r.get("k") == "t")
    last_place = None
    for r in rows:
        if r.get("k") == "t":
            last_place = r.get("place")
        elif r.get("k") == "death":
            death_place = r.get("place"); outcome = "died"
        elif r.get("k") == "trapped":
            death_place = r.get("place"); outcome = "trapped"
    if death_place is None:
        death_place = last_place
    shutil.rmtree(rd, ignore_errors=True)
    return death_place, outcome, last_place, ticks


def load_cases():
    return json.load(open(CASES_FILE)) if os.path.exists(CASES_FILE) else []
