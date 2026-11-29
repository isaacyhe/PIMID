#!/usr/bin/env python3
"""Tables of the SE-mode / OS-mode comparison, from the cells mode_cell.py recorded.

    mode_table.py [--csv FILE] [--speed] [--equivalence] [--host] RUNDIR [RUNDIR ...]
    mode_table.py --same-as REFDIR [--same-as REFDIR2 ...] [--modes app,appnospm] RUNDIR [RUNDIR ...]

A run directory may also be a .tar or .tar.gz of one (tar czf RUN.tar.gz -C PARENT RUN).

A cell is TAG.json + TAG.log + TAG.out/zsim.out in a run directory. Cell tags:
    <mem>_pe<N>_<mode>_<kernel>[_np]   co-simulation: mem ddr5|hbm3, mode app|os|appnospm|appstatic (app: SE mode; appnospm: SE mode without the PE
                                       scratchpad; os: OS mode), _np = --no-power
    host4_app_<kernel>, host4_os_<kernel>, hostalone_os_<kernel>   host alone
With several run directories (nodes), the speed table has one row per cell and node, and the equivalence table
checks that each cell's simulated results are the same on every node.

Speed columns (host seconds unless marked):
    wall       the whole run
    boot       the snapshot's boot, when this run made it (OS mode; later runs restore it)
    front      the simulator before QEMU starts (configuration, memory and power models)
    untimed    QEMU from its start to the ROI begin (zsim time.init): in OS mode the snapshot restore, the
               program's transfer into the guest and its run up to the ROI; in SE mode the program up to the ROI
    roi        the ROI (zsim time.bound + weave + ff)
    post       QEMU after the ROI until it exits
    back       the simulator after QEMU (power and report)
    rss        the largest process's peak resident memory (MB); qrss: QEMU's own peak (MB)
    roi_minstr simulated instructions in the ROI (millions, every core); kips: thousands of them per host second of ROI
    utinstr    OS mode: guest instructions run untimed (before and after the ROI, millions)
"""
import argparse
import glob
import json
import os
import re
import statistics
import sys
import tarfile


# ---------------------------------------------------------------- run directories (a directory, or one packed with tar)
class RunSource:
    """The cells of one run: a directory, or a .tar/.tar.gz of it (`tar czf RUN.tar.gz -C PARENT RUN`)."""

    def __init__(self, path):
        self.path = path.rstrip("/")
        self.tar = None
        if os.path.isdir(self.path):
            self.names = set()
            for root, _, files in os.walk(self.path):
                for fn in files:
                    self.names.add(os.path.relpath(os.path.join(root, fn), self.path))
        else:
            self.tar = tarfile.open(self.path)
            self.members = {}
            for m in self.tar.getmembers():
                if m.isfile():
                    parts = m.name.split("/", 1)
                    self.members[parts[1] if len(parts) > 1 else parts[0]] = m
            self.names = set(self.members)

    def read(self, rel):
        if rel not in self.names:
            return None
        if self.tar is None:
            with open(os.path.join(self.path, rel), errors="replace") as fh:
                return fh.read()
        return self.tar.extractfile(self.members[rel]).read().decode("utf-8", "replace")

    def tags(self):
        return sorted(n[:-5] for n in self.names if n.endswith(".json") and "/" not in n and (n[:-5] + ".log") in self.names)


# ---------------------------------------------------------------- parsing
def parse_zsim(text):
    """zsim.out text -> nested dict; leaves are ints/floats."""
    if text is None:
        return None
    root = {}
    stack = [(-1, root)]
    for line in text.splitlines():
        if not line.strip() or line.startswith("#") or line.startswith("==="):
            continue
        body = line.split("#", 1)[0].rstrip()
        ind = len(line) - len(line.lstrip(" "))
        if ":" not in body:
            continue
        key, val = body.strip().split(":", 1)
        val = val.strip()
        while stack and stack[-1][0] >= ind:
            stack.pop()
        parent = stack[-1][1]
        if val == "":
            d = {}
            parent[key] = d
            stack.append((ind, d))
        else:
            try:
                parent[key] = int(val)
            except ValueError:
                try:
                    parent[key] = float(val)
                except ValueError:
                    parent[key] = val
    return root


def group_sum(z, group, stat, prefix=None):
    g = (z or {}).get("root", {}).get(group, {})
    tot = 0
    for k, v in g.items():
        if isinstance(v, dict) and (prefix is None or k.startswith(prefix)):
            x = v.get(stat, 0)
            if isinstance(x, (int, float)):
                tot += x
    return tot


def group_vals(z, group, stat):
    g = (z or {}).get("root", {}).get(group, {})
    return [v.get(stat, 0) for k, v in g.items() if isinstance(v, dict)]


def first(rx, text, cast=float, group=1, last=False):
    m = re.findall(rx, text)
    if not m:
        return None
    v = m[-1] if last else m[0]
    if isinstance(v, tuple):
        v = v[group - 1]
    try:
        return cast(v.replace(",", "")) if isinstance(v, str) else cast(v)
    except ValueError:
        return None


TAG_RX = re.compile(r"^(?P<mem>ddr5|hbm3)_pe(?P<n>\d+)_(?P<mode>app|os|appnospm|appstatic)_(?P<k>[a-z0-9_]+?)(?P<np>_np)?$")
HOST_RX = re.compile(r"^(?P<kind>host4_app|host4_os|hostalone_os)_(?P<k>[a-z0-9_]+)$")
# the equiv set: <mem>_pe<N>_<se|os>_<form>_<kernel>_<start>, hostmpi<R>_<se|os|osmpich>_<kernel>_<start>
PE3_RX = re.compile(r"^(?P<mem>ddr5|hbm3)_pe(?P<n>\d+)_(?P<mode>se|os)_(?P<form>omp|ser|mpi)_(?P<k>[a-z0-9_]+?)_(?P<st>cold|warm)$")
HMPI_RX = re.compile(r"^hostmpi(?P<r>\d+)_(?P<mode>se|os|osmpich)_(?P<k>[a-z0-9_]+?)_(?P<st>cold|warm)$")


def load_cell(src, tag):
    rec = json.loads(src.read(tag + ".json"))
    log = src.read(tag + ".log") or ""
    z = parse_zsim(src.read(tag + ".out/zsim.out"))
    d = src.path
    c = {"tag": tag, "dir": d, "host": rec.get("host"), "cpu": rec.get("cpu"), "rc": rec.get("rc"),
         "wall": rec.get("wall_s"), "rss_mb": rec.get("maxrss_kb", 0) / 1024.0}
    m = TAG_RX.match(tag)
    h = HOST_RX.match(tag)
    p3 = PE3_RX.match(tag)
    hm = HMPI_RX.match(tag)
    c["form"], c["start"] = "omp", "cold"
    if p3:
        c.update(kind="pe3", mem=p3["mem"], n=int(p3["n"]), mode=p3["mode"], k=p3["k"], power=True, form=p3["form"],
                 start=p3["st"])
    elif hm:
        c.update(kind="hmpi", mem="host", n=int(hm["r"]), mode=hm["mode"], k=hm["k"], power=True, form="mpi",
                 start=hm["st"])
    elif m:
        c.update(kind="co", mem=m["mem"], n=int(m["n"]), mode=m["mode"], k=m["k"], power=not m["np"])
    elif h:
        c.update(kind="host", mem="host", n=0, mode=h["kind"], k=h["k"], power=True)
    else:
        c.update(kind="other", mem="", n=0, mode="", k=tag, power=True)
    qs = rec.get("qemu", [])
    boot = [q for q in qs if q["kind"] == "snapshot-boot"]
    runs = [q for q in qs if q["kind"] == "run"]
    run = runs[-1] if runs else None
    c["boot"] = sum(q["end_s"] - q["start_s"] for q in boot) if boot else None
    c["qrss_mb"] = (run["hwm_kb"] / 1024.0) if run else None
    t = (z or {}).get("root", {}).get("time", {})
    init, roi = t.get("init", 0) / 1e9, (t.get("bound", 0) + t.get("weave", 0) + t.get("ff", 0)) / 1e9
    c["untimed"], c["roi"] = (init, roi) if z else (None, None)
    if run:
        qd = run["end_s"] - run["start_s"]
        c["front"] = run["start_s"] - (c["boot"] or 0.0)
        c["back"] = c["wall"] - run["end_s"]
        c["post"] = max(0.0, qd - init - roi) if z else None
        c["qemu"] = qd
    else:
        c["front"] = c["back"] = c["post"] = c["qemu"] = None
    gq = first(r"QEMU exited with \d+ after ([\d.]+) s", log)
    if gq is not None:
        c["qemu_guest_runner"] = gq
    gb = first(r"guest ready after ([\d.]+) s", log)
    if gb is not None and c["boot"] is None:
        c["boot"] = gb
    # simulated results
    root = (z or {}).get("root", {})
    c["roi_cycles"] = root.get("roiWallCycles")
    c["roi_source"] = root.get("roiWallSource")
    c["balance"] = root.get("roiWallBalanceCycles", 0)
    hi = group_sum(z, "host_cores", "instrs")
    pi = group_sum(z, "device_pes", "instrs")
    c["host_instrs"], c["pe_instrs"] = hi, pi
    c["instrs"] = hi + pi
    c["kips"] = (c["instrs"] / roi / 1e3) if (z and roi > 0) else None
    c["host_cycles"] = max(group_vals(z, "host_cores", "cycles") or [0])
    pc = group_vals(z, "device_pes", "cycles")
    c["pe_cycles_max"] = max(pc) if pc else 0
    c["pe_cycles_mean"] = (sum(pc) / len(pc)) if pc else 0
    c["pe_ld"] = group_sum(z, "device_pes", "mixLd")
    c["pe_st"] = group_sum(z, "device_pes", "mixSt")
    c["spm"] = group_sum(z, "device_pes", "spmReads") + group_sum(z, "device_pes", "spmWrites")
    c["dma_lines"] = group_sum(z, "device_pes", "dmaLines")
    c["pe_rd"] = group_sum(z, "pe_mem", "rd")
    c["pe_wr"] = group_sum(z, "pe_mem", "wr")
    c["row_hits"] = group_sum(z, "pe_mem", "rowHits")
    c["row_miss"] = group_sum(z, "pe_mem", "rowMisses")
    c["local"] = group_sum(z, "pe_mem", "localAcc")
    c["remote"] = group_sum(z, "pe_mem", "remoteAcc")
    c["remote_lat"] = group_sum(z, "pe_mem", "remoteLat")
    c["mc_rd"] = group_sum(z, "mem", "rd")
    c["mc_wr"] = group_sum(z, "mem", "wr")
    c["checksum"] = first(r"BENCH_CHECKSUM:\s*(\S+)", log, str)
    c["phase_clock"] = first(r"\[roi\] run time: ROI elapsed (\d+) cycles on the global phase clock", log, int)
    c["latest_pe_end"] = first(r"\[roi\] run time: ROI elapsed (\d+) cycles = the latest device PE", log, int)
    c["launch_lat"] = first(r"launch latency (\d+) cycles charged on the PEs", log, int)
    c["launches"] = first(r"\[pe\] launches (\d+)", log, int)
    c["cold_line"] = 1 if re.search(r"\[roi\] cold start", log) else 0
    c["pe_span"] = first(r"PE cycles from the first block to the end: (\d+)-(\d+)", log, int, group=2)
    c["utinstr"] = first(r"untimed phases \(before and after the ROI\) (\d+) instructions", log, int)
    ke = re.search(r"\[system\] kernel events: (.*)", log)
    if ke:
        kv = dict(re.findall(r"([a-z_]+) (\d+)", ke.group(1)))
        c["kev"] = {k: int(v) for k, v in kv.items()}
    else:
        c["kev"] = None
    tl = re.search(r"\[system\] TLB: (\d+) first-level misses, (\d+) page walks, (\d+) cycles; (\d+) CR3 writes", log)
    c["tlb"] = tuple(int(x) for x in tl.groups()) if tl else None
    c["skipped_ns"] = first(r"(\d+) ns skipped while every CPU was idle", log, int)
    # energy: the System Total line "Power: X W (D dyn + L leak + M memory over T s + ...)", energy = X * T
    c["energy_uj"] = c["power_w"] = c["power_s"] = c["dyn_uj"] = None
    st = log.rfind("--- System Total ---")
    if st >= 0:
        m = re.search(r"\n\s*Power: ([\d.eE+-]+) W \(([\d.eE+-]+) dyn \+ ([\d.eE+-]+) leak \+ ([\d.eE+-]+) memory over ([\d.eE+-]+) s",
                      log[st:])
        if m:
            w, dyn, s = float(m.group(1)), float(m.group(2)), float(m.group(5))
            c["power_w"], c["power_s"] = w, s
            c["energy_uj"] = w * s * 1e6
            c["dyn_uj"] = (dyn + float(m.group(4))) * s * 1e6
    # clocks: the host's, the device's, and the global (reference) clock the phase clock counts
    c["host_mhz"] = first(r"\n\s*Host [^\n]*?@ ([\d.]+) MHz", log, float)
    c["dev_mhz"] = first(r"\n\s*Device [^\n]*?@ ([\d.]+) MHz", log, float)
    c["ref_mhz"] = first(r"Reference frequency: ([\d.]+) MHz", log, float) or c["host_mhz"]
    # the run time in microseconds, on the clock its source counts: 1 = the global (phase) clock; 2 and 3 = the
    # latest PE's own clock when PEs ran, else the host's
    pe_ran = (c["pe_instrs"] or 0) > 0
    rc_mhz = c["ref_mhz"] if c["roi_source"] == 1 else (c["dev_mhz"] if (pe_ran and c["dev_mhz"]) else c["host_mhz"])
    c["roi_mhz"] = rc_mhz
    c["roi_us"] = (c["roi_cycles"] / rc_mhz) if (c["roi_cycles"] is not None and rc_mhz) else None
    c["global_us"] = (c["phase_clock"] / c["ref_mhz"]) if (c["phase_clock"] is not None and c["ref_mhz"]) else None
    c["pe_busy_us"] = (c["pe_cycles_max"] / c["dev_mhz"]) if c["dev_mhz"] else None
    c["host_busy_us"] = (c["host_cycles"] / c["host_mhz"]) if c["host_mhz"] else None
    c["pe_lat"] = (c["remote_lat"] / c["remote"]) if c["remote"] else None
    return c


def load_dirs(dirs):
    cells = []
    for d in dirs:
        src = RunSource(d)
        for tag in src.tags():
            try:
                cells.append(load_cell(src, tag))
            except (OSError, ValueError, KeyError, TypeError) as e:
                print("skip %s/%s: %s" % (d, tag, e), file=sys.stderr)
    return cells


# ---------------------------------------------------------------- tables
def f(x, fmt="%.1f", none="-"):
    if x is None:
        return none
    try:
        return fmt % x
    except TypeError:
        return str(x)


def md_table(head, rows):
    out = ["| " + " | ".join(head) + " |", "|" + "|".join("---" for _ in head) + "|"]
    for r in rows:
        out.append("| " + " | ".join(str(x) for x in r) + " |")
    return "\n".join(out)


KORDER = ["null", "stream_triad", "gemv", "histogram", "stencil_2d", "bfs"]


def kkey(c):
    return (c["mem"], c["n"], KORDER.index(c["k"]) if c["k"] in KORDER else 99, c["k"], c["mode"], c["host"])


def speed_table(cells, power=True):
    rows = []
    sel = [c for c in cells if c["kind"] == "co" and c["mode"] in ("app", "os") and c["power"] == power]
    for c in sorted(sel, key=kkey):
        rows.append([c["host"], c["mem"].upper(), c["n"], c["k"], "SE" if c["mode"] == "app" else "OS",
                     f(c["wall"]), f(c["boot"]), f(c["front"]), f(c["untimed"]), f(c["roi"], "%.2f"),
                     f(c["post"]), f(c["back"]), f(c["rss_mb"], "%.0f"), f(c["qrss_mb"], "%.0f"),
                     f(c["instrs"] / 1e6 if c["instrs"] else None, "%.2f"), f(c["kips"], "%.0f"),
                     f(c["utinstr"] / 1e6 if c["utinstr"] else None, "%.0f"), "ok" if c["rc"] == 0 else "rc=%s" % c["rc"]])
    head = ["node", "device mem", "PEs", "kernel", "mode", "wall s", "boot s", "front s", "untimed s", "ROI s", "post s",
            "back s", "rss MB", "QEMU rss MB", "ROI Minstr", "ROI kinstr/s", "untimed Minstr", "rc"]
    return md_table(head, rows)


def speed_ratio_table(cells):
    """OS / SE wall-time ratios per node, kernel, memory and PE count (power on)."""
    by = {}
    for c in cells:
        if c["kind"] == "co" and c["mode"] in ("app", "os") and c["power"]:
            by.setdefault((c["host"], c["mem"], c["n"], c["k"]), {})[c["mode"]] = c
    rows = []
    for key in sorted(by, key=lambda k: (k[0], k[1], k[2], KORDER.index(k[3]) if k[3] in KORDER else 99)):
        d = by[key]
        if "app" not in d or "os" not in d:
            continue
        a, o = d["app"], d["os"]
        rows.append([key[0], key[1].upper(), key[2], key[3], f(a["wall"]), f(o["wall"]), f(o["wall"] / a["wall"], "%.0fx"),
                     f(a["roi"], "%.2f"), f(o["roi"], "%.2f"),
                     f(o["roi"] / a["roi"] if a["roi"] else None, "%.1fx"),
                     f(a["kips"], "%.0f"), f(o["kips"], "%.0f"), f(a["qrss_mb"], "%.0f"), f(o["qrss_mb"], "%.0f")])
    head = ["node", "device mem", "PEs", "kernel", "SE wall s", "OS wall s", "OS/SE wall", "SE ROI s", "OS ROI s",
            "OS/SE ROI", "SE kinstr/s", "OS kinstr/s", "SE QEMU MB", "OS QEMU MB"]
    return md_table(head, rows)


def host_table(cells):
    sel = sorted([c for c in cells if c["kind"] == "host"],
                 key=lambda c: (KORDER.index(c["k"]) if c["k"] in KORDER else 99, c["mode"], c["host"]))
    rows = []
    for c in sel:
        rows.append([c["host"], c["k"], c["mode"], f(c["wall"]), f(c["boot"]), f(c["front"]), f(c["untimed"]),
                     f(c["roi"], "%.2f"), f(c["post"]), f(c["back"]), f(c["qrss_mb"], "%.0f"),
                     f(c["instrs"] / 1e6 if c["instrs"] else None, "%.2f"), f(c["kips"], "%.0f"),
                     c["roi_cycles"], c["checksum"], "ok" if c["rc"] == 0 else "rc=%s" % c["rc"]])
    head = ["node", "kernel", "cell", "wall s", "boot s", "front s", "untimed s", "ROI s", "post s", "back s",
            "QEMU rss MB", "ROI Minstr", "ROI kinstr/s", "roiWallCycles", "checksum", "rc"]
    return md_table(head, rows)


SIMKEYS = ("roi_cycles", "phase_clock", "latest_pe_end", "balance", "pe_instrs", "host_instrs", "pe_cycles_max",
           "pe_rd", "pe_wr", "row_miss", "spm", "checksum", "energy_uj")


def node_agreement(cells):
    """Per cell tag: do all nodes give the same simulated results?"""
    by = {}
    for c in cells:
        by.setdefault(c["tag"], []).append(c)
    same, diff = 0, []
    for tag, cs in sorted(by.items()):
        if len(cs) < 2:
            continue
        sigs = {tuple(c.get(k) for k in SIMKEYS) for c in cs}
        if len(sigs) == 1:
            same += 1
        else:
            diff.append((tag, [(c["host"], c["roi_cycles"]) for c in cs]))
    return same, diff


def equivalence_table(cells):
    """One row per memory, PE count and kernel: SE mode, SE mode without the scratchpad, OS mode, in microseconds
    of each run's own run-time clock (roiWallSource), with the counters that attribute the difference."""
    one = {}
    for c in cells:   # one node's values (they agree across nodes when the agreement check passes)
        if c["kind"] == "co" and c["power"]:
            one.setdefault((c["mem"], c["n"], c["k"], c["mode"]), c)
    rows = []
    keys = sorted({(m, n, k) for (m, n, k, _) in one},
                  key=lambda x: (x[0], x[1], KORDER.index(x[2]) if x[2] in KORDER else 99))
    for (m, n, k) in keys:
        a, o, s = one.get((m, n, k, "app")), one.get((m, n, k, "os")), one.get((m, n, k, "appnospm"))
        if not a or not o:
            continue
        ck = "same" if a["checksum"] == o["checksum"] else "DIFF %s/%s" % (a["checksum"], o["checksum"])
        ratio = lambda x, y: f(x / y, "%.2f") if (x is not None and y) else "-"
        rows.append([m.upper(), n, k, f(a["roi_us"]), f(s["roi_us"]) if s else "-", f(o["roi_us"]),
                     ratio(o["roi_us"], a["roi_us"]), ratio(o["roi_us"], s["roi_us"] if s else None),
                     "%s / %s" % (f(s["pe_busy_us"]) if s else "-", f(o["pe_busy_us"])),
                     "%s / %s" % (f(s["pe_lat"]) if s else "-", f(o["pe_lat"])),
                     "%d / %d" % (a["pe_instrs"], o["pe_instrs"]),
                     "%d / %d" % (a["spm"], o["spm"]),
                     f(o["host_busy_us"]), o["host_instrs"], o["launch_lat"],
                     "%s / %s" % (f(a["energy_uj"], "%.3g"), f(o["energy_uj"], "%.3g")), ck])
    head = ["mem", "PEs", "kernel", "SE us", "SE no-spm us", "OS us", "OS/SE", "OS/no-spm",
            "PE busy no-spm / OS us", "PE mem latency no-spm / OS cyc", "PE instrs SE / OS", "spm acc SE / OS",
            "OS host busy us", "OS host instrs", "OS launch lat (PE cyc)", "energy SE / OS uJ", "checksum"]
    return md_table(head, rows)


FORMS = {"omp": "OpenMP", "ser": "serial", "mpi": "MPI"}


def _kev(c, k):
    return (c.get("kev") or {}).get(k)


def equivalence_pe_table(cells):
    """The equiv set's PE cells: one row per memory, PE count, form, kernel and region start; SE against OS mode,
    in microseconds of each run's own run-time clock, with the counters that attribute the difference."""
    one = {}
    for c in cells:
        if c["kind"] == "pe3":
            one.setdefault((c["mem"], c["n"], c["form"], c["k"], c["start"], c["mode"]), c)
    keys = sorted({k[:5] for k in one}, key=lambda x: (x[4], list(FORMS).index(x[2]), x[0], x[1],
                                                       KORDER.index(x[3]) if x[3] in KORDER else 99))
    rows = []
    for (m, n, form, k, st) in keys:
        a, o = one.get((m, n, form, k, st, "se")), one.get((m, n, form, k, st, "os"))
        if not a or not o:
            continue
        ck = "same" if a["checksum"] == o["checksum"] else "DIFF %s/%s" % (a["checksum"], o["checksum"])
        if a["rc"] != 0 or o["rc"] != 0:
            ck = "rc %s/%s" % (a["rc"], o["rc"])
        ratio = (o["roi_us"] / a["roi_us"]) if (a["roi_us"] and o["roi_us"] is not None) else None
        rows.append([st, FORMS[form], m.upper(), n, k, f(a["roi_us"]), f(o["roi_us"]), f(ratio, "%.2f"),
                     "%s / %s" % (f(a["pe_busy_us"]), f(o["pe_busy_us"])),
                     "%d / %d" % (a["pe_instrs"], o["pe_instrs"]),
                     "%d / %d" % (a["pe_rd"] + a["pe_wr"], o["pe_rd"] + o["pe_wr"]),
                     "%d / %d" % (a["spm"], o["spm"]),
                     "%s / %s" % (f(a["pe_lat"]), f(o["pe_lat"])),
                     f(o["host_busy_us"]), f(o["launches"], "%d"), f(_kev(o, "kernel_insns"), "%d"),
                     f(_kev(o, "interrupt"), "%d"),
                     "%s / %s" % (f(a["energy_uj"], "%.3g"), f(o["energy_uj"], "%.3g")), ck])
    head = ["start", "form", "mem", "PEs", "kernel", "SE us", "OS us", "OS/SE", "PE busy SE / OS us",
            "PE instrs SE / OS", "PE mem acc SE / OS", "spm acc SE / OS", "PE mem latency SE / OS cyc",
            "OS host busy us", "OS launches", "OS host kernel instrs", "OS interrupts", "energy SE / OS uJ", "checksum"]
    return md_table(head, rows), rows


def _pair(x):
    """'a / b' -> (a, b) as floats, '-' -> None."""
    try:
        a, b = (v.strip() for v in str(x).split("/"))
        return (float(a) if a != "-" else None, float(b) if b != "-" else None)
    except ValueError:
        return (None, None)


def _rng(v, fmt="%.2f"):
    return (fmt + "-" + fmt) % (min(v), max(v)) if v else "-"


def equivalence_summary(rows):
    """By region start, form and PE count, over kernels and memories (the null program apart): the run time OS/SE
    (median, min, max), the busiest PE's time OS/SE, and the host's busy time in the region in each mode. The PE time
    is the busiest PE's cycles in the ROI on the device clock; for PIMID's MPI, SE mode's PE cycles also hold each
    rank's protocol tail after its ROI end, so the PE time is not compared there. The host time is the busiest host
    core's cycles in the ROI on the host clock (OS mode: the launches' or the continuation's driver work, the
    completion interrupt and the wake; the host halts while the PEs run)."""
    by = {}
    for r in rows:
        st, form, mem, n, k, ratio = r[0], r[1], r[2], r[3], r[4], r[7]
        if ratio == "-" or k == "null" or not str(r[-1]).startswith("same"):
            continue   # the null program apart; a cell that failed in either mode has no ratio
        d = by.setdefault((st, form, n), {"run": [], "pe": [], "hos": []})
        d["run"].append(float(ratio))
        pa, po = _pair(r[8])
        if form != FORMS["mpi"] and pa and po is not None:
            d["pe"].append(po / pa)
        if r[13] != "-":
            d["hos"].append(float(r[13]))
    out = []
    for key in sorted(by, key=lambda x: (x[0], list(FORMS.values()).index(x[1]), x[2])):
        d = by[key]
        v = sorted(d["run"])
        out.append([key[0], key[1], key[2], len(v), "%.2f" % statistics.median(v), "%.2f" % v[0], "%.2f" % v[-1],
                    ("%.2f (%s)" % (statistics.median(d["pe"]), _rng(d["pe"]))) if d["pe"] else "-",
                    _rng(d["hos"], "%.0f")])
    return md_table(["start", "form", "PEs", "cells (both modes ran)", "run time OS/SE median", "min", "max",
                     "busiest PE's time OS/SE median (range)", "OS host busy in the region us"], out)


def host_mpi_table(cells):
    one = {}
    for c in cells:
        if c["kind"] == "hmpi":
            one.setdefault((c["n"], c["k"], c["start"], c["mode"]), c)
    keys = sorted({k[:3] for k in one}, key=lambda x: (x[2], x[0], KORDER.index(x[1]) if x[1] in KORDER else 99))
    rows = []
    for (r, k, st) in keys:
        a, o, p = one.get((r, k, st, "se")), one.get((r, k, st, "os")), one.get((r, k, st, "osmpich"))
        if not a:
            continue
        def us(c):
            return f(c["roi_us"]) if c else "-"
        def rt(c):
            return f(c["roi_us"] / a["roi_us"], "%.2f") if (c and c["roi_us"] is not None and a["roi_us"]) else "-"
        ck = "same" if all(c is None or c["checksum"] == a["checksum"] for c in (o, p)) else "DIFF"
        rows.append([st, r, k, us(a), us(o), us(p), rt(o), rt(p),
                     "%s / %s / %s" % (a["host_instrs"], o["host_instrs"] if o else "-", p["host_instrs"] if p else "-"),
                     "%s / %s" % (f(_kev(o, "syscall"), "%d") if o else "-", f(_kev(p, "syscall"), "%d") if p else "-"),
                     "%s / %s" % (f(_kev(o, "interrupt"), "%d") if o else "-", f(_kev(p, "interrupt"), "%d") if p else "-"),
                     "%s / %s" % (f(_kev(o, "context_switch"), "%d") if o else "-",
                                  f(_kev(p, "context_switch"), "%d") if p else "-"), ck])
    head = ["start", "ranks", "kernel", "SE us (threads)", "OS us (threads)", "OS us (MPICH)", "OS/SE threads",
            "OS/SE MPICH", "host instrs SE / OS / MPICH", "syscalls OS / MPICH", "interrupts OS / MPICH",
            "context switches OS / MPICH", "checksum"]
    return md_table(head, rows)


SAME_KEYS = ("roi_cycles", "roi_source", "phase_clock", "pe_instrs", "host_instrs", "pe_rd", "pe_wr", "row_miss",
             "spm", "energy_uj", "checksum")


def same_as(cells, ref_cells, modes):
    """Cells of one set against the same tags of another (a tree change): identical simulated values, or not."""
    ref = {c["tag"]: c for c in ref_cells}
    same, diff = 0, []
    for c in cells:
        if modes and c["mode"] not in modes:
            continue
        r = ref.get(c["tag"])
        if not r:
            continue
        dk = [k for k in SAME_KEYS if c.get(k) != r.get(k)]
        if dk:
            diff.append((c["tag"], [(k, r.get(k), c.get(k)) for k in dk]))
        else:
            same += 1
    return same, diff


def rate(c):
    t = c["row_hits"] + c["row_miss"]
    return "%.0f" % (100.0 * c["row_miss"] / t) if t else "-"


def write_csv(cells, path):
    keys = ["tag", "host", "cpu", "kind", "mem", "n", "mode", "form", "start", "k", "power", "rc", "wall", "boot", "front", "untimed",
            "roi", "post", "back", "rss_mb", "qrss_mb", "instrs", "host_instrs", "pe_instrs", "kips", "utinstr",
            "roi_cycles", "roi_source", "balance", "phase_clock", "latest_pe_end", "pe_cycles_max", "pe_cycles_mean",
            "host_cycles", "pe_ld", "pe_st", "spm", "dma_lines", "pe_rd", "pe_wr", "row_hits", "row_miss", "local",
            "remote", "remote_lat", "mc_rd", "mc_wr", "launch_lat", "pe_span", "skipped_ns", "power_w", "power_s",
            "host_mhz", "dev_mhz", "ref_mhz", "roi_mhz", "roi_us", "global_us", "pe_busy_us", "host_busy_us", "pe_lat",
            "launches", "cold_line",
            "energy_uj", "dyn_uj", "checksum"]
    with open(path, "w") as fh:
        fh.write(",".join(keys) + "\n")
        for c in sorted(cells, key=kkey):
            fh.write(",".join("" if c.get(k) is None else str(c.get(k)).replace(",", ";") for k in keys) + "\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dirs", nargs="+")
    ap.add_argument("--csv")
    ap.add_argument("--speed", action="store_true")
    ap.add_argument("--equivalence", action="store_true")
    ap.add_argument("--host", action="store_true")
    ap.add_argument("--same-as", action="append", default=None, metavar="REFDIR",
                    help="compare every cell with the same cell of this run directory (another tree); repeatable")
    ap.add_argument("--modes", default="", help="with --same-as: only these modes (comma list, e.g. app,appnospm)")
    a = ap.parse_args()
    cells = load_dirs(a.dirs)
    if a.same_as:
        same, diff = same_as(cells, load_dirs(a.same_as), [m for m in a.modes.split(",") if m])
        print("## Same as %s\n\nidentical: %d; different: %d\n" % (" ".join(a.same_as), same, len(diff)))
        for tag, dk in diff:
            print("- %s: %s" % (tag, "; ".join("%s %s -> %s" % x for x in dk)))
        return
    allt = not (a.speed or a.equivalence or a.host)
    if a.csv:
        write_csv(cells, a.csv)
    if a.speed or allt:
        print("## Speed: OS mode against SE mode (power on)\n")
        print(speed_ratio_table(cells) + "\n")
        print("## Speed: every cell (power on)\n")
        print(speed_table(cells, True) + "\n")
        np_ = [c for c in cells if c["kind"] == "co" and not c["power"]]
        if np_:
            print("## Speed: power off\n")
            print(speed_table(cells, False) + "\n")
    if a.host or allt:
        print("## Host alone\n")
        print(host_table(cells) + "\n")
    if a.equivalence or allt:
        same, diff = node_agreement(cells)
        print("## Equivalence: SE mode against OS mode, same configuration\n")
        print("Cells on several nodes with identical simulated results: %d; differing: %d %s\n" %
              (same, len(diff), "; ".join("%s %s" % d for d in diff[:10])))
        if any(c["kind"] == "pe3" for c in cells):
            t, rows = equivalence_pe_table(cells)
            print("### OS/SE by region start, form and PE count\n")
            print(equivalence_summary(rows) + "\n")
            print("### Every PE cell\n")
            print(t + "\n")
        if any(c["kind"] == "hmpi" for c in cells):
            print("### MPI between host ranks (the ranks on ranks + 1 cores)\n")
            print(host_mpi_table(cells) + "\n")
        if any(c["kind"] == "co" for c in cells):
            print(equivalence_table(cells) + "\n")


if __name__ == "__main__":
    main()
