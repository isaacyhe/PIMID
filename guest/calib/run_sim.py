#!/usr/bin/env python3
"""Simulated side of the kernel event-cost calibration: runs pimid-calib inside the Linux guest under PIMID
(system.hosts[].os: linux) and writes its results in the format of the native runs (calib_results.py).

usage: run_sim.py OUTDIR [options]
  --pimid DIR        the PIMID tree to run (DIR/build/pimid, DIR/guest/..., DIR/params); default: this script's tree
  --bin PATH         the pimid-calib binary (default: guest/calib/build/pimid-calib of this tree; built if missing)
  --config FILE      the host configuration the profile is for (default: examples/host_only_linux.yaml, a host alone:
                     the guest has one memory node, the host's own memory); its first host gets os: linux and os_config
                     (cpus, cpu_model, kernel_profile); num_cores is raised to --cpus when it is smaller. A configuration
                     with a device runs with the device inert (PIMID_COSIM_NO_OFFLOAD), and its guest has the device's
                     memory as a second node
  --cpu-model NAME   the guest CPU model (default EPYC-Genoa)
  --cpus N           guest CPUs (default 4; the shootdown group uses N-1 helper threads at most)
  --kernel-profile P os_config.kernel_profile (default: the tree's default)
  --guest-runner R   another guest runner (PIMID_GUEST_RUNNER, executed as it is); os_config then names the PIMID tree's
                     guest kernel and image, so a runner from another tree finds them
  --cmdline-extra W  words appended to the guest kernel command line (os_config.cmdline = the tree's fixed line + W),
                     e.g. "pti=off mds=off"; the line is part of the guest machine (its own snapshot)
  --profile P        event costs passed as PIMID_SYS_<CLASS>_CYCLES: zero (every class 0: the base run a fit needs; the
                     default without --os-profile), record (the os record in the tree's params, unchanged), a file (an
                     os record, a profile or any YAML with an event_cycles block), or none (no variable: the runner
                     prices the events with os_config.profile or the CPU model's profile)
  --wake on|off      on (default): PIMID_SYS_WAKE_ENABLED=1, the wake-ups of halted CPUs counted (and priced at the
                     wake cost given); off: the record's or the profile's setting
  --os-profile NAME  os_config.profile: the runner prices the kernel events with params/os/profiles/NAME.yaml (no
                     PIMID_SYS_<CLASS>_CYCLES are set unless --profile is given too)
  --host-preset NAME system.hosts[].preset: the host takes params/host/NAME.yaml's clock, L3 and caches (the base
                     configuration's frequency_mhz and cache block are removed from that host)
  --snapshot MODE    deterministic (default): os_config.snapshot_deterministic, the guest boots under the simulator's
                     clock, so the snapshot, and with it every row, is the same on every host and in every fit; host:
                     a host-timed snapshot (snapshot_deterministic: false), booted on QEMU's own clock (its rows
                     differ from snapshot to snapshot)
  --groups LIST      default entry,fault,fork,mm,shoot,mem,memcold,tlb,hw,tick (memcold runs once per cold row)
  --runs N           runs per group (default 1; repeated runs are identical: OS mode is deterministic)
  --reps N           samples per row inside a run (default: the program's sim scale, 3)
  --parallel N       PIMID runs at once (default 4)
  --timeout S        per run (default 5400)
  --env NAME=VALUE   extra variable for PIMID (repeatable), e.g. PIMID_SYS_TLB_WALK_CYCLES=40
  --dry-run          write the configuration and the commands, run nothing
Writes OUTDIR/run.json (the run record), OUTDIR/<group>_<run>.log (PIMID logs), OUTDIR/results.json.
Only the standard library is used.
"""
import argparse
import concurrent.futures as cf
import hashlib
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
PRICED = ["lock", "syscall", "sysret", "iret", "exception", "interrupt", "kernel_ret", "kernel_indirect",
          "cr3_write", "invlpg", "swapgs", "xsave", "wrmsr", "verw", "context_switch", "wake"]
COLD_ROWS = ["clear4k_cold", "copy4k_cold", "copy4k_cold_movsq"]


def md5(path):
    h = hashlib.md5()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def event_cycles_from_yaml(path):
    """the event_cycles block of a YAML file (flat 'name: number' lines under 'event_cycles:'); stdlib only"""
    out, inside = {}, False
    for line in open(path):
        s = line.split("#", 1)[0].rstrip()
        if not s.strip():
            continue
        if re.match(r"^event_cycles:\s*$", s):
            inside = True
            continue
        if inside:
            m = re.match(r"^\s+([a-z_0-9]+):\s*([0-9.]+)\s*$", s)
            if m:
                out[m.group(1)] = float(m.group(2))
            elif not s.startswith(" "):
                inside = False
    return out


def make_config(base, out, cpus, cpu_model, kernel_profile, cmdline=None, images=None, os_profile=None, preset=None,
                snapshot_det=True):
    """the base configuration with os: linux on its first host; num_cores raised to cpus when smaller; with a preset,
    that host's frequency_mhz and cache block are dropped and `preset:` is set"""
    lines = open(base).read().splitlines()
    if preset:   # the first host's block: drop frequency_mhz and the cache map (and its indented lines)
        kept, in_host, host_ind, skip_ind = [], False, None, None
        for l in lines:
            ind = len(l) - len(l.lstrip())
            if skip_ind is not None:
                if l.strip() and ind <= skip_ind:
                    skip_ind = None
                else:
                    continue
            if re.match(r"^\s*- name:", l) and host_ind is None and any("hosts:" in x for x in kept[-3:]):
                in_host, host_ind = True, ind
            elif in_host and l.strip() and ind <= host_ind:
                in_host = False
            if in_host and re.match(r"^\s+frequency_mhz:", l):
                continue
            if in_host and re.match(r"^\s+cache:\s*$", l):
                skip_ind = ind
                continue
            kept.append(l)
        lines = kept
    res, done, freq = [], False, None
    for l in lines:
        if re.match(r"^\s+os:\s*\S+\s*$", l):   # the host's own os key: os: linux is set below
            continue
        m = re.match(r"^(\s+)num_cores:\s*(\d+)(.*)$", l)
        if m and not done:
            ind, n = m.group(1), int(m.group(2))
            res.append("%snum_cores: %d%s" % (ind, max(n, cpus), m.group(3)))
            res.append("%sos: linux" % ind)
            res.append("%sos_config:" % ind)
            res.append("%s  cpus: %d" % (ind, cpus))
            res.append("%s  cpu_model: %s" % (ind, cpu_model))
            if kernel_profile:
                res.append("%s  kernel_profile: %s" % (ind, kernel_profile))
            if cmdline:
                res.append("%s  cmdline: \"%s\"" % (ind, cmdline))
            for k, v in (images or {}).items():
                res.append("%s  %s: %s" % (ind, k, v))
            if os_profile:
                res.append("%s  profile: %s" % (ind, os_profile))
            res.append("%s  snapshot_deterministic: %s" % (ind, "true" if snapshot_det else "false"))
            if preset:
                res.append("%spreset: %s" % (ind, preset))
            done = True
            continue
        mf = re.match(r"^\s+frequency_mhz:\s*([0-9.]+)", l)
        if mf and freq is None:
            freq = float(mf.group(1))
        res.append(l)
    if not done:
        sys.exit("run_sim.py: no num_cores line in %s" % base)
    open(out, "w").write("\n".join(res) + "\n")
    return freq


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("outdir")
    ap.add_argument("--pimid", default=os.path.abspath(os.path.join(HERE, "..", "..")))
    ap.add_argument("--bin")
    ap.add_argument("--config")
    ap.add_argument("--cpu-model", default="EPYC-Genoa")
    ap.add_argument("--cpus", type=int, default=4)
    ap.add_argument("--kernel-profile")
    ap.add_argument("--cmdline-extra")
    ap.add_argument("--guest-runner")
    ap.add_argument("--profile")
    ap.add_argument("--os-profile")
    ap.add_argument("--wake", choices=["on", "off"], default="on")
    ap.add_argument("--host-preset")
    ap.add_argument("--snapshot", choices=("deterministic", "host"), default="deterministic")
    ap.add_argument("--groups", default="entry,fault,fork,mm,shoot,mem,memcold,tlb,hw,tick")
    ap.add_argument("--runs", type=int, default=1)
    ap.add_argument("--reps", type=int)
    ap.add_argument("--parallel", type=int, default=4)
    ap.add_argument("--timeout", type=int, default=5400)
    ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()

    P = os.path.abspath(a.pimid)
    pimid = os.path.join(P, "build", "pimid")
    if not os.access(pimid, os.X_OK):
        sys.exit("run_sim.py: no %s (build PIMID first)" % pimid)
    binp = a.bin or os.path.join(HERE, "build", "pimid-calib")
    if not os.path.exists(binp):
        subprocess.check_call(["make", "-C", HERE])
    binp = os.path.abspath(binp)
    O = os.path.abspath(a.outdir)
    os.makedirs(O, exist_ok=True)
    base = a.config or os.path.join(P, "examples", "host_only_linux.yaml")
    cfg = os.path.join(O, "config.yaml")
    cmdline = None
    if a.cmdline_extra:
        fixed = " ".join(l.strip() for l in open(os.path.join(P, "guest", "run", "cmdline")) if l.strip() and not l.lstrip().startswith("#"))
        cmdline = (fixed + " " + a.cmdline_extra).strip()
    images = None
    if a.guest_runner:
        kp = a.kernel_profile or "default"
        images = {"kernel": os.path.join(P, "guest", "out", "bzImage" if kp == "default" else "bzImage-" + kp),
                  "initrd": os.path.join(P, "guest", "out", "initramfs.cpio.gz")}
    freq = make_config(base, cfg, a.cpus, a.cpu_model, None if a.guest_runner else a.kernel_profile, cmdline, images,
                       a.os_profile, a.host_preset, a.snapshot == "deterministic")
    if a.host_preset:   # the preset's clock (the configuration no longer gives one)
        for line in open(os.path.join(P, "params", "host", a.host_preset + ".yaml")):
            m = re.match(r"^frequency_mhz:\s*([0-9.]+)", line)
            if m:
                freq = float(m.group(1))

    # event costs: every priced class given explicitly, so the run does not depend on the record's current values;
    # with --os-profile alone the runner sets them from that profile
    if a.profile is None:
        a.profile = "os-profile" if a.os_profile else "zero"
    if a.profile in ("os-profile", "none"):   # none: no variable set, the runner's choice (os_config.profile or the CPU model's)
        ev = {}
    elif a.profile == "zero":
        ev = {k: 0 for k in PRICED}
    elif a.profile == "record":
        ev = event_cycles_from_yaml(os.path.join(os.environ.get("PIMID_PARAMS") or os.path.join(P, "params"), "os", "default.yaml"))
    else:
        ev = event_cycles_from_yaml(a.profile)
        missing = [k for k in PRICED if k not in ev]
        if missing:
            sys.exit("run_sim.py: %s has no event_cycles for %s" % (a.profile, ", ".join(missing)))
    env = dict(os.environ)
    for k in list(env):
        if k.startswith("PIMID_SYS_") and k.endswith("_CYCLES"):
            del env[k]
    if ev:
        for k in PRICED:
            env["PIMID_SYS_%s_CYCLES" % k.upper()] = str(int(round(ev.get(k, 0))))
    env["PIMID_COSIM_NO_OFFLOAD"] = "1"     # the host alone: a configuration's device, if it has one, is inert
    # the wake class counted (and priced with the cost above) in every calibration run, so a fit sees the wake-ups per
    # operation; --wake off leaves it to the record or the profile
    env.pop("PIMID_SYS_WAKE_ENABLED", None)
    if a.wake == "on":
        env["PIMID_SYS_WAKE_ENABLED"] = "1"
    if a.guest_runner:
        env["PIMID_GUEST_RUNNER"] = os.path.abspath(a.guest_runner)
    env.setdefault("PIMID_GUEST_CACHE", os.path.join(os.path.dirname(O), "guest_cache"))
    for kv in a.env:
        k, _, v = kv.partition("=")
        env[k] = v

    threads = ",".join(str(t) for t in (1, 3, 7) if t < a.cpus) or "1"
    cpus = ",".join(str(i) for i in range(a.cpus))
    jobs = []
    for g in a.groups.split(","):
        for r in range(1, a.runs + 1):
            rows = COLD_ROWS if g == "memcold" else [None]
            for cr in rows:
                tag = g if cr is None else "memcold-" + cr
                args = ["--scale", "sim", "--cpus", cpus, "--threads", threads]
                if a.reps:
                    args += ["--reps", str(a.reps)]
                if cr:
                    args += ["--cold-row", cr]
                args.append(g)
                cmd = [pimid, "--method", "exec", "--config", cfg, "--workload", binp] + args + ["--no-power",
                       "--cache-dir", os.path.join(os.path.dirname(O), "pimid_cache")]
                jobs.append((tag, r, cmd))

    head = subprocess.run(["git", "-C", P, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
    dirty = subprocess.run(["git", "-C", P, "status", "--porcelain", "--untracked-files=no"], capture_output=True, text=True).stdout.strip()
    rec = {"side": "sim", "date": time.strftime("%Y-%m-%dT%H:%M:%S%z"), "node": socket.gethostname().split(".")[0],
           "cpu_model": a.cpu_model, "cpus": a.cpus, "kernel_profile": a.kernel_profile or "default",
           "os_profile": a.os_profile, "host_preset": a.host_preset, "snapshot": a.snapshot,
           "cmdline": cmdline or "the tree's fixed line",
           "guest_runner": os.path.abspath(a.guest_runner) if a.guest_runner else "the tree's",
           "profile": a.profile, "event_cycles": ev, "freq_mhz": freq, "config_base": os.path.relpath(base, P) if base.startswith(P) else base,
           "pimid_tree": P, "pimid_head": head, "pimid_tree_modified": bool(dirty),
           "pimid_md5": md5(pimid), "plugin_md5": md5(os.path.join(P, "build", "external", "zsim", "libzsim_qemu.so"))
           if os.path.exists(os.path.join(P, "build", "external", "zsim", "libzsim_qemu.so")) else None,
           "calib_bin_md5": md5(binp), "env_extra": a.env, "groups": a.groups, "runs": a.runs,
           "commands": [" ".join(c) for _, _, c in jobs]}
    json.dump(rec, open(os.path.join(O, "run.json"), "w"), indent=1, sort_keys=True)
    if a.dry_run:
        print("\n".join(rec["commands"]))
        return 0

    def run(job):
        tag, r, cmd = job
        log = os.path.join(O, "%s_%d.log" % (tag, r))
        t0 = time.time()
        with open(log, "w") as f:
            f.write("== %s run %d start %s\n== %s\n" % (tag, r, time.strftime("%H:%M:%S"), " ".join(cmd)))
            f.flush()
            try:
                # run in the output directory: files PIMID writes next to its working directory stay there
                rc = subprocess.run(cmd, cwd=O, env=env, stdout=f, stderr=subprocess.STDOUT, timeout=a.timeout).returncode
            except subprocess.TimeoutExpired:
                rc = "timeout"
            f.write("\n== rc %s wall %.0f s\n" % (rc, time.time() - t0))
        return tag, r, rc, time.time() - t0

    status = []
    with cf.ThreadPoolExecutor(max_workers=max(1, a.parallel)) as ex:
        for tag, r, rc, wall in ex.map(run, jobs):
            status.append({"group": tag, "run": r, "rc": rc, "wall_s": round(wall)})
            print("run_sim: %s run %d rc %s, %.0f s" % (tag, r, rc, wall), flush=True)
    rec["status"] = status
    json.dump(rec, open(os.path.join(O, "run.json"), "w"), indent=1, sort_keys=True)
    res = subprocess.run([sys.executable, "-I", os.path.join(HERE, "calib_results.py"), "sim", O], capture_output=True, text=True)
    open(os.path.join(O, "results.json"), "w").write(res.stdout)
    if res.returncode:
        sys.stderr.write(res.stderr)
    return 0 if all(s["rc"] == 0 for s in status) else 1


if __name__ == "__main__":
    sys.exit(main())
