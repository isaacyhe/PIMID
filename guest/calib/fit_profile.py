#!/usr/bin/env python3
"""Fit the kernel event costs of PIMID's OS mode (the event_cycles of an os record) to native measurements.

usage: fit_profile.py --native NATIVE.json [--check OTHER.json ...] --sim SIM.json [options]
  --native FILE   calib_results.py output of the machine the profile is fitted against (the targets)
  --check FILE    further native results, printed beside the fit as cross-checks (not fitted)
  --sim FILE      calib_results.py output of a simulated run of the same suite (best: --profile zero; any profile
                  works, the charged event cycles are taken out per row)
  --target T      cycles (default): native ns x the clock probed before the row, compared with simulated core cycles;
                  ns: native ns x the simulated clock (the profile then reproduces wall time at that clock)
  --spec FILE     JSON fit specification (default: DEFAULT_SPEC below): parameters (each a set of event classes with
                  fixed shares), fixed classes, fitted rows and weights, prior strength
  --name NAME     the profile's name (printed)
  --template FILE the profile file to fill (default: --out itself, the shipped profile: its comments, cpu_models,
                  fallback and host_preset are kept)
  --out FILE      write the profile there (params/os/profiles/NAME.yaml): the fitted event_cycles and the facts of the fit
  --json FILE     write the fit (parameters, rows, residuals, leave-one-out ranges) as JSON
  --wake-runs F,..  the wake loop: calib_results.py results of the suite's wake rows (group entry) rerun with this fit's
                  other costs and a wake cost each (any order). The wake cost written is the next step toward the
                  native wake rows (secant on the last two runs; one run: the shortfall over its wake-ups per
                  operation), or the cost of the run that already meets them ("wake loop: converged"). Without it the
                  wake cost is 0: the first loop run.
  --wake-tol X    the wake loop's tolerance on the wake rows' mean relative error (default 0.01)

The wake cost (os record wake: waiting time when a halted CPU is woken) is not in the linear system. A row whose CPUs
halt and wake (pipex) overlaps the two CPUs' work, so its time is not the sum of the costs charged on both, and the
wake-ups per operation grow with the wake cost (a later wake gives the other side time to halt). The wake cost is
therefore fitted in a closed loop on the wake rows: the suite's entry group is rerun with the other fitted costs and a
trial wake cost until its simulated pipex meets the native one (--wake-runs).

Model (the method of the PIM-SS calibration, generalised): for every row r,
  simulated cycles(r) = base(r) + sum over event classes k of count_k(r) x C_k
where base(r) and count_k(r) are per operation, from the simulated run's markers (base = the row's cycles minus the
event cycles that run charged). The parameters are fitted by non-negative least squares on the relative error
(simulated / native - 1) over the fitted rows, with a weak pull of each parameter toward its prior (a hardware
anchor measured in user mode, where one exists). Rows not fitted are printed as checks. Only the standard library is used.
"""
import argparse
import json
import math
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
PRICED = ["lock", "syscall", "sysret", "iret", "exception", "interrupt", "kernel_ret", "kernel_indirect",
          "cr3_write", "invlpg", "swapgs", "xsave", "wrmsr", "verw", "context_switch", "wake"]

DEFAULT_SPEC = {
    # a parameter prices its classes in fixed shares (SYSCALL and SYSRET always come in pairs on the rows, so only
    # their sum is determined; SWAPGS comes with every user entry and exit and is folded into the entry costs)
    "params": {
        "syscall_path": {"syscall": 0.5, "sysret": 0.5},
        "iret": {"iret": 1.0},
        "exception": {"exception": 1.0},
        "interrupt": {"interrupt": 1.0},
        "kernel_ret": {"kernel_ret": 1.0},
        "cr3_write": {"cr3_write": 1.0},
        "invlpg": {"invlpg": 1.0},
        "xsave": {"xsave": 1.0},
        # a context switch (a CR3 write that loads another page-table root): the switch work no other class carries
        "context_switch": {"context_switch": 1.0},
    },
    "fixed": {"lock": 0, "kernel_indirect": 0, "swapgs": 0, "wrmsr": 0, "verw": 0},
    # priors from user-mode instruction rows: parameter -> [[native row, sim row, weight], ...]; prior = native - sim,
    # where sim is the row's simulated cycles without the user-mode instruction cycles its run charged (the core model's
    # own cost of the instruction), so the prior is the instruction's hardware cost beyond the core model
    "priors": {
        "iret": [["iretq", "iretq", 1.0]],
        "xsave": [["xsave", "xsave", 0.5], ["xrstor", "xrstor", 0.5]],
    },
    # priors in cycles from published hardware data, for classes no user-mode row measures:
    #   cr3_write 100: "Moves to CR3 are on the order of a hundred cycles" (Linux kernel documentation, x86 Page Table
    #     Isolation, Documentation/arch/x86/pti.rst);
    #   interrupt 690: on Sapphire Rapids a user interrupt spends 424 cycles from the last instruction before it to the
    #     first step of its delivery (pipeline flush and microcode) and at least 262 more in notification and delivery
    #     (Aydogmus et al., "Extended User Interrupts (xUI)", ASPLOS 2025, Sec. 3 and Fig. 2): about 690 cycles for the
    #     hardware part of delivering an interrupt.
    "fixed_priors": {"cr3_write": 100.0, "interrupt": 690.0},
    # kernel_ret prior: the cost of the native kernel's return thunk (retsafe - retplain) when the native machine
    # reports the SRSO Safe RET mitigation, else 0
    "kernel_ret_prior": "srso",
    "prior_strength": 0.05,       # weight of a prior row, relative to one fitted row at 100 % error per prior value
    # Fitted: the rows whose cost is dominated by kernel entries and exits (every row has at least one per operation
    # and no page clear or copy), and the context-switch row yield (two processes on one CPU: yield switches on nearly
    # every call). Checks: everything else, among them
    #   pipe (two processes on one CPU through a pipe: the native kernel's sleep and wake-up accounting in its control
    #   groups, which the guest kernel does not do, has no event of its own in the guest; guest/calib/README.md),
    #   fault, cowfault, dontneed1 (a page clear or copy per operation: the REP-string and memory models), fork, exit and
    #   the per-page mm rows (kernel paths with no entry per page), mapunmap1 (its cost depends on whether the new mapping
    #   merges with a neighbouring one), the shootdown rows (several CPUs), the user-mode hw rows.
    "fit_rows": {"syscall": 1, "syscall_ni": 1, "sig": 1, "yield": 1, "zfault": 1, "wpfault": 1, "mprot1": 1},
    # The wake rows, fitted for the wake cost in the closed loop (--wake-runs): pipex, a pipe round trip with the peer
    # on another CPU; both sides halt and are woken. Its native value must be measured with both CPUs' clocks held
    # (guest/calib/run_native.sh --clock hold, the default): the simulator has no frequency governor.
    "wake_rows": {"pipex": 1},
    # rows with no cycles per operation (the gaps a busy loop sees); printed with the native and the simulated values
    "native_only": ["tickgap"],
}


def solve_ls(A, b):
    """least squares by normal equations (small, well-scaled systems), Gaussian elimination with pivoting"""
    n = len(A[0]) if A else 0
    M = [[sum(A[r][i] * A[r][j] for r in range(len(A))) for j in range(n)] for i in range(n)]
    v = [sum(A[r][i] * b[r] for r in range(len(A))) for i in range(n)]
    for i in range(n):
        M[i][i] += 1e-12
    for c in range(n):
        p = max(range(c, n), key=lambda r: abs(M[r][c]))
        M[c], M[p] = M[p], M[c]
        v[c], v[p] = v[p], v[c]
        if abs(M[c][c]) < 1e-300:
            continue
        for r in range(c + 1, n):
            f = M[r][c] / M[c][c]
            for k in range(c, n):
                M[r][k] -= f * M[c][k]
            v[r] -= f * v[c]
    x = [0.0] * n
    for c in range(n - 1, -1, -1):
        s = v[c] - sum(M[c][k] * x[k] for k in range(c + 1, n))
        x[c] = s / M[c][c] if abs(M[c][c]) > 1e-300 else 0.0
    return x


def nnls(A, b, iters=200):
    """Lawson-Hanson non-negative least squares"""
    n = len(A[0])
    x = [0.0] * n
    P = []
    def grad(x):
        r = [b[i] - sum(A[i][j] * x[j] for j in range(n)) for i in range(len(A))]
        return [sum(A[i][j] * r[i] for i in range(len(A))) for j in range(n)]
    for _ in range(iters):
        w = grad(x)
        cand = [j for j in range(n) if j not in P and w[j] > 1e-12]
        if not cand:
            break
        P.append(max(cand, key=lambda j: w[j]))
        while True:
            sub = solve_ls([[A[i][j] for j in P] for i in range(len(A))], b)
            z = [0.0] * n
            for k, j in enumerate(P):
                z[j] = sub[k]
            if all(z[j] > 0 for j in P):
                x = z
                break
            alpha = min(x[j] / (x[j] - z[j]) for j in P if z[j] <= 0 and x[j] - z[j] != 0) if any(z[j] <= 0 for j in P) else 1.0
            x = [x[j] + alpha * (z[j] - x[j]) for j in range(n)]
            P = [j for j in P if x[j] > 1e-12]
    return x


def row_of(res, name):
    return res["rows"].get(name) or res.get("derived", {}).get(name)


def target(nat, name, mode, fsim):
    e = row_of(nat, name)
    if not e or e.get("median") is None:
        return None
    if mode == "cycles":
        if e.get("cycles") is not None:
            return e["cycles"]
        g = nat["rows"].get(name, {}).get("ghz")
        return e["median"] * g if g else None
    return e["median"] * fsim


def user_cycles(sim, e):
    """the user-mode instruction cycles (user_instruction_cycles) a row's run charged per operation"""
    user = sim.get("info", {}).get("user_cycles_used", {})
    return sum(e.get("events_per_op", {}).get(k, 0.0) * v for k, v in user.items())


def sim_base(sim, name):
    """the row's simulated cycles without the kernel event cycles its run charged; the user-mode instruction cycles
    (user_instruction_cycles: hardware, not fitted) stay in the base"""
    e = row_of(sim, name)
    if not e or e.get("cycles_per_op") is None or "events_per_op" not in e:
        return None, None
    charged = e.get("counters_per_op", {}).get("event_cycles", 0.0) or 0.0
    charged -= user_cycles(sim, e)
    return e["cycles_per_op"] - charged, e["events_per_op"]


def fit(spec, nat, sim, mode, drop=None):
    fsim = (sim.get("machine", {}).get("freq_mhz") or 2000.0) / 1000.0
    pnames = list(spec["params"])
    fixed = spec.get("fixed", {})
    rows = []
    for r, w in spec["fit_rows"].items():
        if r == drop:
            continue
        T = target(nat, r, mode, fsim)
        base, ev = sim_base(sim, r)
        if T is None or base is None or T <= 0:
            continue
        coef = [sum(sh * ev.get(k, 0.0) for k, sh in spec["params"][p].items()) / T for p in pnames]
        fixc = sum(v * ev.get(k, 0.0) for k, v in fixed.items())
        rows.append((r, w, coef, 1.0 - (base + fixc) / T))
    A = [[math.sqrt(w) * c for c in coef] for _, w, coef, _ in rows]
    b = [math.sqrt(w) * y for _, w, _, y in rows]
    pri = priors(spec, nat, sim, mode, fsim)
    lam = spec.get("prior_strength", 0.05)
    for i, p in enumerate(pnames):
        pv = pri.get(p)
        scale = max(pv, 50.0) if pv is not None else 1000.0
        strength = lam if pv is not None else lam * 0.01
        rowp = [0.0] * len(pnames)
        rowp[i] = math.sqrt(strength) / scale
        A.append(rowp)
        b.append(math.sqrt(strength) * (pv or 0.0) / scale)
    x = nnls(A, b) if rows else [0.0] * len(pnames)
    return dict(zip(pnames, x)), rows, pri, fsim


def priors(spec, nat, sim, mode, fsim):
    out = {p: float(v) for p, v in spec.get("fixed_priors", {}).items() if p in spec["params"]}
    for p, lst in spec.get("priors", {}).items():
        acc, wsum = 0.0, 0.0
        for nrow, srow, w in lst:
            T = target(nat, nrow, mode, fsim)
            s = row_of(sim, srow)
            if T is None or not s or s.get("cycles_per_op") is None:
                continue
            acc += w * max(0.0, T - (s["cycles_per_op"] - user_cycles(sim, s)))
            wsum += w
        if wsum:
            out[p] = acc / wsum
    if spec.get("kernel_ret_prior") == "srso" and "kernel_ret" in spec["params"]:
        srso = nat.get("machine", {}).get("vulnerabilities", {}).get("spec_rstack_overflow", "")
        if "Safe RET" in srso:
            a, bb = target(nat, "retsafe", mode, fsim), target(nat, "retplain", mode, fsim)
            if a is not None and bb is not None:
                out["kernel_ret"] = max(0.0, a - bb)
        else:
            out["kernel_ret"] = 0.0
    return out


def classes(spec, x):
    C = {k: 0.0 for k in PRICED}
    for k, v in spec.get("fixed", {}).items():
        C[k] = float(v)
    for p, shares in spec["params"].items():
        for k, sh in shares.items():
            C[k] += sh * x[p]
    return C


def predict(sim, name, C):
    base, ev = sim_base(sim, name)
    if base is None:
        return None, None
    return base, base + sum(ev.get(k, 0.0) * C[k] for k in PRICED)


def wake_loop(spec, nat, paths, mode, fsim, tol):
    """the closed-loop runs of the wake rows -> (next wake cost, converged, points); a point per run: (wake cost used,
    mean relative error of the wake rows, mean wake-ups per operation, {row: (simulated, native)})"""
    rows = spec.get("wake_rows", {})
    pts = []
    for p in paths:
        res = json.load(open(p))
        used = res.get("info", {}).get("event_cycles_used", {})   # per log file: the plugin's settings line
        ws_ = sorted({float(u.get("wake", 0) or 0) for u in used.values() if isinstance(u, dict)}) or [float(used.get("wake", 0) or 0)]
        if len(ws_) > 1:
            print("# wake loop: %s ran with different wake costs %s; the first is used" % (p, ws_))
        W = ws_[0]
        err, nw, ws, per = 0.0, 0.0, 0.0, {}
        for r, w in rows.items():
            T = target(nat, r, mode, fsim)
            e = row_of(res, r)
            S = e.get("cycles_per_op") if e else None
            if T is None or S is None:
                continue
            per[r] = (S, T)
            err += w * (S / T - 1.0)
            nw += w * (e.get("events_per_op", {}).get("wake", 0.0) or 0.0)
            ws += w
        if ws:
            pts.append((W, err / ws, nw / ws, per))
    if not pts:
        return 0.0, False, pts
    last = pts[-1]
    if abs(last[1]) <= tol:
        return last[0], True, pts
    two = sorted(pts, key=lambda q: abs(q[1]))[:2]
    if len(two) == 2 and abs(two[0][1] - two[1][1]) > 1e-9 and abs(two[0][0] - two[1][0]) > 1e-9:
        (w0, e0, _, _), (w1, e1, _, _) = two
        nxt = w1 - e1 * (w1 - w0) / (e1 - e0)
    else:   # one run: the shortfall over its wake-ups per operation
        W, e, n, per = last
        short = [(T - S) / max(n, 1.0) for S, T in per.values()]
        nxt = W + sum(short) / len(short)
    return max(0.0, nxt), False, pts


def write_profile(path_in, path_out, C, facts):
    """the profile file path_in (its comments, cpu_models, fallback, host_preset kept) with the fitted event_cycles and,
    in place of its line about fit_profile.py, the facts of the fit"""
    out, inside, placed, skipping = [], False, False, False
    for line in open(path_in).read().splitlines():
        # the template's line about fit_profile.py, or an earlier fit's facts, and every comment line after it in the
        # header (an earlier fit's further notes) give way to this fit's facts
        if line.startswith("#") and ("fit_profile.py writes the values" in line or line.startswith("# Fitted")):
            skipping = True
            if not placed:
                out.extend(facts)
                placed = True
            continue
        if skipping and line.startswith("#"):
            continue
        skipping = False
        if line.startswith("event_cycles:"):
            inside = True
            out.append(line)
            continue
        if inside and line.startswith("  ") and ":" in line:
            k = line.split(":")[0].strip()
            if k in C:
                out.append("  %s: %d" % (k, int(round(C[k]))))
                continue
        if inside and line and not line.startswith(" "):
            inside = False
        if not placed and not line.startswith("#"):
            out.extend(facts)
            placed = True
        out.append(line)
    os.makedirs(os.path.dirname(os.path.abspath(path_out)), exist_ok=True)
    open(path_out, "w").write("\n".join(out) + "\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--native", required=True)
    ap.add_argument("--check", action="append", default=[])
    ap.add_argument("--sim", required=True)
    ap.add_argument("--target", choices=["cycles", "ns"], default="cycles")
    ap.add_argument("--spec")
    ap.add_argument("--name", default="fitted")
    ap.add_argument("--template", help="the profile file to fill (default: --out itself, a shipped profile)")
    ap.add_argument("--out", help="write the profile there (params/os/profiles/NAME.yaml)")
    ap.add_argument("--json")
    ap.add_argument("--wake-runs", default="")
    ap.add_argument("--wake-tol", type=float, default=0.01)
    a = ap.parse_args()
    spec = json.load(open(a.spec)) if a.spec else DEFAULT_SPEC
    nat = json.load(open(a.native))
    sim = json.load(open(a.sim))
    checks = [json.load(open(f)) for f in a.check]
    x, rows, pri, fsim = fit(spec, nat, sim, a.target)
    C = classes(spec, x)
    wake_paths = [p for p in a.wake_runs.split(",") if p]
    W, conv, wpts = wake_loop(spec, nat, wake_paths, a.target, fsim, a.wake_tol)
    C["wake"] = W
    wake_sim = {}
    if spec.get("wake_rows"):
        print("# wake loop on %s (cost in cycles; error = simulated / native - 1, mean over the wake rows):" % ", ".join(spec["wake_rows"]))
        for i, (w, e, n, per) in enumerate(wpts):
            print("#   run %d: wake %.0f  error %+.3f  wake-ups per operation %.2f  %s" % (i + 1, w, e, n,
                  "  ".join("%s %.0f / %.0f" % (r, S, T) for r, (S, T) in per.items())))
        if wpts:
            wake_sim = wpts[-1][3] if conv else {}
        print("# wake loop: %s, wake %.0f" % ("converged" if conv else ("next run" if wpts else "first run (no loop run yet)"), W))

    # leave-one-row-out: how much each parameter depends on a single row
    loo = {p: [x[p], x[p]] for p in x}
    for r in spec["fit_rows"]:
        xr, _, _, _ = fit(spec, nat, sim, a.target, drop=r)
        for p in xr:
            loo[p][0] = min(loo[p][0], xr[p])
            loo[p][1] = max(loo[p][1], xr[p])

    m = nat.get("machine", {})
    print("# fit target: %s on %s (%s), kernel %s; simulated clock %.3f GHz, guest CPU model %s"
          % (a.target, m.get("cpu_model", "?"), m.get("host", "?"), m.get("kernel", "?"), fsim, sim.get("machine", {}).get("cpu_model", "?")))
    print("%-16s %10s %10s %22s" % ("parameter", "cycles", "prior", "leave-one-row-out"))
    for p in x:
        pv = pri.get(p)
        print("%-16s %10.1f %10s %10.1f .. %-10.1f" % (p, x[p], "%.1f" % pv if pv is not None else "-", loo[p][0], loo[p][1]))
    print("event_cycles: " + " ".join("%s %d" % (k, round(C[k])) for k in PRICED))
    names = []
    for res in [sim, nat] + checks:
        for k in list(res["rows"]) + list(res.get("derived", {})):
            if k not in names:
                names.append(k)
    hdr = "%-20s %10s %10s %10s %7s %-6s" % ("row", "base_cyc", "fit_cyc", "target", "ratio", "role")
    hdr += "".join(" %12s" % ("check%d" % (i + 1)) for i in range(len(checks)))
    print(hdr)
    out_rows = []
    for r in names:
        base, pred = predict(sim, r, C)
        T = target(nat, r, a.target, fsim)
        if base is None and T is None:
            continue
        role = "fit" if r in spec["fit_rows"] else ("wake" if r in spec.get("wake_rows", {}) else "check")
        if r in wake_sim:   # a wake row: the closed loop's simulated value, not the linear model's
            pred = wake_sim[r][0]
        line = "%-20s %10s %10s %10s %7s %-6s" % (r, "%.0f" % base if base is not None else "-", "%.0f" % pred if pred is not None else "-",
                                                   "%.0f" % T if T is not None else "-",
                                                   "%.2f" % (pred / T) if pred is not None and T else "-", role)
        cks = []
        for c in checks:
            tc = target(c, r, a.target, fsim)
            cks.append(tc)
            line += " %12s" % ("%.0f" % tc if tc is not None else "-")
        print(line)
        out_rows.append({"row": r, "base": base, "fit": pred, "target": T, "role": role, "checks": cks})
    for r in spec.get("native_only", []):
        e, g = row_of(nat, r), row_of(sim, r)
        if e and e.get("median") is not None:
            print("%-20s %10s %10s %10s %7s %-6s  native %.0f ns (%s); simulated %s"
                  % (r, "-", "-", "-", "-", "check", e["median"], ", ".join("%s %.1f" % kv for kv in sorted(e.get("aux", {}).items())[:3]),
                     "%.0f ns (%s)" % (g["median"], ", ".join("%s %.1f" % kv for kv in sorted(g.get("aux", {}).items())[:3]))
                     if g and g.get("median") is not None else "-"))
    fitted = [o for o in out_rows if o["role"] == "fit" and o["fit"] and o["target"]]
    if fitted:
        err = [abs(o["fit"] / o["target"] - 1) for o in fitted]
        print("# fitted rows: %d, median |error| %.1f %%, largest %.1f %%" % (len(err), 100 * sorted(err)[len(err) // 2], 100 * max(err)))
    if a.json:
        json.dump({"params": x, "priors": pri, "event_cycles": C, "rows": out_rows, "leave_one_out": loo,
                   "target": a.target, "sim_clock_ghz": fsim, "spec": spec,
                   "wake_loop": {"converged": conv, "wake": W, "runs": [{"wake": w, "error": e, "wakeups_per_op": n,
                                 "rows": {r: {"sim": S, "native": T} for r, (S, T) in per.items()}} for w, e, n, per in wpts]}},
                  open(a.json, "w"), indent=1, sort_keys=True)
    if a.out:
        vul = m.get("vulnerabilities", {})
        sm = sim.get("machine", {})
        err = sorted(abs(o["fit"] / o["target"] - 1) for o in fitted)
        facts = [
            "# Fitted %s (target %s) against the %s under Linux %s (spectre_v2: %s; spec_rstack_overflow: %s), on the host"
            % (time.strftime("%Y-%m-%d"), a.target, m.get("cpu_model", "?"), m.get("kernel", "?"), vul.get("spectre_v2", "?"), vul.get("spec_rstack_overflow", "?")),
            "# preset %s at %.0f MHz with the guest CPU model %s. Fitted rows: %s; median error %.1f %%, largest %.1f %%."
            % (sm.get("host_preset") or "none", fsim * 1000, sm.get("cpu_model", "?"), ", ".join(o["row"] for o in fitted),
               100 * err[len(err) // 2] if err else 0.0, 100 * err[-1] if err else 0.0),
        ]
        if spec.get("wake_rows") and wpts:
            facts.append("# Wake cost fitted in a closed loop on %s (native with the clocks held): %s after %d runs, error %+.1f %%."
                         % (", ".join(spec["wake_rows"]), "converged" if conv else "not converged", len(wpts), 100 * wpts[-1][1]))
        write_profile(a.template or a.out, a.out, C, facts)
        print("# wrote %s" % a.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
