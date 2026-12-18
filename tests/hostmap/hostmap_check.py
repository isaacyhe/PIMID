#!/usr/bin/env python3
"""hostmap_check.py DUMP_BINARY [N] [SEED]: the host memory maps of pimid_host_map.h against an independent reference.

For each organisation and map below, N random byte addresses (default 1,000,000) go through hostmap_dump (the C++
the host-only replayed controller runs) and through this file's reference, written from the maps' rules, not from the
C++; every field must agree. amd_df4 is checked in reverse as well: the C++ memory controller and normalised address of
each address go back through atl_df4.py (a line-by-line port of the Linux kernel's AMD address translation library) to
the original address. Exit status 0 = every check passed."""
import os, random, struct, subprocess, sys, tempfile
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import atl_df4

DUMP = sys.argv[1]
N = int(sys.argv[2]) if len(sys.argv) > 2 else 1000000
SEED = int(sys.argv[3]) if len(sys.argv) > 3 else 20261216

def lg(n):
    b = 0
    while (1 << b) < n: b += 1
    return b
def pow2(n): return n > 0 and n & (n - 1) == 0

class Org:
    def __init__(s, nch, ranks, bgs, bas, rows, cols, pf, width, sub=1):
        s.nch, s.ranks, s.bgs, s.bas, s.rows, s.cols, s.pf, s.width, s.sub = nch, ranks, bgs, bas, rows, cols, pf, width, sub
        s.tx = lg(pf * width // 8); s.colb = lg(cols) - lg(pf); s.rkb, s.bgb, s.bab, s.rowb = lg(ranks), lg(bgs), lg(bas), lg(rows)
    def args(s): return [str(x) for x in (s.nch, s.ranks, s.bgs, s.bas, s.rows, s.cols, s.pf, s.width, s.sub)]

def take(v, b): return v & ((1 << b) - 1), v >> b

def local(o, line, kind):
    """column, rank, bank group, bank, row of a channel-local line index; kind fold5 / intel4 hash the bank levels"""
    col, line = take(line, o.colb)
    rk, line = take(line, o.rkb); bg, line = take(line, o.bgb); ba, line = take(line, o.bab)
    row = line & ((1 << o.rowb) - 1)
    if kind == 'fold5':                       # word = rank | bg | ba (lowest first); bit k ^= row bits j, j mod K = k
        K = o.rkb + o.bgb + o.bab
        w = rk | (bg << o.rkb) | (ba << (o.rkb + o.bgb))
        for j in range(o.rowb):
            if (row >> j) & 1: w ^= 1 << (j % K)
        rk, w = take(w, o.rkb); bg, w = take(w, o.bgb); ba = w
    elif kind == 'intel4':                    # folded bits BA0.., then BG1.. (BG0 not); row bit j -> folded[j mod K]
        tgt = [('ba', i) for i in range(o.bab)] + [('bg', i) for i in range(1, o.bgb)]
        K = len(tgt)
        for j in range(o.rowb):
            if (row >> j) & 1:
                f, i = tgt[j % K]
                if f == 'ba': ba ^= 1 << i
                else: bg ^= 1 << i
    return col, rk, bg, ba, row

def ref(o, a, kind):
    line = a >> o.tx
    if pow2(o.nch): ch, line = take(line, lg(o.nch))
    else: ch, line = line % o.nch, line // o.nch
    col, rk, bg, ba, row = local(o, line, kind)
    if kind == 'fold5' and o.nch > 1:         # channel bit k ^= row bits j >= 1 with (j - 1) mod C = k
        C = lg(o.nch); f = 0
        r = row >> 1
        for j in range(o.rowb):
            if (r >> j) & 1: f ^= 1 << (j % C)
        ch = (ch ^ f) if pow2(o.nch) else (ch + f) % o.nch
    return ch, col, rk, bg, ba, row

def ref_amd_after_umc(o, umc, norm):
    """the channel-local part of amd_df4 from the controller's normalised address: DDR5 sub-channel = the bit just
    above one column access, then the fold5 bank fold inside the sub-channel"""
    sc = 0
    if o.sub == 2:
        sc = (norm >> o.tx) & 1
        norm = ((norm >> (o.tx + 1)) << o.tx) | (norm & ((1 << o.tx) - 1))
    col, rk, bg, ba, row = local(o, norm >> o.tx, 'fold5')
    return umc * o.sub + sc, col, rk, bg, ba, row

def run(o, kind, span_bits, rng):
    addrs = [rng.getrandbits(span_bits) for _ in range(N)]
    with tempfile.NamedTemporaryFile(suffix='.bin', delete=False) as f:
        f.write(struct.pack('<%dQ' % N, *addrs)); fn = f.name
    with open(fn, 'rb') as fi:
        out = subprocess.run([DUMP, kind] + o.args(), stdin=fi, capture_output=True, text=True)
    os.unlink(fn)
    if out.returncode != 0:
        return 'dump failed rc=%d: %s' % (out.returncode, out.stderr.strip())
    lines = out.stdout.split('\n')[:-1]
    if len(lines) != N: return 'dump gave %d lines for %d addresses' % (len(lines), N)
    bad = 0; first = None; rt_bad = 0; rt_first = None
    m = atl_df4.Map(o.nch // o.sub) if kind == 'amd_df4' else None
    for a, l in zip(addrs, lines):
        v = [int(x, 16) for x in l.split()]
        if v[0] != a: return 'address order broken'
        got = tuple(v[1:7])
        if kind == 'amd_df4':
            umc, norm = v[7], v[8]
            exp = ref_amd_after_umc(o, umc, norm)
            back = atl_df4.norm_to_sys_addr(m, umc, norm)
            if back != a:
                rt_bad += 1
                if rt_first is None: rt_first = (hex(a), umc, hex(norm), hex(back))
        else:
            exp = ref(o, a, kind)
        if got != exp:
            bad += 1
            if first is None: first = (hex(a), got, exp)
    res = 'fields %d/%d agree' % (N - bad, N) + ('' if not bad else ' FIRST MISMATCH %s' % (first,))
    if kind == 'amd_df4':
        res += '; kernel round trip %d/%d' % (N - rt_bad, N) + ('' if not rt_bad else ' FIRST %s' % (rt_first,))
    return res, (bad == 0 and rt_bad == 0)

rng = random.Random(SEED)
DDR5 = lambda nch, sub=1: Org(nch, 1, 8, 4, 65536, 1024, 16, 32, sub)   # one rank, x8 16 Gb: 8 BG x 4 banks, 64 K rows
DDR4 = lambda nch: Org(nch, 2, 4, 4, 65536, 1024, 8, 64)                 # two ranks, x8 8 Gb: 4 BG x 4 banks, 64 K rows
CASES = [
    ('DDR5 16 ch (the Intel cell)', DDR5(16), ('bitslice', 'fold5', 'intel4'), 40),
    ('DDR5 24 ch (not a power of two)', DDR5(24), ('bitslice', 'fold5', 'intel4'), 40),
    ('DDR4 4 ch, 2 ranks', DDR4(4), ('bitslice', 'fold5', 'intel4'), 40),
    ('DDR4 6 ch, 2 ranks', DDR4(6), ('bitslice', 'fold5', 'intel4'), 40),
    ('DDR5 24 ch = 12 controllers (the AMD cell)', DDR5(24, 2), ('amd_df4',), 40),
]
for u in (1, 2, 3, 4, 5, 6, 8, 10):
    CASES.append(('DDR5 %d controllers' % u, DDR5(2 * u, 2), ('amd_df4',), 40))
    CASES.append(('DDR4 %d controllers' % u, DDR4(u), ('amd_df4',), 40))
ok_all = True
print('hostmap_check: %d addresses per case, seed %d, dump %s' % (N, SEED, DUMP))
for name, o, kinds, sb in CASES:
    for k in kinds:
        r = run(o, k, sb, rng)
        if isinstance(r, str): print('  %-44s %-8s FAIL %s' % (name, k, r)); ok_all = False; continue
        print('  %-44s %-8s %s %s' % (name, k, 'ok  ' if r[1] else 'FAIL', r[0])); ok_all &= r[1]
# negative controls: the check must see a wrong map and a wrong controller
o = DDR5(16); addrs = [rng.getrandbits(40) for _ in range(2000)]
neg1 = sum(ref(o, a, 'fold5') != ref(o, a, 'intel4') for a in addrs)
neg2 = sum(ref(o, a, 'bitslice') != ref(o, a, 'intel4') for a in addrs)
oa = DDR5(24, 2); m = atl_df4.Map(12)
import subprocess as sp
with tempfile.NamedTemporaryFile(suffix='.bin', delete=False) as f:
    f.write(struct.pack('<%dQ' % len(addrs), *addrs)); fn = f.name
with open(fn, 'rb') as fi:
    out = sp.run([DUMP, 'amd_df4'] + oa.args(), stdin=fi, capture_output=True, text=True).stdout.split('\n')[:-1]
os.unlink(fn)
neg3 = sum(atl_df4.norm_to_sys_addr(m, (int(l.split()[7], 16) + 1) % 12, int(l.split()[8], 16)) != a for a, l in zip(addrs, out))
negok = neg1 > 1500 and neg2 > 1500 and neg3 == len(addrs)
print('  negative controls: fold5 vs intel4 reference differ on %d/2000, bitslice vs intel4 on %d/2000; a wrong controller '
      'fails the kernel round trip on %d/2000 -> %s' % (neg1, neg2, neg3, 'ok' if negok else 'FAIL'))
ok_all &= negok
r16 = [sp.run([DUMP, 'amd_df4'] + o16.args(), input=b'', capture_output=True).returncode for o16 in (DDR5(32, 2), DDR4(16))]
r16ok = r16 == [2, 2]
print('  amd_df4 with 16 controllers (no one-socket decode) refused: DDR5 rc %d, DDR4 rc %d -> %s' % (r16[0], r16[1], 'ok' if r16ok else 'FAIL'))
ok_all &= r16ok
print('hostmap_check:', 'PASS' if ok_all else 'FAIL')
sys.exit(0 if ok_all else 1)
