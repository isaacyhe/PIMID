#!/usr/bin/env python3
"""PIMID 1.14 WS1 S3: device measurements for a CACTI/NVSim technology table from BSIM-CMG cards, with Xyce.

measure.py CARD_LIB OUT_JSON [--vdd 0.7] [--l 20e-9] [--fpitch 0.027] [--flavours n:p,...]
Per flavour (an NMOS/PMOS model pair) and per 1-fin device: Idsat at |Vgs| = |Vds| = Vdd (300 K and 300-400 K),
Ioff = |source current| at Vgs = 0, |Vds| = Vdd (300-400 K), on-state gate leakage (Vgs = Vdd, Vds = Vss = 0),
Vtsat by constant current, the gate charge 0 -> Vdd (drain = source = 0) at L and 2L (intrinsic per length and the
L-independent rest), the drain charge 0 -> Vdd (gate = source = 0), Ioff at 1.1 L (long channel), and the FO4 delay
of an inverter (1 fin each) driving four copies. Per-um values are per um of footprint (fin pitch), the width every
CACTI/NVSim geometry draws."""
import argparse, json, math, os, subprocess, sys, tempfile

XY = os.path.expanduser('~/.local/pimid-xyce/bin/Xyce')
ap = argparse.ArgumentParser()
ap.add_argument('card'); ap.add_argument('out')
ap.add_argument('--vdd', type=float, default=0.7); ap.add_argument('--l', type=float, default=20e-9)
ap.add_argument('--fpitch', type=float, default=0.027)
ap.add_argument('--flavours', default='slvt:nmos_slvt:pmos_slvt,lvt:nmos_lvt:pmos_lvt,rvt:nmos_rvt:pmos_rvt,sram:nmos_sram:pmos_sram')
ap.add_argument('--icc', type=float, default=None, help='constant-current Vt criterion per fin (A); default 1e-8')
ap.add_argument('--weff', type=float, default=None, help='effective width per fin (m) for the Vt criterion')
ap.add_argument('--planar-w', type=float, default=None, help='planar (BSIM4) devices: width in um of the measured device; '
                'per-um values are per um of W, the Vt criterion is 100 nA per um of W')
a = ap.parse_args()
CARD = os.path.abspath(a.card); V = a.vdd; L = a.l
PW = a.planar_w
def geo(k=1):   # the instance geometry of k unit devices
    return ('W=%gu' % (k * PW)) if PW else ('NFIN=%d' % k)
if PW: a.fpitch = PW   # per-um values: per um of drawn width
TEMPS = list(range(300, 401, 10))
WORK = tempfile.mkdtemp(prefix='techgen_')

def xyce(body, name):
    p = os.path.join(WORK, name + '.cir')
    open(p, 'w').write('* techgen\n.include %s\n%s\n.end\n' % (CARD, body))
    r = subprocess.run([XY, p], cwd=WORK, capture_output=True, text=True)
    prn = p + '.prn'
    if r.returncode != 0 or not os.path.exists(prn):
        sys.exit('Xyce failed on %s:\n%s' % (p, r.stdout[-2000:]))
    rows = []
    for line in open(prn):
        f = line.split()
        if f and f[0].isdigit(): rows.append([float(x) for x in f[1:]])
    return rows, r.stdout

def dc_point(model, pol, vg, vd, tk, l=L):
    s = 1 if pol == 'n' else -1
    body = ('.options device temp=%.2f\nVd d 0 %g\nVs s 0 0\nVg g 0 %g\nM1 d g s 0 %s %s L=%g\n'
            '.dc Vg %g %g 1\n.print dc i(Vd) i(Vs) i(Vg)\n' % (tk - 273.15, s * vd, s * vg, model, geo(), l, s * vg, s * vg))
    rows, _ = xyce(body, 'dc')
    return [abs(x) for x in rows[0]]   # |Id|, |Is|, |Ig|

def vt_cc(model, pol, icc):
    s = 1 if pol == 'n' else -1
    body = ('.options device temp=26.85\nVd d 0 %g\nVs s 0 0\nVg g 0 0\nM1 d g s 0 %s %s L=%g\n'
            '.dc Vg 0 %g %g\n.print dc v(g) i(Vs)\n' % (s * V, model, geo(), L, s * V, s * 0.0005))
    rows, _ = xyce(body, 'vt')
    prev = None
    for vg, i_s in rows:
        if abs(i_s) >= icc:
            if prev is None: return abs(vg)
            (v0, i0), (v1, i1) = prev, (abs(vg), abs(i_s))
            return v0 + (math.log(icc) - math.log(i0)) * (v1 - v0) / (math.log(i1) - math.log(i0))
        prev = (abs(vg), abs(i_s))
    return float('nan')

def charge(model, pol, node, l):
    """charge delivered by the source driving `node` (g or d) from 0 to Vdd (others at 0) over a 20 ps ramp"""
    s = 1 if pol == 'n' else -1
    vg = 'PWL(0 0 5p 0 25p %g 60p %g)' % (s * V, s * V) if node == 'g' else '0'
    vd = 'PWL(0 0 5p 0 25p %g 60p %g)' % (s * V, s * V) if node == 'd' else '0'
    body = ('.options device temp=26.85\nVd d 0 %s\nVs s 0 0\nVg g 0 %s\nM1 d g s 0 %s %s L=%g\n'
            '.tran 0.05p 60p\n.options timeint reltol=1e-5\n.print tran i(V%s)\n' % (vd, vg, model, geo(), l, node))
    rows, _ = xyce(body, 'q')
    q, t0, i0 = 0.0, None, None
    for t, i in rows:
        if t0 is not None: q += 0.5 * (i + i0) * (t - t0)
        t0, i0 = t, i
    return abs(q)

def fo4(nm, pm, pr=1.0):
    gp = (lambda k: 'W=%gu' % (k * PW * pr)) if PW else geo
    body = ('.options device temp=26.85\nVdd vdd 0 %g\nVin in 0 PWL(0 0 50p 0 60p %g 300p %g 310p 0)\n' % (V, V, V))
    for k, (i, o, m) in enumerate([('in', 'a', 1), ('a', 'b', 1), ('b', 'c', 1), ('c', 'x', 4)]):
        body += 'MN%d %s %s 0 0 %s %s L=%g\nMP%d %s %s vdd vdd %s %s L=%g\n' % (k, o, i, nm, geo(m), L, k, o, i, pm, gp(m), L)
    # b drives 4 one-fin inverters: c's plus 3 more (BSIM-CMG takes no M: n copies = n fins)
    body += 'MN9 y b 0 0 %s %s L=%g\nMP9 y b vdd vdd %s %s L=%g\n' % (nm, geo(3), L, pm, gp(3), L)
    body += 'MN8 z y 0 0 %s %s L=%g\nMP8 z y vdd vdd %s %s L=%g\n' % (nm, geo(12), L, pm, gp(12), L)
    body += ('.tran 0.02p 600p\n.measure tran dfall trig v(a)=%g rise=1 targ v(b)=%g fall=1\n'
             '.measure tran drise trig v(a)=%g fall=1 targ v(b)=%g rise=1\n.print tran v(b)\n') % (V / 2, V / 2, V / 2, V / 2)
    p = os.path.join(WORK, 'fo4.cir'); open(p, 'w').write('* techgen\n.include %s\n%s\n.end\n' % (CARD, body))
    r = subprocess.run([XY, p], cwd=WORK, capture_output=True, text=True)
    m = {}
    for f in os.listdir(WORK):
        if f.startswith('fo4.cir.mt'):
            for line in open(os.path.join(WORK, f)):
                k, _, v = line.partition('=')
                if v.strip(): m[k.strip().lower()] = float(v)
    return m.get('dfall'), m.get('drise')

res = {'card': os.path.basename(CARD), 'vdd': V, 'l': L, 'fpitch_um': a.fpitch, 'temps_k': TEMPS, 'flavours': {}}
weff = a.weff
for spec in a.flavours.split(','):
    name, nm, pm = spec.split(':')
    d = {}
    for pol, model in (('n', nm), ('p', pm)):
        e = {}
        e['idsat'] = [dc_point(model, pol, V, V, t)[0] for t in TEMPS]
        off = [dc_point(model, pol, 0, V, t) for t in TEMPS]
        e['ioff_source'] = [x[1] for x in off]; e['ioff_drain'] = [x[0] for x in off]
        e['igon'] = [dc_point(model, pol, V, 0, t)[2] for t in TEMPS]
        e['ioff_1p1L'] = dc_point(model, pol, 0, V, 300, l=1.1 * L)[1]
        icc = a.icc if a.icc else (1e-7 * PW * 1e-6 / L if PW else (1e-7 * weff / L if weff else 1e-8))   # 100 nA x W/L (planar W, FinFET 2 Hfin + Tfin); without --weff 10 nA per fin, which reproduces ASAP7's published Vtsat (Clark et al. 2016)
        e['vt_cc'] = vt_cc(model, pol, icc); e['icc'] = icc
        e['qg_L'] = charge(model, pol, 'g', L); e['qg_2L'] = charge(model, pol, 'g', 2 * L)
        e['qd'] = charge(model, pol, 'd', L)
        d[pol] = e
    d['fo4_tf'], d['fo4_tr'] = fo4(nm, pm, (d['n']['idsat'][0] / d['p']['idsat'][0]) if PW else 1.0)
    res['flavours'][name] = d
    n = d['n']; p = d['p']
    print('%-5s Idsat n %.2f p %.2f uA | Ioff n %.4f p %.4f nA | Ig_on n %.3g A | Vt n %.3f p %.3f | Cgg(L) n %.3f fF Cgg(2L) %.3f fF | Cdd %.3f fF | lch %.3f | FO4 %.2f/%.2f ps'
          % (name, n['idsat'][0] * 1e6, p['idsat'][0] * 1e6, n['ioff_source'][0] * 1e9, p['ioff_source'][0] * 1e9, n['igon'][0],
             n['vt_cc'], p['vt_cc'], n['qg_L'] / V * 1e15, n['qg_2L'] / V * 1e15, n['qd'] / V * 1e15,
             n['ioff_1p1L'] / n['ioff_source'][0], (d['fo4_tf'] or 0) * 1e12, (d['fo4_tr'] or 0) * 1e12), flush=True)
json.dump(res, open(a.out, 'w'), indent=1)
print('wrote', a.out)
