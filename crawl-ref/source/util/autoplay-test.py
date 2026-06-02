#!/usr/bin/env python3
"""Fast smoke test for the native autoplayer.

Runs crawl under a pty with the autopilot driving a Minotaur Fighter (war axe),
zero action delay, and a hard wall-clock timeout. The autopilot drives entirely
through in-game APIs, so the harness feeds NO keystrokes; it only reads the
progress log to report how deep the character got. Meant to finish in seconds.

Usage: util/autoplay-test.py [seed] [timeout_seconds]
"""
import os, sys, pty, time, select, signal, tempfile, shutil, re

seed = sys.argv[1] if len(sys.argv) > 1 else "1"
timeout = float(sys.argv[2]) if len(sys.argv) > 2 else 10.0

here = os.path.dirname(os.path.abspath(__file__))
src = os.path.dirname(here)
crawl = os.path.join(src, "crawl")
rundir = tempfile.mkdtemp(prefix="crawl-ap-")
log = os.path.join(rundir, "ap.log")

env = dict(os.environ)
env["TERM"] = "xterm"
env["CRAWL_AUTOPILOT_DELAY"] = "0"
env["CRAWL_AUTOPILOT_LOG"] = log

args = [crawl, "-name", "autotest", "-species", "Mi", "-background", "Fi",
        "-extra-opt-first", "weapon=war axe", "-autoplay",
        "-seed", seed, "-dir", rundir + "/"]

pid, fd = pty.fork()
if pid == 0:
    os.execve(crawl, args, env)
    os._exit(127)

start = time.time()
buf = b""
try:
    while time.time() - start < timeout:
        r, _, _ = select.select([fd], [], [], 0.2)
        if fd in r:
            try:
                data = os.read(fd, 65536)
            except OSError:
                break
            if not data:
                break
            buf += data
        if b"You die" in buf or b"Goodbye" in buf:
            time.sleep(0.3)
            break
finally:
    try:
        os.kill(pid, signal.SIGKILL)
        os.waitpid(pid, 0)
    except OSError:
        pass

elapsed = time.time() - start
lines = []
if os.path.exists(log):
    with open(log) as f:
        lines = [l.strip() for l in f if l.strip()]

print(f"=== autoplay seed={seed} elapsed={elapsed:.1f}s ===")
if lines:
    for l in lines:
        print("  " + l)
    print("REACHED: " + lines[-1])
else:
    print("  (no progress logged)")

# Readable tail of the final screen for debugging.
txt = buf.decode("latin1")
txt = re.sub(r"\x1b\][^\x07]*\x07", "", txt)
txt = re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "\n", txt)
txt = re.sub(r"\x1b[()][AB0]", "", txt)
txt = re.sub(r"[\x00-\x08\x0b-\x1f]", "", txt)
clean = [l.rstrip() for l in txt.split("\n") if len(l.strip()) > 2]
print("=== screen tail ===")
print("\n".join(clean[-25:]))
shutil.rmtree(rundir, ignore_errors=True)
