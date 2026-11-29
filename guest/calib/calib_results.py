#!/usr/bin/env python3
"""Results of the kernel event-cost calibration suite (guest/calib), native and simulated, in one format.

usage:
  calib_results.py native DIR          a run_native.sh directory (DIR/machine.txt, DIR/<group>_<run>.log)
  calib_results.py sim DIR             a run_sim.sh directory (DIR/run.json, DIR/<group>_<run>.log: PIMID run logs)
  calib_results.py machine FILE        machine.txt -> JSON
  calib_results.py table FILE.json...  a text table of one or more results files (rows side by side)

Output (JSON, stdout):
  side            native | sim
  machine         the machine record (native) or the run record (sim: CPU model, profile, simulated clock, ...)
  rows[ROW]       median, min, max, n (samples pooled over runs), ops, run_medians, run_spread (max/min of the per-run
                  medians - 1), unit (ns per operation), ghz (clock probed before the row; native), cycles (median x ghz)
                  sim only: cycles_per_op (simulated core cycles between the sample's markers, median),
                  events_per_op {class: count} (median over samples), counters_per_op (kernel_insns, user_insns,
                  tlb_l1_misses, tlb_walks, event_cycles, blocks)
  derived[ROW]    rows computed from others (per-page slopes of fork and exit, differences); same fields where they apply
  skips           rows that could not run, with the reason
  info.sys        what the program saw of its system (kernel, command line, vulnerabilities, CPU flags): for the
                  simulated side this is the guest kernel
Only the standard library is used.
"""
import collections
import json
import os
import re
import statistics as st
import sys

EVENTS = ["lock", "syscall", "sysret", "iret", "exception", "interrupt", "kernel_ret", "kernel_indirect",
          "cr3_write", "invlpg", "swapgs", "xsave", "wrmsr", "verw", "context_switch", "wake", "user_iret", "user_xsave", "user_xrstor", "user_verw",
          "kernel_call"]
USER = ["iret", "xsave", "xrstor", "verw"]   # user_instruction_cycles: the user-mode instances' hardware cost
COUNTERS = ["blocks", "kernel_insns", "user_insns", "tlb_l1_misses", "tlb_walks", "event_cycles"]


def median(v):
    return st.median(v) if v else None


def parse_machine(path):
    m = {"vulnerabilities": {}, "cpus": {}, "cpuidle": [], "nodes": {}}
    if not os.path.exists(path):
        return m
    lines = open(path, errors="replace").read().splitlines()
    inl = False
    lscpu = []
    for l in lines:
        if l == "lscpu_begin":
            inl = True
            continue
        if l == "lscpu_end":
            inl = False
            continue
        if inl:
            lscpu.append(l)
            continue
        k, _, v = l.partition(" ")
        if k == "vuln":
            a, _, b = v.partition(": ")
            m["vulnerabilities"][a] = b
        elif re.match(r"cpu\d+$", k):
            kv = v.split()
            m["cpus"][k] = {kv[i]: kv[i + 1] if i + 1 < len(kv) else "" for i in range(0, len(kv), 2)}
        elif k == "cpuidle":
            m["cpuidle"].append(v)
        elif re.match(r"node\d+$", k):
            m["nodes"][k] = v
        elif k in ("host", "date", "kernel", "kernel_version", "cmdline", "cpu_model", "microcode", "flags_of_interest",
                   "numa_nodes", "thp", "clocksource", "kconfig", "loadavg_before", "loadavg_after", "date_end",
                   "binary", "slurm_job", "chosen", "cpu_family", "smt_control", "boost", "numa_balancing"):
            m[k] = v
        elif k.startswith("OverSubscribe=") or "OverSubscribe=" in l:
            m["slurm_alloc"] = l.strip()
    m["lscpu"] = {a.strip(): b.strip() for a, _, b in (x.partition(":") for x in lscpu) if b}
    return m


def parse_calib_lines(text):
    """the program's CALIB lines -> samples, row summaries, aux, marks, ghz, skips, info"""
    r = {"samples": collections.defaultdict(list), "rows": {}, "aux": collections.defaultdict(dict), "marks": {},
         "ghz": {}, "skips": {}, "info": {}, "sys": {}, "done": None}
    for l in text.splitlines():
        i = l.find("CALIB ")
        if i < 0:
            continue
        f = l[i:].split()
        if len(f) < 2:
            continue
        t = f[1]
        try:
            if t == "sample" and len(f) >= 6:
                r["samples"][f[2]].append((int(f[3]), float(f[4]), int(f[5])))
            elif t == "row" and len(f) >= 8:
                r["rows"][f[2]] = {"median": float(f[3]), "min": float(f[4]), "max": float(f[5]), "n": int(f[6]), "ops": int(f[7])}
            elif t == "aux" and len(f) >= 5:
                r["aux"][f[2]][f[3]] = float(f[4])
            elif t == "mark" and len(f) >= 7:
                r["marks"][int(f[2])] = (f[3], int(f[4]), f[5], int(f[6]))
            elif t == "ghz" and len(f) >= 4:
                r["ghz"][f[2]] = float(f[3])
            elif t == "skip" and len(f) >= 4:
                r["skips"][f[2]] = f[3]
            elif t == "info" and len(f) >= 4:
                r["info"][f[2]] = " ".join(f[3:])
            elif t == "sys" and len(f) >= 3:
                r["sys"][f[2]] = l[i:].split(None, 3)[3] if len(f) >= 4 else ""
            elif t == "done":
                r["done"] = int(f[2]) if len(f) > 2 else 0
        except ValueError:
            pass
    return r


MARK_RE = re.compile(r"\[system\] mark (\d+) cpu (\d+) cycle (\d+):(.*)")


def parse_sim_marks(text):
    out = {}
    for l in text.splitlines():
        m = MARK_RE.search(l)
        if not m:
            continue
        kv = m.group(4).split()
        c = {kv[i]: int(kv[i + 1]) for i in range(0, len(kv) - 1, 2) if kv[i + 1].isdigit()}
        out[int(m.group(1))] = {"cpu": int(m.group(2)), "cycle": int(m.group(3)), "c": c}
    return out


def sample_deltas(parsed, simmarks):
    """per (row, k): cycles and counter deltas between the sample's b and e markers"""
    b, e = {}, {}
    for mid, (row, k, be, ops) in parsed["marks"].items():
        (b if be == "b" else e)[(row, k)] = (mid, ops)
    out = {}
    for key, (mb, ops) in b.items():
        if key not in e:
            continue
        me = e[key][0]
        if mb not in simmarks or me not in simmarks:
            continue
        x, y = simmarks[mb], simmarks[me]
        d = {k: y["c"].get(k, 0) - x["c"].get(k, 0) for k in set(x["c"]) | set(y["c"])}
        d["_cycles"] = y["cycle"] - x["cycle"] if x["cpu"] == y["cpu"] else None
        d["_samecpu"] = x["cpu"] == y["cpu"]
        out[key] = (ops, d)
    return out


def row_clock(g, row):
    """the clock of a row in one run: the mean of the probes before and after it when they agree within 3 %; when they
    do not, None with the flag set (collect() then uses the row's clock in the runs where they agreed); a row with one
    probe takes it"""
    a, b = g.get(row), g.get(row + "@after")
    if a and b:
        return (0.5 * (a + b), False) if abs(a / b - 1) <= 0.03 else (None, True)
    return (a or b, False) if (a or b) else (None, False)


def collect(dirpath, side):
    runs = collections.defaultdict(list)    # row -> [(run, [samples])]
    rowops, aux, skips, ghz, info = {}, collections.defaultdict(dict), {}, collections.defaultdict(list), {}
    auxruns = collections.defaultdict(list)
    sysinfo = {}
    used = {}
    ghz_after = {}
    simrows = collections.defaultdict(list)  # row -> [(ops, delta)]
    bad = []
    files = sorted(f for f in os.listdir(dirpath) if re.match(r".+_\d+\.log$", f))
    for f in files:
        run = int(re.search(r"_(\d+)\.log$", f).group(1))
        text = open(os.path.join(dirpath, f), errors="replace").read()
        p = parse_calib_lines(text)
        if p["done"] is None and not p["skips"]:
            bad.append(f)
        info.update(p["info"])
        sysinfo.update(p["sys"])
        for row, s in p["samples"].items():
            v = [x[1] for x in s if x[0] >= 0]
            if v:
                gr, unsteady = row_clock(p["ghz"], row)
                ghz_after[(row, run)] = p["ghz"].get(row + "@after")
                runs[row].append((run, v, gr))
                rowops[row] = s[-1][2]
                if unsteady:
                    aux[row]["clock_unsteady_runs"] = aux[row].get("clock_unsteady_runs", 0) + 1
        for row, kv in p["aux"].items():
            for k, v in kv.items():
                if "_ghz" in k:   # a clock per run (pipex's clock after wake-ups): the median over the runs
                    auxruns[(row, k)].append(v)
                    aux[row][k] = median(auxruns[(row, k)])
                else:
                    aux[row][k] = v
        skips.update(p["skips"])
        for row, g in p["ghz"].items():
            if not row.endswith("@after") and row_clock(p["ghz"], row)[0]:
                ghz[row].append(row_clock(p["ghz"], row)[0])
        for row, r in p["rows"].items():   # rows without samples (tickgap): keep the summary
            if row not in runs:
                runs[row].append((run, [r["median"]], row_clock(p["ghz"], row)[0]))
                rowops[row] = r["ops"]
        if side == "sim":
            # the event costs the plugin actually used (its settings line), checked against the run record below
            m = re.search(r"\[system\] kernel event cycles:((?: [a-z_0-9]+ \d+)+)", text)
            if m:
                kv = m.group(1).split()
                used[f] = {kv[i]: int(kv[i + 1]) for i in range(0, len(kv) - 1, 2)}
            else:
                used[f] = None
            m = re.search(r"\[system\] user-mode instruction cycles:((?: [a-z_0-9]+ \d+)+)", text)
            if m:
                kv = m.group(1).split()
                info["user_cycles_used"] = {"user_" + kv[i]: int(kv[i + 1]) for i in range(0, len(kv) - 1, 2)}
            sm = parse_sim_marks(text)
            for (row, k), (ops, d) in sample_deltas(p, sm).items():
                if k >= 0:
                    simrows[row].append((ops, d))
    # a run whose two probes disagreed (the probe itself caught a clock change) takes the row's median clock over the
    # runs whose probes agreed, or the probe after the row when no run agreed
    for row, rl in runs.items():
        good = [gr for _, _, gr in rl if gr]
        for i, (run, v, gr) in enumerate(rl):
            if not gr:
                rl[i] = (run, v, median(good) if good else ghz_after.get((row, run)))
    rows = {}
    for row, rl in runs.items():
        allv = [x for _, v, _ in rl for x in v]
        meds = [median(v) for _, v, _ in rl]
        e = {"unit": "ns_per_op", "ops": rowops.get(row), "n": len(allv), "median": median(allv), "min": min(allv),
             "max": max(allv), "run_medians": meds, "run_spread": (max(meds) / min(meds) - 1) if min(meds) > 0 else None,
             "aux": aux.get(row, {})}
        g = ghz.get(row)
        if g:
            e["ghz"] = median(g)
        if all(gr for _, _, gr in rl):
            # cycles at the clock probed right before the row in the same run (frequency scaling moves it between runs)
            cyc = [x * gr for _, v, gr in rl for x in v]
            cmeds = [median(v) * gr for _, v, gr in rl]
            e["cycles"] = median(cyc)
            e["cycles_min"], e["cycles_max"] = min(cyc), max(cyc)
            e["cycles_run_medians"] = cmeds
            e["cycles_run_spread"] = (max(cmeds) / min(cmeds) - 1) if min(cmeds) > 0 else None
            e["ghz_runs"] = [gr for _, _, gr in rl]
        if side == "sim" and simrows.get(row):
            sl = simrows[row]
            cyc = [d["_cycles"] / ops for ops, d in sl if d["_cycles"] is not None and ops]
            e["cycles_per_op"] = median(cyc) if cyc else None
            e["cycles_per_op_min"] = min(cyc) if cyc else None
            e["cycles_per_op_max"] = max(cyc) if cyc else None
            e["events_per_op"] = {k: median([d.get(k, 0) / ops for ops, d in sl]) for k in EVENTS}
            e["counters_per_op"] = {k: median([d.get(k, 0) / ops for ops, d in sl]) for k in COUNTERS}
            e["marked_samples"] = len(sl)
        rows[row] = e
    for row in aux:
        if row not in rows:
            rows.setdefault(row, {"aux": aux[row]})
    info["sys"] = sysinfo
    if side == "sim":
        info["event_cycles_used"] = used
    return rows, skips, ghz, info, bad


def derive(rows):
    """per-page slopes and differences; fields scale like the rows they come from"""
    d = {}
    def lin(name, a, b, wa, wb, per=1.0):
        if a not in rows or b not in rows or rows[a].get("median") is None or rows[b].get("median") is None:
            return
        A, B = rows[a], rows[b]
        e = {"unit": "ns_per_op", "from": "%s*%g + %s*%g, per %g" % (a, wa, b, wb, per),
             "median": (wa * A["median"] + wb * B["median"]) / per}
        if A.get("cycles") is not None and B.get("cycles") is not None:
            e["cycles"] = (wa * A["cycles"] + wb * B["cycles"]) / per
        if A.get("cycles_per_op") is not None and B.get("cycles_per_op") is not None:
            e["cycles_per_op"] = (wa * A["cycles_per_op"] + wb * B["cycles_per_op"]) / per
        if "events_per_op" in A and "events_per_op" in B:
            e["events_per_op"] = {k: (wa * A["events_per_op"].get(k, 0) + wb * B["events_per_op"].get(k, 0)) / per for k in EVENTS}
            e["counters_per_op"] = {k: (wa * A["counters_per_op"].get(k, 0) + wb * B["counters_per_op"].get(k, 0)) / per for k in COUNTERS}
        d[name] = e
    ps = rows.get("fork_small", {}).get("aux", {}).get("pages")
    pl = rows.get("fork_large", {}).get("aux", {}).get("pages")
    if ps and pl and pl > ps:
        lin("forkpage", "fork_large", "fork_small", 1, -1, pl - ps)
        lin("exitwaitpage", "exitwait_large", "exitwait_small", 1, -1, pl - ps)
    lin("tlbwalk", "chase_4k", "chase_dense", 1, -1)
    lin("fault_alloc_clear", "fault", "zfault", 1, -1)
    lin("cow_copy", "cowfault", "wpfault", 1, -1)
    for t in ("1", "3", "7"):
        lin("shoot_mprot1_t" + t, "mprot1_t" + t, "mprot1", 1, -1)
        lin("shoot_dontneed1_t" + t, "dontneed1_t" + t, "dontneed1", 1, -1)
    return d


def table(files):
    res = [json.load(open(f)) for f in files]
    names = []
    for r in res:
        for k in list(r["rows"]) + list(r.get("derived", {})):
            if k not in names:
                names.append(k)
    hdr = "%-22s" % "row" + "".join("%26s" % (os.path.basename(os.path.dirname(os.path.abspath(f))))[-25:] for f in files)
    print(hdr)
    for k in names:
        line = "%-22s" % k
        for r in res:
            e = r["rows"].get(k) or r.get("derived", {}).get(k)
            if not e or e.get("median") is None:
                line += "%26s" % "-"
            elif r["side"] == "sim" and e.get("cycles_per_op") is not None:
                line += "%26s" % ("%.1f ns %.0f cyc" % (e["median"], e["cycles_per_op"]))
            elif e.get("cycles") is not None and e.get("cycles_run_spread") is not None:
                line += "%26s" % ("%.1f ns %.0f cyc %+.0f%%" % (e["median"], e["cycles"], 100 * e["cycles_run_spread"]))
            elif e.get("cycles") is not None:
                line += "%26s" % ("%.1f ns %.0f cyc" % (e["median"], e["cycles"]))
            else:
                sp = e.get("run_spread")
                line += "%26s" % ("%.1f ns %s" % (e["median"], "(%+.1f%%)" % (100 * sp) if sp is not None else ""))
        print(line)


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    mode = sys.argv[1]
    if mode == "machine":
        json.dump(parse_machine(sys.argv[2]), sys.stdout, indent=1, sort_keys=True)
        print()
        return 0
    if mode == "table":
        table(sys.argv[2:])
        return 0
    d = sys.argv[2]
    rows, skips, ghz, info, bad = collect(d, mode)
    out = {"side": mode, "info": info, "rows": rows, "derived": derive(rows), "skips": skips, "incomplete_logs": bad}
    if mode == "native":
        out["machine"] = parse_machine(os.path.join(d, "machine.txt"))
    else:
        p = os.path.join(d, "run.json")
        out["machine"] = json.load(open(p)) if os.path.exists(p) else {}
        want = out["machine"].get("event_cycles")
        bad_settings = []
        for f, u in info.get("event_cycles_used", {}).items():
            if u is None:
                bad_settings.append("%s: no settings line" % f)
            elif want and any(int(round(want.get(k, 0))) != u.get(k) for k in want):
                bad_settings.append("%s: the plugin used %s" % (f, u))
        out["settings_check"] = "ok" if not bad_settings else bad_settings
    json.dump(out, sys.stdout, indent=1, sort_keys=True)
    print()
    return 0


if __name__ == "__main__":
    sys.exit(main())
