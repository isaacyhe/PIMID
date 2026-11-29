#!/usr/bin/env python3
"""perturb_seeds.py -- runs one OS-mode PIMID run over several perturbation seeds and summarizes the spread.

Usage: scripts/perturb_seeds.py [--seeds N] [--first K] [--jobs J] [--out DIR] -- PIMID_COMMAND...

Runs PIMID_COMMAND (a pimid command line, e.g. build/pimid --method exec --config X.yaml --workload P ...) once per
seed k = K .. K+N-1 (default 1 .. 5), with PIMID_PERTURB_SEED=k: the guest image gets a padding member of 4 x k KiB,
a small repeatable change of the guest's initial state (os_config.perturb_seed in docs/yaml_reference.md). Each
seed has its own snapshot, made on its first use. The logs go to DIR/seed<k>.log (default ./perturb_seeds).

It prints, per seed, the run time (roiWallCycles) and the energy (the run's Total Power times its run-time window,
when the run has its power model), then the mean, the coefficient of variation and the minimum and maximum of each.

Seed 0 is the image as built: regression and repeatability gates and the reproduction set stay on it (--first 0
adds it to the set). Use the spread for multi-CPU OS-mode results, whose run time depends on the guest's schedule
(which CPU wins a wake, where a timer falls), and for results on the PEs, which depend on where the guest places their
pages; single-CPU host and calibration rows hardly move. For such results in a paper, report the mean and the spread
over 5 or more seeds.
"""
import argparse
import os
import re
import statistics
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor


def run_one(cmd, seed, out):
    log = os.path.join(out, "seed%d.log" % seed)
    env = dict(os.environ, PIMID_PERTURB_SEED=str(seed))
    with open(log, "wb") as f:
        rc = subprocess.call(cmd, stdout=f, stderr=subprocess.STDOUT, env=env)
    text = open(log, errors="replace").read()
    rw = re.findall(r"^\s*roiWallCycles: ([0-9]+)", text, re.M)
    pw = re.findall(r"^\s*Total Power: ([0-9.eE+-]+) W", text, re.M)
    win = re.findall(r"\[run time\] window ([0-9.eE+-]+) s", text)
    cyc = int(rw[-1]) if rw else None
    energy = float(pw[0]) * float(win[-1]) if pw and win else None
    return seed, rc, cyc, energy, log


def summary(name, vals, unit):
    vals = [v for v in vals if v is not None]
    if not vals:
        return "%-9s n/a" % name
    m = statistics.mean(vals)
    cv = 100.0 * statistics.stdev(vals) / m if len(vals) > 1 and m else 0.0
    return "%-9s mean %.6g %s, CV %.2f %%, min %.6g, max %.6g (n=%d)" % (name, m, unit, cv, min(vals), max(vals), len(vals))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0], formatter_class=argparse.RawDescriptionHelpFormatter,
                                 epilog="\n\n".join(__doc__.split("\n\n")[1:]))
    ap.add_argument("--seeds", type=int, default=5, help="how many seeds (default 5)")
    ap.add_argument("--first", type=int, default=1, help="the first seed (default 1; 0 is the image as built)")
    ap.add_argument("--jobs", type=int, default=1, help="runs at a time (default 1)")
    ap.add_argument("--out", default="perturb_seeds", help="directory for the logs (default ./perturb_seeds)")
    ap.add_argument("cmd", nargs=argparse.REMAINDER, help="-- then the pimid command line")
    a = ap.parse_args()
    cmd = a.cmd[1:] if a.cmd[:1] == ["--"] else a.cmd
    if not cmd or a.seeds < 1 or a.first < 0 or a.jobs < 1:
        ap.error("give --seeds >= 1, --first >= 0, --jobs >= 1 and, after --, the pimid command line")
    os.makedirs(a.out, exist_ok=True)
    seeds = list(range(a.first, a.first + a.seeds))
    with ThreadPoolExecutor(max_workers=a.jobs) as ex:
        res = sorted(ex.map(lambda k: run_one(cmd, k, a.out), seeds))
    print("seed  exit  run time (cycles)  energy (J)  log")
    for seed, rc, cyc, energy, log in res:
        print("%4d  %4d  %17s  %10s  %s" % (seed, rc, cyc if cyc is not None else "-",
                                            "%.4g" % energy if energy is not None else "-", log))
    print(summary("run time", [r[2] for r in res if r[1] == 0], "cycles"))
    print(summary("energy", [r[3] for r in res if r[1] == 0], "J"))
    bad = [r[0] for r in res if r[1] != 0]
    if bad:
        print("seeds with a failed run (left out above): %s" % ", ".join(map(str, bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
