#!/usr/bin/env python3
"""Build a UV-5R Mini RAM module on hamlet and run it on the radio through the bench runner.

    mini_modrun.py MODULE.c [--seconds 30] [--expect end|hung] [--checkout DIR] [--dry]

One command for the module loop, nothing flashed:
  1. build MODULE.c with the local pi32v2-llvm (the CI-identical toolchain in
     ~/blowfang-work/toolchains), unsigned, into ~/blowfang-work/runs/mini-mods/<name>-<UTC>/
  2. write a local runner job: mini.system id, then mini.system mod (the runner checks the file's
     sha256; mini_system.py signs it with ~/.config/sotto/k6-mod.key and sends it over the cable)
  3. bench_runner.py check, then submit (unless --dry), wait for the job and print the module's lines

The radio must be running a system image with an arena (BFSY 4 or later). Never opens a port itself.
"""
import argparse
import datetime
import hashlib
import json
import os
import re
import subprocess
import sys
import time

HOME = os.path.expanduser("~")
WORK = os.path.join(HOME, "blowfang-work")
TC = os.path.join(WORK, "toolchains", "pi32v2-llvm-23.1.6-2-linux-x64", "bin")
RUNNER = os.path.join(WORK, "bin", "bench_runner.py")
DEFAULT_CO = os.path.join(WORK, "worktrees", "local-mini")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("module", help="the module's C file")
    ap.add_argument("--seconds", type=int, default=30, help="the module's run, 5..600 s (default 30)")
    ap.add_argument("--expect", choices=("end", "hung"), default="end")
    ap.add_argument("--checkout", default=DEFAULT_CO,
                    help="blowfang worktree with radios/uv5rmini/tools (default: %(default)s)")
    ap.add_argument("--dry", action="store_true", help="build and check the job, do not submit")
    ap.add_argument("--no-update", action="store_true",
                    help="leave the default checkout as it is (normally it follows main first, unless a branch is checked out there)")
    a = ap.parse_args()
    on_branch = subprocess.run(["git", "-C", DEFAULT_CO, "symbolic-ref", "-q", "HEAD"],
                               capture_output=True).returncode == 0
    if os.path.realpath(a.checkout) == os.path.realpath(DEFAULT_CO) and not a.no_update and not on_branch:
        # the default checkout follows main, so the tools match what the runner expects
        subprocess.run(["git", "-C", DEFAULT_CO, "fetch", "-q", "origin"], check=True)
        subprocess.run(["git", "-C", DEFAULT_CO, "checkout", "-q", "--detach", "origin/main"], check=True)

    src = os.path.realpath(a.module)
    co = os.path.realpath(a.checkout)
    tool = os.path.join(co, "radios", "uv5rmini", "tools", "mini_mod.py")
    if not os.path.isfile(src):
        sys.exit(f"no {src}")
    if not os.path.isfile(tool):
        sys.exit(f"{co}: no radios/uv5rmini/tools/mini_mod.py")
    name = re.sub(r"[^a-z0-9]+", "-", os.path.splitext(os.path.basename(src))[0].lower()).strip("-")[:24] or "mod"
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dt%H%M%Sz")
    run = os.path.join(WORK, "runs", "mini-mods", f"{name}-{stamp}")
    os.makedirs(run, exist_ok=True)
    out = os.path.join(run, f"{name}.m5u")

    env = dict(os.environ, PI32V2_BIN=TC)
    t0 = time.monotonic()
    r = subprocess.run([sys.executable, "-I", tool, "build", src, "-o", out], env=env, cwd=co,
                       capture_output=True, text=True)
    print((r.stdout + r.stderr).strip())
    if r.returncode:
        sys.exit(f"build failed (rc {r.returncode})")
    print(f"built in {time.monotonic() - t0:.1f} s")
    digest = hashlib.sha256(open(out, "rb").read()).hexdigest()

    job_id = f"mini-mod-{name}-{stamp}"[:64]
    job = {"id": job_id, "who": "mini", "freq_mhz": "bench", "minutes": max(5, (a.seconds + 120) // 60 + 1),
           "checkout": co,
           "steps": [{"do": "mini.system", "ask": "id"},
                     {"do": "mini.system", "ask": "mod", "module": out, "sha256": digest,
                      "seconds": a.seconds, "timeout": a.seconds + 60, "expect": a.expect}]}
    jf = os.path.join(run, "job.json")
    with open(jf, "w") as f:
        json.dump(job, f, indent=1)
        f.write("\n")
    c = subprocess.run([sys.executable, RUNNER, "check", jf], capture_output=True, text=True)
    print((c.stdout + c.stderr).strip())
    if c.returncode or not c.stdout.startswith("ok"):
        sys.exit("the runner refused the job")
    if a.dry:
        print(f"dry: {jf}")
        return
    s = subprocess.run([sys.executable, RUNNER, "submit", jf], capture_output=True, text=True)
    print((s.stdout + s.stderr).strip())
    if s.returncode:
        sys.exit("submit failed")

    qdir = os.path.join(WORK, "runs", "queue", job_id)
    log = os.path.join(qdir, "runner.log")
    end = re.compile(rf"job {re.escape(job_id)} (done|failed)")
    deadline = time.monotonic() + 60 * job["minutes"] + 300
    while time.monotonic() < deadline:
        if os.path.isfile(log):
            with open(log) as f:
                text = f.read()
            m = end.search(text)
            if m:
                so = os.path.join(qdir, "mini-system.out")
                if os.path.isfile(so):
                    with open(so) as f:
                        print(f.read().rstrip())
                print(text.strip().splitlines()[-1])
                sys.exit(0 if m.group(1) == "done" else 1)
        time.sleep(3)
    sys.exit(f"no end of {job_id} yet; see {log}")


if __name__ == "__main__":
    main()
