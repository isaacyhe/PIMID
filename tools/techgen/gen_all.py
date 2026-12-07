#!/usr/bin/env python3
"""PIMID 1.14.9: CACTI device tables at 7, 10, 14, 22, 32, 45, 65 and 90 nm from the PTM cards (
PTM bulk at 22-90 nm, PTM-MG FinFET at 14, 10 and 7 nm), measured by measure.py in Xyce.

gen_all.py [--fin-pitch drawn|ptm] ITRS_DIR OUT_DIR   (run in techgen/, beside n<node><cls>.json and ./fo4h)

Per node the template is CACTI's ITRS table of that node (22 nm's for 7, 10 and 14).
--fin-pitch chooses the fin pitch fp that divides every FinFET per-fin capacitance and current into per-um values
and sizes the 6T SRAM cell's transistor widths (simulation.fin_pitch; 22-90 nm bulk tables are unaffected):
- drawn (default): fp(N) = 0.027 um x F_geo(N) / F_geo(7) at 7, 10 and 14 nm (27.0, 32.3 and 38.2 nm), matching
  ASAP7's layout geometry at F_geo; writes OUT_DIR/{7,10,14,22,32,45,65,90}nm.dat.
- ptm: each PTM-MG card's own fin pitch (fpitch_um: 22, 28 and 32 nm at 7, 10 and 14 nm); writes the three FinFET
  tables into OUT_DIR/ptm_fin/{7,10,14}nm.dat.

Columns:
- hp and lstp: the measured PTM HP and LP/LSTP devices, per um of footprint (FinFET: fp) or of W (bulk):
  C_g_ideal = gate charge's part proportional to L ((2L) - (L)), C_fringe = (Cgg(L) - 1.2 C_g_ideal) / 3 (CACTI's
  gate_C counts C_g_ideal + C_overlap(0.2 C_g_ideal) + 3 C_fringe), I_on = Idsat at |Vgs| = |Vds| = Vdd, I_off and
  I_g_on at 300-400 K, Vth by constant current (100 nA x W/L), lch_lk_rdc = Ioff(1.1 L) / Ioff(L), n2p = Idsat_n/p,
  l_phy = l_elec = the card's L, C_ox = C_g_ideal / l_phy, and nmos_effective_resistance_multiplier fitted so CACTI's
  own FO4 (parameter.cc) equals the measured FO4 (rise/fall mean).
- A class no PTM card covers (lop everywhere; lstp at 65 and 90 nm) is the template's ITRS column scaled by the node's
  measured hp correction, quantity by quantity (PTM hp / ITRS hp; Vth by the difference).
- Held from the template: junction capacitances at the bulk nodes (0 at the FinFET nodes: the cards carry none),
  t_ox, Mobility_n, Vdsat, gmp_to_gmn_multiplier, the DRAM columns and cells, CAM cells, TSVs, the
  sense amplifier and layout overheads. At 7, 10 and 14 nm the SRAM cell is ASAP7's 122 cell (pass gate 2 fins,
  pull-up 1, pull-down 2) at the chosen fin pitch fp, 190.075 F^2 at F_geo (its definition), aspect 2.5; logic_scaling
  and core_tx_density continue 22 nm's per-F rule at F_geo.

Wire rows (1.14.13; 22-90 nm keep the template's rows):
- 7 nm: ASAP7's published stack (BSD-3, OpenROAD-flow-scripts flow/platforms/asap7; the tech LEF's pitch and minimum
  width, setRC.tcl's extracted resistance and capacitance per layer, class targets local = mean of M2/M3, semi-global
  = mean of M4/M5, global = mean of M8/M9). The wire pitch is the layer pitch; the cross-section is an
  effective-conductor fit: barrier and dishing 0 (the extracted R already holds the barrier), aspect ratio from R,
  fringe capacitance from C minus CACTI's vertical and sidewall terms at Miller 1, and ILD = the 22 nm row's ILD x
  F_geo(7)/22. Resistivity, alpha scatter, the two dielectric constants and the Miller value stay at the 22 nm row's.
- 10 and 14 nm: each wire quantity interpolated between the 22 nm table and the ASAP7 anchor, log-linear in F_geo
  (a zero anchor takes P22 x (1 - w), w = ln(F_geo(N)/22) / ln(F_geo(7)/22)); the pitch stored in F.
- The DRAM columns stay as at 22 nm."""
import argparse, json, math, os, re, subprocess, sys, shutil

ap = argparse.ArgumentParser(description='Generate CACTI/NVSim PTM device tables.')
ap.add_argument('--fin-pitch', choices=('drawn', 'ptm'), default='drawn',
                help='FinFET fin pitch at 7, 10, 14 nm: drawn (default, writes OUT_DIR) or ptm (writes OUT_DIR/ptm_fin)')
ap.add_argument('itrs_dir')
ap.add_argument('out_dir')
args = ap.parse_args()
ITRS = args.itrs_dir
OUT = os.path.join(args.out_dir, 'ptm_fin') if args.fin_pitch == 'ptm' else args.out_dir
os.makedirs(OUT, exist_ok=True)
NODES = {   # node: (template, hp json, lstp json or None, FinFET?)
    7: ('22', 'n7hp.json', 'n7l.json', True), 10: ('22', 'n10hp.json', 'n10l.json', True),
    14: ('22', 'n14hp.json', 'n14l.json', True), 22: ('22', 'n22hp.json', 'n22l.json', False),
    32: ('32', 'n32hp.json', 'n32l.json', False), 45: ('45', 'n45hp.json', 'n45l.json', False),
    65: ('65', 'n65hp.json', None, False), 90: ('90', 'n90hp.json', None, False)}
G7 = 22.0 * math.sqrt(0.02916 / 0.092)
def fgeo(n):
    if n >= 22: return float(n)
    t = math.log(n / 7.0) / math.log(22.0 / 7.0); return math.exp(math.log(G7) + t * (math.log(22.0) - math.log(G7)))

# PIMID 1.14.13: ASAP7's published stack, the source of the 7 nm wire rows. BSD-3; OpenROAD-flow-scripts
# flow/platforms/asap7/lef/asap7_tech_1x_201209.lef and flow/platforms/asap7/setRC.tcl. Per layer: pitch (nm),
# minimum width (nm), extracted resistance (kOhm/um) and capacitance (fF/um).
ASAP7 = {'M1': (36.0, 18.0, 7.04175e-02, 1e-10),   'M2': (36.0, 18.0, 2.97127e-02, 1.74942e-01),
         'M3': (36.0, 18.0, 3.12870e-02, 1.55554e-01), 'M4': (48.0, 24.0, 1.80365e-02, 1.78475e-01),
         'M5': (48.0, 24.0, 1.89935e-02, 1.64264e-01), 'M6': (64.0, 32.0, 1.18796e-02, 1.87426e-01),
         'M7': (64.0, 32.0, 1.25096e-02, 1.62979e-01), 'M8': (80.0, 40.0, 8.44765e-03, 1.03962e-01),
         'M9': (80.0, 40.0, 8.89556e-03, 9.28446e-02)}
ASAP7_CLASS = (('M2', 'M3'), ('M4', 'M5'), ('M8', 'M9'))   # local, semi-global, global
WIRE_KEYS = ('wire_pitch', 'barrier_thickness', 'dishing_thickness', 'aspect_ratio', 'ild_thickness', 'fringe_cap')
WIRE_BASE = ('wire_pitch', 'barrier_thickness', 'dishing_thickness', 'alpha_scatter', 'aspect_ratio',
             'miller_value', 'horiz_dielectric_constant', 'vert_dielectric_constant', 'ild_thickness',
             'fringe_cap', 'resistivity')
EPS0 = 8.854e-18   # F/um, basic_circuit.cc's PERMITTIVITY_FREE_SPACE

def wire_base(path):
    """the template's 8-column wire rows (aggressive local/semi-global/global/DRAM, then conservative)"""
    d = {}
    for s in open(path):
        m = LINE.match(s.rstrip('\n'))
        if not m: continue
        k, v = m.group(1)[1:], m.group(3).split()
        if k in WIRE_BASE and len(v) == 8: d[k] = [float(x) for x in v]
    return d

def wire_asap7(base):
    """7 nm rows: pitch from the stack, the rest fitted to the class's extracted R and C (basic_circuit.cc's
    wire_resistance / wire_capacitance)"""
    a = {k: list(base[k]) for k in WIRE_KEYS}
    g7 = fgeo(7)
    for proj in (0, 4):
        for ci, (le, lc) in enumerate(ASAP7_CLASS):
            c = proj + ci
            pitch = ASAP7[le][0]
            width = pitch / 2000.0                                                   # um, pitch/2
            R = 0.5 * (ASAP7[le][2] + ASAP7[lc][2]) * 1e3                            # ohm/um
            C = 0.5 * (ASAP7[le][3] + ASAP7[lc][3]) * 1e-15                          # F/um
            alpha, rho = base['alpha_scatter'][c], base['resistivity'][c]
            a['aspect_ratio'][c] = alpha * rho / (R * width * width)                 # t = alpha rho / (R w)
            t = a['aspect_ratio'][c] * width
            a['ild_thickness'][c] = base['ild_thickness'][c] * g7 / 22.0
            a['barrier_thickness'][c] = a['dishing_thickness'][c] = 0.0
            a['fringe_cap'][c] = C - (2 * EPS0 * base['vert_dielectric_constant'][c] * width / a['ild_thickness'][c]
                                      + 2 * EPS0 * base['horiz_dielectric_constant'][c] * t / width)
            a['wire_pitch'][c] = pitch / g7
    return a

def wire_interp(base, a7, node):
    """10 and 14 nm rows, log-linear in F_geo between the 22 nm row and the 7 nm anchor"""
    w = math.log(fgeo(node) / 22.0) / math.log(fgeo(7) / 22.0)
    def P(p22, p7): return p22 * (1.0 - w) if p7 == 0 else p22 * math.pow(p7 / p22, w)
    a = {k: list(base[k]) for k in WIRE_KEYS}
    for proj in (0, 4):
        for ci in range(3):
            c = proj + ci
            a['wire_pitch'][c] = P(base['wire_pitch'][c] * 22.0, ASAP7[ASAP7_CLASS[ci][0]][0]) / fgeo(node)
            for k in ('aspect_ratio', 'ild_thickness', 'barrier_thickness', 'dishing_thickness', 'fringe_cap'):
                a[k][c] = P(base[k][c], a7[k][c])
    return a

def wire_rows(node, base):
    if node == 7: return wire_asap7(base)
    if node in (10, 14): return wire_interp(base, wire_asap7(base), node)
    return None
COLS = ['hp', 'lstp', 'lop', 'lp-dram', 'comm-dram']
SCALAR = ['C_g_ideal', 'C_fringe', 'l_phy', 'l_elec', 'nmos_effective_resistance_multiplier', 'Vdd', 'Vth', 'I_on_n',
          'I_on_p', 'C_ox', 'n2p_drv_rt', 'lch_lk_rdc']
LINE = re.compile(r'^(-\S+)\s+(\(\S*\))\s+(.*)$')

def parse(path):
    d, t = {}, {}
    for s in open(path):
        m = LINE.match(s.rstrip('\n'))
        if not m: continue
        k, v = m.group(1)[1:], m.group(3).split()
        if k in ('I_off_n', 'I_g_on_n'): t.setdefault(k, {})[int(v[0])] = [float(x) for x in v[1:6]]
        elif k in SCALAR and k not in d and len(v) == 5: d[k] = [float(x) for x in v]
    return d, t

def measured(js, cls, fp=None):
    M = json.load(open(js)); fp = fp if fp is not None else M['fpitch_um']; V = M['vdd']; L = M['l'] * 1e6
    f = M['flavours'][cls]; n, p = f['n'], f['p']
    ci = (n['qg_2L'] - n['qg_L']) / V / fp; cg = n['qg_L'] / V / fp
    return {'C_g_ideal': ci, 'C_fringe': (cg - 1.2 * ci) / 3.0, 'l_phy': L, 'l_elec': L, 'Vdd': V, 'Vth': n['vt_cc'],
            'I_on_n': n['idsat'][0] / fp, 'I_on_p': p['idsat'][0] / fp, 'C_ox': ci / L,
            'n2p_drv_rt': n['idsat'][0] / p['idsat'][0], 'lch_lk_rdc': n['ioff_1p1L'] / n['ioff_source'][0],
            'I_off_n': [x / fp for x in n['ioff_source']], 'I_g_on_n': [x / fp for x in n['igon']],
            'nvsim_I_on_n': [x / fp for x in n['idsat']], 'nvsim_I_on_p': [x / fp for x in p['idsat']],
            'nvsim_I_off_p': [x / fp for x in p['ioff_source']],
            'fo4': 0.5 * (f['fo4_tf'] + f['fo4_tr']), 'fp': fp}

def scaled(itrs_d, itrs_t, col, hp_meas, itrs_col='hp'):
    """an uncovered class: ITRS column x (PTM hp / ITRS hp), Vth by the difference"""
    i, h = COLS.index(col), COLS.index(itrs_col)
    o = {}
    for k in SCALAR:
        if k == 'nmos_effective_resistance_multiplier': continue
        a, b = itrs_d[k][i], itrs_d[k][h]
        o[k] = a + (hp_meas[k] - b) if k == 'Vth' else (a * hp_meas[k] / b if b else a)
    for k in ('I_off_n', 'I_g_on_n'):
        temps = sorted(itrs_t[k]); o[k] = []
        for j, T in enumerate(temps):
            a, b = itrs_t[k][T][i], itrs_t[k][T][h]
            o[k].append(a * hp_meas[k][j] / b if b else a)
    # NVSim's rows (temperature): the class's on-currents with hp's temperature shape, PMOS leakage with hp's p/n ratio
    o['nvsim_I_on_n'] = [o['I_on_n'] * x / hp_meas['nvsim_I_on_n'][0] for x in hp_meas['nvsim_I_on_n']]
    o['nvsim_I_on_p'] = [o['I_on_p'] * x / hp_meas['nvsim_I_on_p'][0] for x in hp_meas['nvsim_I_on_p']]
    o['nvsim_I_off_p'] = [o['I_off_n'][j] * hp_meas['nvsim_I_off_p'][j] / hp_meas['I_off_n'][j] for j in range(len(o['I_off_n']))]
    return o

def write(node, tmpl, cols, finfet, path, fp=None):
    g = fgeo(node); out, section = [], None
    wire = wire_rows(node, wire_base(tmpl)) if node in (7, 10, 14) else None
    for s in open(tmpl):
        s = s.rstrip('\n'); m = LINE.match(s)
        if s.strip() in ('SRAM', 'CAM', 'DRAM'): section = s.strip()
        if not m: out.append(s); continue
        k, unit, v = m.group(1)[1:], m.group(2), m.group(3).split()
        if wire is not None and k in WIRE_KEYS:
            out.append('-%s %s %s' % (k, unit, ' '.join('%.6g' % x for x in wire[k]))); continue
        if section is None and k in ('I_off_n', 'I_g_on_n'):
            j = int(v[0]) // 10
            vals = [('%.6g' % cols[c][k][j]) if c in cols else v[1 + COLS.index(c)] for c in COLS]
            out.append('-%s %s %s %s' % (k, unit, v[0], ' '.join(vals))); continue
        if section is None and len(v) == 5 and (k in SCALAR or (finfet and k in ('C_junc', 'C_junc_sw'))):
            vals = []
            for idx, c in enumerate(COLS):
                if c in cols and k in cols[c]: vals.append('%.6g' % cols[c][k])
                elif c in cols and k in ('C_junc', 'C_junc_sw'): vals.append('0')
                else: vals.append(v[idx])
            out.append('-%s %s %s' % (k, unit, ' '.join(vals))); continue
        if finfet and section == 'SRAM' and k in ('Wmemcella', 'Wmemcellpmos', 'Wmemcellnmos', 'area_cell', 'asp_ratio_cell'):
            val = {'Wmemcella': 2 * fp * 1e3 / g, 'Wmemcellpmos': fp * 1e3 / g, 'Wmemcellnmos': 2 * fp * 1e3 / g,
                   'area_cell': 0.02916 / (g * 1e-3) ** 2, 'asp_ratio_cell': 2.5}[k]
            out.append('-%s %s %s %s' % (k, unit, v[0], ' '.join(['%.6g' % val] * 5))); continue
        if finfet and k == 'logic_scaling_co_eff': out.append('-%s %s %.6g' % (k, unit, float(v[0]) * g / 22.0)); continue
        if finfet and k == 'core_tx_density': out.append('-%s %s %.6g' % (k, unit, float(v[0]) * 22.0 / g)); continue
        out.append(s)
    out.append('')
    out.append('NVSim (PIMID 1.14): on-currents and PMOS leakage over temperature, read by src/memory/nvsim_wrapper.cpp')
    out.append('parameters (unit) temp hp  lstp   lop  lp-dram   comm-dram')
    for k in ('nvsim_I_on_n', 'nvsim_I_on_p', 'nvsim_I_off_p'):
        for j in range(11):
            out.append('-%s (A/um) %d %s 0 0' % (k, 10 * j, ' '.join('%.6g' % cols[c][k][j] for c in ('hp', 'lstp', 'lop'))))
    open(path, 'w').write('\n'.join(out) + '\n')

def cacti_fo4(node, path, dtype):
    d = os.path.abspath('fo4run'); shutil.rmtree(d, ignore_errors=True); os.makedirs(d + '/tech_params')
    shutil.copy(path, d + '/tech_params/%dnm.dat' % node)
    if node < 22: shutil.copy(path, d + '/tech_params/22nm.dat')
    env = dict(os.environ, PIMID_DEVICE_TABLES='ptm', PIMID_FIN_PITCH='drawn')
    r = subprocess.run(['./fo4h', d, str(node), str(dtype), '300'], capture_output=True, text=True, env=env)
    return float(r.stdout.split()[1])

report = []
for node, (tn, hpj, lj, finfet) in NODES.items():
    if args.fin_pitch == 'ptm' and not finfet: continue
    tmpl = os.path.join(ITRS, '%snm.dat' % tn)
    itrs_d, itrs_t = parse(tmpl)
    fp_um = (0.027 * fgeo(node) / fgeo(7)) if (finfet and args.fin_pitch == 'drawn') else None
    hp = measured(hpj, 'hp', fp_um); cols = {'hp': dict(hp)}
    if lj: cols['lstp'] = measured(lj, 'lstp', fp_um)
    else: cols['lstp'] = scaled(itrs_d, itrs_t, 'lstp', hp)
    cols['lop'] = scaled(itrs_d, itrs_t, 'lop', hp)
    for c in cols: cols[c]['nmos_effective_resistance_multiplier'] = 1.0
    path = os.path.join(OUT, '%dnm.dat' % node)
    write(node, tmpl, cols, finfet, path, hp['fp'])
    m = {}
    for c, dt in (('hp', 0), ('lstp', 1)):
        if 'fo4' in cols[c]: m[c] = cols[c]['fo4'] / cacti_fo4(node, path, dt)
    i_hp = COLS.index('hp')
    for c in ('lstp', 'lop'):   # an uncovered class: the ITRS multiplier x the hp fit's ratio to ITRS hp
        if c not in m:
            m[c] = itrs_d['nmos_effective_resistance_multiplier'][COLS.index(c)] * m['hp'] / itrs_d['nmos_effective_resistance_multiplier'][i_hp]
    for c in cols: cols[c]['nmos_effective_resistance_multiplier'] = m[c]
    write(node, tmpl, cols, finfet, path, hp['fp'])
    chk = [cacti_fo4(node, path, dt) * 1e12 for dt in (0, 1, 2)]
    fp_note = (', fp %.2f nm' % (hp['fp'] * 1e3)) if finfet else ''
    report.append('%3d nm (F_geo %.2f%s): mult hp %.6g lstp %.6g lop %.6g | CACTI FO4 hp %.2f lstp %.2f lop %.2f ps (measured hp %.2f%s)'
                  % (node, fgeo(node), fp_note, m['hp'], m['lstp'], m['lop'], chk[0], chk[1], chk[2], hp['fo4'] * 1e12,
                     (', lstp %.2f' % (cols['lstp']['fo4'] * 1e12)) if 'fo4' in cols['lstp'] else ''))
print('\n'.join(report))
