#!/usr/bin/env python3
"""Run one PIMID cell and record how long it took and how much memory it used.

    mode_cell.py --tree TREE --out DIR --tag TAG [--guest-cache DIR] [--timeout S] -- PIMID_ARGS...

Runs TREE/build/pimid PIMID_ARGS from TREE and writes, in DIR:

    TAG.log       the run's output, unchanged
    TAG.json      wall time, CPU time, peak resident memory, exit status, host, and the QEMU processes of the
                  run: when each started and ended (seconds from the start) and its own peak resident memory
    TAG.out/      the run's zsim.out (and, in OS mode, the guest runner's record guest_run.json)

The peak resident memory (maxrss_kb) is the largest single process of the run (pimid, QEMU, or the guest runner),
as the kernel reports it for waited-for children (getrusage RUSAGE_CHILDREN, ru_maxrss). Each QEMU process's own
peak (VmHWM) and its start and end are sampled from /proc every 0.1 s while the run lasts.
"""
import argparse
import json
import os
import platform
import resource
import shutil
import subprocess
import sys
import threading
import time


def _proc_table():
    """pid -> (ppid, comm) for every process visible in /proc."""
    tab = {}
    for d in os.listdir("/proc"):
        if not d.isdigit():
            continue
        try:
            with open("/proc/%s/stat" % d) as f:
                s = f.read()
            r = s.rfind(")")
            comm = s[s.find("(") + 1:r]
            ppid = int(s[r + 2:].split()[1])
            tab[int(d)] = (ppid, comm)
        except (OSError, ValueError, IndexError):
            pass
    return tab


def _hwm_kb(pid):
    try:
        with open("/proc/%d/status" % pid) as f:
            for line in f:
                if line.startswith("VmHWM:"):
                    return int(line.split()[1])
    except (OSError, ValueError):
        pass
    return None


def _cmdline(pid):
    try:
        with open("/proc/%d/cmdline" % pid, "rb") as f:
            return f.read().split(b"\0")
    except OSError:
        return []


class QemuWatch(threading.Thread):
    """Samples the QEMU descendants of one process: first and last time seen, own peak RSS, kind of run."""

    def __init__(self, root, t0, period=0.1):
        super().__init__(daemon=True)
        self.root, self.t0, self.period = root, t0, period
        self.seen = {}   # pid -> dict
        self.stop = threading.Event()

    def run(self):
        while not self.stop.is_set():
            tab = _proc_table()
            kids = {}
            for pid, (ppid, _) in tab.items():
                kids.setdefault(ppid, []).append(pid)
            todo, desc = [self.root], []
            while todo:
                q = todo.pop()
                for c in kids.get(q, []):
                    desc.append(c)
                    todo.append(c)
            now = time.monotonic() - self.t0
            for pid in desc:
                comm = tab[pid][1]
                if not comm.startswith("qemu"):
                    continue
                r = self.seen.get(pid)
                if r is None:
                    cl = _cmdline(pid)
                    kind = "run"
                    if b"-qmp" in cl:
                        kind = "snapshot-boot"
                    r = self.seen[pid] = {"pid": pid, "comm": comm, "kind": kind, "start_s": round(now, 2),
                                          "end_s": round(now, 2), "hwm_kb": 0,
                                          "incoming": any(x.startswith(b"file:") for x in cl)}
                r["end_s"] = round(now, 2)
                h = _hwm_kb(pid)
                if h:
                    r["hwm_kb"] = max(r["hwm_kb"], h)
            self.stop.wait(self.period)


def cpu_model():
    try:
        with open("/proc/cpuinfo") as f:
            for line in f:
                if line.startswith("model name"):
                    return line.split(":", 1)[1].strip()
    except OSError:
        pass
    return platform.processor()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tree", required=True, help="PIMID tree with build/pimid")
    ap.add_argument("--out", required=True)
    ap.add_argument("--tag", required=True)
    ap.add_argument("--guest-cache", default=None, help="PIMID_GUEST_CACHE for OS-mode snapshots")
    ap.add_argument("--timeout", type=float, default=7200.0)
    ap.add_argument("--env", action="append", default=[], help="NAME=VALUE added to the run's environment")
    ap.add_argument("args", nargs=argparse.REMAINDER)
    a = ap.parse_args()
    args = a.args[1:] if a.args and a.args[0] == "--" else a.args
    os.makedirs(a.out, exist_ok=True)

    env = dict(os.environ)
    # The cell's own settings only: nothing inherited from the caller's PIMID environment.
    for k in list(env):
        if k.startswith("PIMID_") or k.startswith("ZSIM_") or k in ("LD_PRELOAD", "OMP_NUM_THREADS"):
            del env[k]
    if a.guest_cache:
        env["PIMID_GUEST_CACHE"] = a.guest_cache
    env["PYTHONUNBUFFERED"] = "1"   # the guest runner's lines reach the log as they are printed
    for kv in a.env:
        k, v = kv.split("=", 1)
        env[k] = v

    cmd = [os.path.join(a.tree, "build", "pimid")] + args
    log_path = os.path.join(a.out, a.tag + ".log")
    t0 = time.monotonic()
    start = time.strftime("%Y-%m-%dT%H:%M:%S%z")
    timed_out = False
    with open(log_path, "wb") as log:
        p = subprocess.Popen(cmd, cwd=a.tree, env=env, stdout=log, stderr=subprocess.STDOUT)
        w = QemuWatch(p.pid, t0)
        w.start()
        try:
            p.wait(timeout=a.timeout)
        except subprocess.TimeoutExpired:
            timed_out = True
            p.kill()
            p.wait()
    wall = time.monotonic() - t0
    w.stop.set()
    w.join()
    ru = resource.getrusage(resource.RUSAGE_CHILDREN)
    rec = {
        "tag": a.tag, "cmd": cmd, "cwd": a.tree, "start": start, "rc": p.returncode, "timed_out": timed_out,
        "wall_s": round(wall, 3), "user_s": round(ru.ru_utime, 3), "sys_s": round(ru.ru_stime, 3),
        "maxrss_kb": ru.ru_maxrss, "host": platform.node().split(".")[0], "cpu": cpu_model(),
        "nproc": os.cpu_count(), "slurm_job": os.environ.get("SLURM_JOB_ID", ""),
        "qemu": sorted(w.seen.values(), key=lambda r: r["start_s"]),
    }
    # zsim.out (and the guest runner's record) from the run's output directory, then the run's temporary files.
    d = "/tmp/pimid_system_zsim_%d" % p.pid
    od = os.path.join(a.out, a.tag + ".out")
    if os.path.isdir(d):
        os.makedirs(od, exist_ok=True)
        for rel in ("zsim.out", "guest/guest_run.json", "guest/console.log", "guest_run.json"):
            src = os.path.join(d, rel)
            if os.path.isfile(src):
                shutil.copy2(src, os.path.join(od, os.path.basename(rel)))
        shutil.rmtree(d, ignore_errors=True)
    for f in ("/tmp/pimid_system_zsim_%d.cfg" % p.pid, "/tmp/pimid_ramulator_%d.yaml" % p.pid,
              "/tmp/pimid_ramulator_host_%d.yaml" % p.pid):
        try:
            os.unlink(f)
        except OSError:
            pass
    with open(os.path.join(a.out, a.tag + ".json"), "w") as f:
        json.dump(rec, f, indent=1)
    print("[%s %s] rc=%s wall=%.1fs maxrss=%.0fMB" % (a.tag, rec["host"], p.returncode, wall, rec["maxrss_kb"] / 1024.0))
    return 0


if __name__ == "__main__":
    sys.exit(main())
