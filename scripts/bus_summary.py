#!/usr/bin/env python3
"""bus_summary.py -- one machine-readable summary.json per bus-microbenchmark cell.

Reads a cell's run folder (out.log; part.json and trace.csv.gz when present; the run's config YAML when it is in the
folder or at the path the log names) and writes summary.json beside out.log. Standard library only.

    bus_summary.py CELL_DIR [CELL_DIR ...] [--all DIR] [--manifest FILE] [--check] [--no-write] [--window-us 20]
                   [--window-clock done|ctrl]

A value the logs cannot give is null, with the reason in "notes". Nothing is guessed. See README_bus_summary.md.
"""
import argparse
import csv
import gzip
import hashlib
import io
import json
import math
import os
import re
import sys
from collections import Counter, defaultdict

SCHEMA_VERSION = 1

# hierarchy of the in-memory network, innermost first (the log's "Level N" numbers)
LEVELS = ['subarray', 'bank', 'bank_group', 'chip', 'rank', 'channel', 'system']
ALIAS = {'bankgroup': 'bank_group', 'bank_group': 'bank_group', 'bank': 'bank', 'chip': 'chip', 'rank': 'rank',
         'channel': 'channel', 'system': 'system', 'subarray': 'subarray'}
PATH_LEVELS = ['bank', 'bank_group', 'chip', 'rank', 'channel']   # levels the path model can place a trace row on

# the fixed pattern vocabulary of the paper side
PATTERN_BY_TOKEN = {'samebg': 'sameBG_rd', 'samebg_w': 'sameBG_wr', 'samebg_rw': 'sameBG_rw', 'diffbg': 'diffBG_rd',
                    'rank2': 'rank2_rd', 'rankall': 'rank_rd', 'random': 'random_rd'}
PATTERN_BY_GEOM = {('bank_group', 'R'): 'sameBG_rd', ('bank_group', 'W'): 'sameBG_wr', ('bank_group', 'RW'): 'sameBG_rw',
                   ('chip', 'R'): 'diffBG_rd', ('channel', 'R'): 'rank2_rd'}
# the level a pattern is designed to saturate (used only when the run's own geometry is not available)
DRIVEN_BY_PATTERN = {'sameBG_rd': 'bank_group', 'sameBG_wr': 'bank_group', 'sameBG_rw': 'bank_group',
                     'diffBG_rd': 'chip', 'rank2_rd': 'channel', 'rank_rd': 'channel'}

LINE_BYTES = 64   # the data message of the bus microbenchmark: one cache line (the log's [bus] data-bursts line names it)

UNIT_BPS = {'gb/s': 1e9, 'mb/s': 1e6, 'kb/s': 1e3, 'b/s': 1.0, 'bps': 1.0}


# ----------------------------------------------------------------------------------------------------------------------
# small helpers
# ----------------------------------------------------------------------------------------------------------------------
def md5_file(path):
    h = hashlib.md5()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def read_lines(path):
    with open(path, 'r', encoding='utf-8', errors='replace') as f:
        return f.read().splitlines()


def to_int(s):
    try:
        return int(s)
    except (TypeError, ValueError):
        return None


def to_float(s):
    try:
        v = float(s)
    except (TypeError, ValueError):
        return None
    return v if math.isfinite(v) else None


def clean(obj):
    """Round floats to a fixed 6 decimals, drop non-finite numbers (-> None), recurse."""
    if isinstance(obj, float):
        if not math.isfinite(obj):
            return None
        return round(obj, 6)
    if isinstance(obj, dict):
        return {k: clean(v) for k, v in obj.items()}
    if isinstance(obj, (list, tuple)):
        return [clean(v) for v in obj]
    return obj


def percentile_nearest_rank(sorted_vals, p):
    if not sorted_vals:
        return None
    k = max(1, int(math.ceil(p * len(sorted_vals))))
    return sorted_vals[k - 1]


def strip_brackets(text):
    return re.sub(r'\[[^\]]*\]', '', text)


# ----------------------------------------------------------------------------------------------------------------------
# the run log
# ----------------------------------------------------------------------------------------------------------------------
RE_BUS_LEVEL = re.compile(r'^\[bus\]\s+level\s+(\w+):\s*(.*)$')
RE_BUS_WIDTH = re.compile(r'^\[bus\]\s+width\s+level\s+(\w+):\s*(\d+)\s*bit')
RE_STATS = re.compile(r'^\s*(?:\[bus\]\s*)?Level\s+(\d+)\s+\((\w+)\)\s+(BUS|ROUTER)\b:?\s*(.*)$')
RE_PAIR = re.compile(r'(RD|WR)->(RD|WR)\s+(\d+)')
RE_WINDOW_FIELD = re.compile(r'busiest[ _-]?(?:20[ _-]?us[ _-]?)?window[A-Za-z_ ]*?[:= ]\s*([0-9]+(?:\.[0-9]+)?)\s*'
                             r'(GB/s|MB/s|kB/s|KB/s|B/s|Bps)?', re.I)


def parse_pairs(segment):
    out = {}
    for a, b, n in RE_PAIR.findall(segment):
        key = a + '->' + b
        if key not in out:
            out[key] = int(n)
    return out


def parse_bus_level_line(rest):
    """rest = the text after 'level NAME:' of a [bus] line. Brackets (explanations) are dropped first, then the
    top-level ';' fields are read by label, never by position."""
    body = strip_brackets(rest)
    segs = [s.strip() for s in body.split(';')]
    info = {'kind': None, 'spacing': None, 'switch': None, 'lanes': None, 'nbl': None, 'burst_ns': None,
            'tck_ps': None, 'labelled': False, 'window_Bps': None}
    if segs:
        m = re.match(r'(bus|router)\b', segs[0])
        if m:
            info['kind'] = m.group(1)
    for s in segs:
        if s.startswith('no rank switch'):
            continue
        if re.match(r'rank switch\b', s):
            info['switch'] = parse_pairs(s) or None
            continue
        if RE_PAIR.search(s) and info['spacing'] is None and not s.startswith('from ') and 'JESD' not in s[:6]:
            info['spacing'] = parse_pairs(s)
            info['labelled'] = s.startswith('data-burst spacing')
            continue
        m = re.match(r'lanes\s+(\d+)', s)
        if m:
            info['lanes'] = int(m.group(1))
        m = re.match(r'burst nBL\s+(\d+)\s*ck\s*\(([0-9.]+)\s*ns', s)
        if m:
            info['nbl'] = int(m.group(1))
            info['burst_ns'] = float(m.group(2))
        m = re.search(r'clock tCK\s+(\d+)\s*ps', s)
        if m:
            info['tck_ps'] = int(m.group(1))
    info['window_Bps'] = find_window_Bps(rest)
    return info


def find_window_Bps(text):
    """An optional future field: the busiest window of a level, printed with a rate unit. Absent today."""
    m = RE_WINDOW_FIELD.search(text)
    if not m:
        return None
    v = float(m.group(1))
    unit = (m.group(2) or 'B/s').lower()
    return v * UNIT_BPS.get(unit, 1.0)


def parse_stats_tail(tail):
    d = {}

    def grab(pat, key, conv=int):
        m = re.search(pat, tail)
        if m:
            d[key] = conv(m.group(1))
    grab(r'reads\s+(\d+)', 'reads')
    grab(r'writes\s+(\d+)', 'writes')
    grab(r'control\s+(\d+)', 'control')
    grab(r'busy\s+(\d+)\s*cyc', 'busy')
    grab(r'over\s+(\d+)\s+active bus', 'active')
    grab(r'util\s+([0-9.]+)%\s+of the busiest', 'util_busiest_pct', float)
    grab(r'([0-9.]+)%\s+mean', 'util_mean_pct', float)
    grab(r'slot\s+(\d+)', 'slot')
    grab(r'wait\s+(\d+)\s+total', 'wait_total')
    grab(r'total,\s*([0-9.]+)\s+mean', 'wait_mean', float)
    grab(r'mean,\s*(\d+)\s+max', 'wait_max')
    grab(r'over\s+(\d+)\s+bursts', 'bursts')
    m = re.search(r'turnaround rd->wr\s+(\d+),\s*wr->rd\s+(\d+),\s*rank\s+(\d+)', tail)
    if m:
        d['turn_rd_wr'], d['turn_wr_rd'], d['turn_rank'] = int(m.group(1)), int(m.group(2)), int(m.group(3))
    if 'util_busiest_pct' not in d:   # router rows print one util
        m = re.search(r'util\s+([0-9.]+)%', tail)
        if m:
            d['util_pct'] = float(m.group(1))
    d['window_Bps'] = find_window_Bps(tail)
    d['has_host'] = bool(re.search(r'\bhost[ _](reads|writes|busy|bytes|transfers)\b', tail, re.I))
    return d


def parse_log(path):
    lines = read_lines(path)
    L = {'bus_levels': {}, 'widths': {}, 'stats': {}, 'roi_lines': [], 'notes': []}
    for i, ln in enumerate(lines):
        m = RE_BUS_LEVEL.match(ln)
        if m:
            name = ALIAS.get(m.group(1))
            if name:
                L['bus_levels'][name] = parse_bus_level_line(m.group(2))
            continue
        m = RE_BUS_WIDTH.match(ln)
        if m:
            name = ALIAS.get(m.group(1))
            if name:
                L['widths'][name] = int(m.group(2))
            continue
        m = RE_STATS.match(ln)
        if m:
            name = ALIAS.get(m.group(2))
            if name:
                d = parse_stats_tail(m.group(4))
                d['router'] = (m.group(3) == 'ROUTER')
                d['level_index'] = int(m.group(1))
                L['stats'][name] = d   # the last one wins
            continue
        if ln.startswith('[roi] run time'):
            L['roi_lines'].append(ln)
        elif 'Shared buses (' in ln:
            m = re.search(r'Shared buses \((\w+) model\)', ln)
            if m:
                L['backend'] = m.group(1)
            m = re.search(r'util = busy / (\d+) ROI cycles', ln)
            if m:
                L['stats_elapsed'] = int(m.group(1))
        elif ln.startswith('[params] DRAM part record'):
            L['part_line'] = ln
        elif 'In-Memory Network Initialized (' in ln:
            m = re.search(r'In-Memory Network Initialized \(([^)]+)\)', ln)
            if m and 'standard' not in L:
                L['standard'] = m.group(1)
        elif ln.startswith('[load] libpimid_plugin.so') and 'release' not in L:
            m = re.search(r'\((\d+\.\d+\.\d+[^)]*)\)\s*$', ln)
            if m:
                L['release'] = m.group(1)
        elif ln.startswith('[load] libzsim_qemu.so') and 'release_alt' not in L:
            m = re.search(r'\((\d+\.\d+\.\d+[^)]*)\)\s*$', ln)
            if m:
                L['release_alt'] = m.group(1)
        elif ln.startswith('[bus] data bursts per ') and 'line_bursts' not in L:
            m = re.match(r'^\[bus\] data bursts per (\d+)-B line message:(.*?);', ln)
            if m:
                L['line_bytes'] = int(m.group(1))
                L['line_bursts'] = {ALIAS.get(a, a): int(b) for a, b in re.findall(r'(\w+) (\d+) \(\d+-bit burst\)', m.group(2))}
        elif ln.startswith('BUSMB_PARAMS'):
            L['busmb'] = dict(re.findall(r'(\w+)=(\S+)', ln))
        elif ln.startswith('BUSMB_LAYOUT'):
            L['busmb_layout'] = dict(re.findall(r'(\w+)=(\S+)', ln))
        elif 'PE placement:' in ln and 'pe_place' not in L:
            m = re.search(r'PE placement:\s*L\d+\s*\((\w+)\),\s*(\d+)\s*PEs', ln)
            if m:
                L['pe_place'] = (m.group(1), int(m.group(2)))
        elif re.match(r'^\[pe\]', ln) and 'pe_line' not in L:
            L['pe_line'] = ln
        elif re.match(r'^\s*Cores:\s*\d+\s*@\s*[0-9.]+\s*MHz', ln) and 'cores' not in L:
            m = re.match(r'^\s*Cores:\s*(\d+)\s*@\s*([0-9.]+)\s*MHz', ln)
            L['cores'] = (int(m.group(1)), float(m.group(2)))
        elif re.match(r'^\s*Clock:\s*[0-9.]+\s*MHz,\s*Flit size:', ln) and 'flit_bits' not in L:
            m = re.match(r'^\s*Clock:\s*([0-9.]+)\s*MHz,\s*Flit size:\s*(\d+)\s*bits', ln)
            L['clock_mhz'] = float(m.group(1))
            L['flit_bits'] = int(m.group(2))
        elif re.match(r'^\s+Mode:\s*(detailed|analytical)', ln) and 'mode' not in L:
            L['mode'] = re.match(r'^\s+Mode:\s*(\w+)', ln).group(1)
        elif ln.startswith('  Config:') and 'config_path' not in L:
            L['config_path'] = ln.split('Config:', 1)[1].strip()
        elif 'dramReplay: PE placement tier' in ln and 'replay_removed' not in L:
            m = re.search(r'(\d+) bus constraint\(s\) above the bank tier removed,\s*(\d+) kept', ln)
            if m:
                L['replay_removed'] = (int(m.group(1)), int(m.group(2)))
        elif ln.startswith('[noc] unloaded network round trip:') and 'l0_network_ns' not in L:   # (1.14.24)
            m = re.match(r'\[noc\] unloaded network round trip: ([0-9.]+) ns mean over (\d+) ROI accesses \((detailed|analytical)', ln)
            if m:
                L['l0_network_ns'] = (float(m.group(1)), int(m.group(2)), m.group(3))
        elif 'host_on_levels' in ln and 'host_on_levels' not in L:
            L['host_on_levels'] = bool(re.search(r'host_on_levels\W+(true|on|yes|1)\b', ln, re.I))
    return L


def run_time_from_log(L, notes):
    """The LAST '[roi] run time' line: 'A -> B cycles' gives B; 'ROI elapsed N cycles' gives N."""
    cyc = None
    for ln in reversed(L['roi_lines']):
        m = re.search(r'(\d+)\s*->\s*(\d+)\s*cycles', ln)
        if m:
            cyc = int(m.group(2))
            break
        m = re.search(r'ROI elapsed\s+(\d+)\s*cycles', ln)
        if m:
            cyc = int(m.group(1))
            break
    if cyc is None:
        notes.append('run_time_cycles: no parseable "[roi] run time" line in out.log')
    return cyc


# ----------------------------------------------------------------------------------------------------------------------
# part record, config, trace
# ----------------------------------------------------------------------------------------------------------------------
def load_part(cell):
    p = os.path.join(cell, 'part.json')
    if not os.path.isfile(p):
        return None
    with open(p, 'r', encoding='utf-8') as f:
        return json.load(f)


def find_config(cell, log):
    cands = sorted(f for f in os.listdir(cell) if f.lower().endswith(('.yaml', '.yml')))
    base = os.path.basename(os.path.normpath(cell))
    for f in cands:
        if os.path.splitext(f)[0] == base:
            return os.path.join(cell, f)
    if len(cands) == 1:
        return os.path.join(cell, cands[0])
    cp = log.get('config_path')
    if cp and os.path.isfile(cp):
        return cp
    return None


def parse_config(path):
    c = {'map': {}}
    text = open(path, 'r', encoding='utf-8', errors='replace').read()
    first = text.splitlines()[0] if text else ''
    m = re.search(r'bus microbenchmark:\s*(\S+)\s+(detailed|analytical)\s+([^,\s]+)', first)
    if m:
        c['std'], c['backend'], c['pattern_token'] = m.group(1), m.group(2), m.group(3)
    m = re.search(r'args:\s*\[(.*?)\]', text)
    if m:
        toks = re.findall(r'"([^"]*)"', m.group(1))
        c['args'] = {toks[i]: toks[i + 1] for i in range(0, len(toks) - 1, 2) if toks[i].startswith('--')}
    m = re.search(r'^\s*model:\s*(detailed|analytical)', text, re.M)
    if m:
        c['noc_model'] = m.group(1)
    m = re.search(r'flit_size_bits:\s*(\d+)', text)
    if m:
        c['flit_bits'] = int(m.group(1))
    m = re.search(r'link_width_bits:\s*(\d+)', text)
    if m:
        c['link_width_bits'] = int(m.group(1))
    m = re.search(r'frequency_mhz:\s*([0-9.]+)', text)
    if m:
        c['pe_mhz'] = float(m.group(1))
    m = re.search(r'\bcount:\s*(\d+)', text)
    if m:
        c['pe_count'] = int(m.group(1))
    m = re.search(r'placement:\s*\{\s*level:\s*(\w+)', text)
    if m:
        c['placement'] = m.group(1)
    c['kinds'] = re.findall(r'^\s+kind:\s*(bus|router)\s*$', text, re.M)
    for pe, orgs in re.findall(r'\{\s*pe:\s*(\d+),\s*mem_orgs:\s*\[([\d,\s]*)\]\s*\}', text):
        ids = [int(x) for x in orgs.replace(',', ' ').split()]
        if ids:
            c['map'][int(pe)] = ids[0]
    return c


def load_trace(cell, notes):
    p = os.path.join(cell, 'trace.csv.gz')
    if not os.path.isfile(p):
        return None
    meta = {'rows_declared': None, 'commit': None, 'version': None}
    body = []
    with gzip.open(p, 'rt', encoding='utf-8', errors='replace') as f:
        for ln in f:
            if ln.startswith('#'):
                m = re.match(r'#\s*rows\s+(\d+),\s*inside the ROI\s+(\d+)', ln)
                if m:
                    meta['rows_declared'] = (int(m.group(1)), int(m.group(2)))
                m = re.match(r'#\s*pimid version\s+(\S+?);\s*commit\s+(.+?)\s*$', ln)
                if m:
                    meta['version'], meta['commit'] = m.group(1), m.group(2)
            else:
                body.append(ln)
    rdr = csv.DictReader(io.StringIO(''.join(body)))
    need = ['t_ctrl_ns', 't_done_ns', 'op', 'ch', 'rank', 'bg', 'bank', 'src']
    if not rdr.fieldnames or any(k not in rdr.fieldnames for k in need):
        notes.append('trace.csv.gz: missing columns ' + ','.join(k for k in need if k not in (rdr.fieldnames or [])) +
                     '; trace not used')
        return None
    rows, bad = [], 0
    has_roi = 'roi' in rdr.fieldnames
    total = 0
    for r in rdr:
        total += 1
        if has_roi and r.get('roi') not in ('1', 1):
            continue
        tc, td = to_float(r['t_ctrl_ns']), to_float(r['t_done_ns'])
        ch, rk, bg, bk = to_int(r['ch']), to_int(r['rank']), to_int(r['bg']), to_int(r['bank'])
        if tc is None or td is None or td < 0 or None in (ch, rk, bg, bk):
            bad += 1
            continue
        rows.append((tc, td, r['op'], (ch, rk, bg, bk), r['src'], to_float(r.get('t_done_pe_ns'))))
    meta['rows_csv'] = total
    meta['rows_roi'] = len(rows)
    if bad:
        notes.append('trace.csv.gz: %d ROI row(s) without a usable t_ctrl_ns/t_done_ns/coordinate were skipped' % bad)
    if meta['rows_declared'] and meta['rows_declared'][0] != total:
        notes.append('trace.csv.gz: the file has %d rows but its last "# rows" line says %d (truncated or mixed '
                     'dumps)' % (total, meta['rows_declared'][0]))
    return {'rows': rows, 'meta': meta}


# ----------------------------------------------------------------------------------------------------------------------
# geometry: unit ids -> coordinates, and the path of a message through the levels
# ----------------------------------------------------------------------------------------------------------------------
class Geometry:
    """Coordinates (channel, rank-coordinate, bank group, bank) of a global unit id, mixed radix with the bank fastest.
    Only built when the product of the sizes equals the run's total_units; the log's per-level counts then validate it."""

    def __init__(self, part, total_units):
        self.ok = False
        self.chip_coord = False
        self.cpr = 1
        self.stack = False
        self.sizes = (1, 1, 1, 1)
        if not part or 'org' not in part:
            return
        org = part['org'].get('levels', {})
        phys = part.get('physical', {})
        chip_coord = str(phys.get('rank_coordinate', '')).startswith('the replay keeps every chip')
        self.chip_coord = chip_coord
        # a stacked part (HBM): the rank coordinate is the pseudo-channel, the chip node of the network is the channel
        # and one hub node holds all channels
        self.stack = (not chip_coord) and 'pseudochannel' in org
        self.cpr = int(phys.get('chips_per_rank', 1)) if chip_coord else 1
        ch = int(org.get('channel', 1))
        if chip_coord and phys.get('ranks_per_channel') and phys.get('chips_per_rank'):
            rk = int(phys['ranks_per_channel']) * int(phys['chips_per_rank'])
        else:
            rk = int(org.get('rank', org.get('pseudochannel', 1)))
        bg = int(org.get('bankgroup', 1))
        bk = int(org.get('bank', 1))
        self.sizes = (ch, rk, bg, bk)
        if total_units is not None and ch * rk * bg * bk == total_units:
            self.ok = True

    def decode(self, unit):
        ch, rk, bg, bk = self.sizes
        b = unit % bk
        unit //= bk
        g = unit % bg
        unit //= bg
        r = unit % rk
        unit //= rk
        return (unit % ch if ch else unit, r, g, b)

    def node(self, level, c):
        """The network node of the level that holds coordinate c (used for the path of a message)."""
        if level == 'bank':
            return c
        if level == 'bank_group':
            return c[:3]
        if self.stack:
            return {'chip': c[:1]}.get(level, ())
        if level == 'chip':
            return c[:2]
        if level == 'rank':
            return (c[0], c[1] // self.cpr)
        if level == 'channel':
            return (c[0],)
        return ()

    def wire_key(self, level, c):
        """The single wire (one lane) of the level that coordinate c is served on: windows are counted per wire."""
        if level == 'bank':
            return c
        if level == 'bank_group':
            return c[:3]
        if level == 'chip':
            return c[:2]
        if level == 'rank':
            return (c[0], c[1] // self.cpr)
        return (c[0],)

    def crossings(self, src, dst):
        """Nodes crossed per level on the path src -> dst: 2 where the two ends are in different nodes of the level,
        1 where they share the node but are in different nodes one level below (the node is the meeting point), else 0."""
        out = {}
        prev_same = None
        for lv in PATH_LEVELS:
            a, b = self.node(lv, src), self.node(lv, dst)
            if a != b:
                out[lv] = 2
            elif prev_same is False:
                out[lv] = 1
            else:
                out[lv] = 0
            prev_same = (a == b)
        return out


def classify_targets(targets, geo):
    """Level whose wire all targets share, by the run's own target coordinates."""
    if len(targets) < 2:
        return None
    if len({t[:3] for t in targets}) == 1:
        return 'bank_group'
    if geo is not None and getattr(geo, 'stack', False):
        # stacked part: the chip node of the network is the channel; its pseudo-channel DQs are its lanes
        return 'chip' if len({t[0] for t in targets}) == 1 else None
    if len({t[:2] for t in targets}) == 1:
        return 'chip'
    if len({t[0] for t in targets}) == 1 and geo is not None and getattr(geo, 'chip_coord', False):
        pr = {t[1] // geo.cpr for t in targets}
        if len(pr) > 1:
            return 'channel'
    return None


# ----------------------------------------------------------------------------------------------------------------------
# wire table (used only where the part record names no wire)
# ----------------------------------------------------------------------------------------------------------------------
def wire_from_table(std, level, kind, part):
    org = (part or {}).get('org', {})
    dw = org.get('device_width_bits')
    cw = org.get('channel_width_bits')
    s = (std or '').upper()
    if kind == 'router':
        return None
    if s.startswith('HBM'):
        return {'bank_group': 'bank group local I/O (one pseudo-channel bank group)',
                'chip': 'pseudo-channel DQ'}.get(level)
    if s.startswith('DDR') or s.startswith('LPDDR') or s.startswith('GDDR'):
        if level == 'bank_group':
            return 'bank group local I/O (one chip bank group)'
        if level == 'chip':
            return ('chip global I/O (each x%d chip drives its own %d DQ lanes)' % (dw, dw)) if dw else \
                'chip global I/O (each chip drives its own DQ lanes)'
        if level == 'channel':
            return ('channel DQ (%d bits shared by the rank chips)' % cw) if cw else 'channel DQ (shared by the rank chips)'
    return None


# ----------------------------------------------------------------------------------------------------------------------
# summary builder
# ----------------------------------------------------------------------------------------------------------------------
def pattern_from_name(cell_name):
    """The pattern token a cell name ends in: *_samebg, *_samebg_w, *_samebg_rw, *_diffbg, *_rank2, *_random, optionally
    followed by a load point (_t<think>) and the lines each operation moves (_i<N>, the benchmark's --inflight)."""
    m = re.match(r'^.*?_(samebg|diffbg|rank2|rankall|random)(_w|_rw)?(_t\d+)?(_i\d+)?$', cell_name)
    if not m:
        return None
    return m.group(1) + (m.group(2) or '')


def mix_class(mix):
    s = set(mix or '')
    if not s or not s <= {'R', 'W'}:
        return None
    return 'R' if s == {'R'} else ('W' if s == {'W'} else 'RW')


def steady_basis(S):
    w = S.get('steady_window') or {}
    return ('the steady window, the same rule for every cell: the %d target rows the element saw complete '
            '(t_done_pe_ns) from %d PE cycles into the ROI (%.0f ns) to the first of the %d streams\' last target row '
            '(%.0f ns), over the window' % (w.get('rows', 0), w.get('from_cycles', 0), w.get('t0_ns') or 0,
                                            w.get('streams', 0), w.get('t1_ns') or 0))


def build_summary(cell_dir, window_us=20.0, window_clock='done', steady_from_cycles=160000):
    cell = os.path.basename(os.path.normpath(cell_dir))
    notes = []
    logp = os.path.join(cell_dir, 'out.log')
    L = parse_log(logp)
    part = load_part(cell_dir)
    cfgp = find_config(cell_dir, L)
    cfg = parse_config(cfgp) if cfgp else None
    tr = load_trace(cell_dir, notes)
    if part is None:
        notes.append('part.json: not in the folder; part record fields come from the log only')
    if cfg is None:
        notes.append('config YAML: not in the folder and not at the path the log names; pattern, backend, PE count and '
                     'placement come from the log, the trace and the cell name')

    S = {'schema_version': SCHEMA_VERSION, 'cell': cell}

    # --- release, standard, part ---
    S['release'] = L.get('release') or L.get('release_alt') or (tr['meta']['version'] if tr else None)
    if S['release'] is None:
        notes.append('release: no version in the log or trace')
    cm = tr['meta']['commit'] if tr else None
    if cm is not None and not re.match(r'^[0-9a-f]{7,40}(\+\w+)?$', cm):
        notes.append('commit: the trace header names a build label, not a commit hash; null')
        cm = None
    S['commit'] = cm
    std = (part or {}).get('standard') or L.get('standard') or (cfg or {}).get('std')
    S['standard'] = std
    if std is None:
        notes.append('standard: not found in part.json or the log')
    pname = None
    org_preset = tim_preset = None
    if part and part.get('part'):
        segs = [x.strip() for x in part['part'].split('|')]
        pname = segs[0]
        for x in segs[1:]:
            if x.startswith('organization preset'):
                org_preset = x.replace('organization preset', '').strip()
            if x.startswith('timing preset'):
                tim_preset = x.replace('timing preset', '').strip()
    elif L.get('part_line'):
        m = re.search(r'^\[params\] DRAM part record \S+:\s*(.*?)\s+\(\w+,\s*F\s*[0-9.]+\s*nm', L['part_line'])
        if m:
            pname = m.group(1)
        m = re.search(r';\s*(\w+)\s*/\s*([\w.]+),', L['part_line'])
        if m:
            org_preset, tim_preset = m.group(1), m.group(2)
    S['part'] = pname
    S['organization_preset'] = org_preset
    S['timing_preset'] = tim_preset
    if pname is None:
        notes.append('part: no part record name in part.json or the log')

    # --- backend, noc kind, widths ---
    backend = L.get('backend') or L.get('mode') or (cfg or {}).get('backend') or (cfg or {}).get('noc_model')
    S['backend'] = backend
    if backend is None:
        notes.append('backend: not found (no "Shared buses (... model)" line, Garnet Mode line or config)')
    kinds = [v['kind'] for v in L['bus_levels'].values() if v['kind']]
    if kinds:
        S['noc_kind'] = 'bus' if 'bus' in kinds else 'router'
    elif cfg and cfg.get('kinds'):
        S['noc_kind'] = 'bus' if 'bus' in cfg['kinds'] else 'router'
    else:
        S['noc_kind'] = 'router'
        notes.append('noc_kind: no [bus] level lines in the log (no bus-kind level in this run): "router"')
    S['flit_bits'] = L.get('flit_bits') or (cfg or {}).get('flit_bits')
    if S['flit_bits'] is None:
        notes.append('flit_bits: no "Flit size" line in the log')
    S['link_width_bits'] = (cfg or {}).get('link_width_bits')
    if S['link_width_bits'] is None:
        notes.append('link_width_bits: the run has no single link width (every level has its own: see '
                     'levels[].link_width_bits); null')

    # --- PEs ---
    pe_count = placement = None
    if L.get('pe_line'):
        m = re.search(r'count[ =:]+(\d+)', L['pe_line']) or re.search(r'(\d+)\s*PEs?\b', L['pe_line'])
        pe_count = int(m.group(1)) if m else None
        m = re.search(r'placement[ =:]+(\w+)', L['pe_line'])
        placement = m.group(1) if m else None
    if pe_count is None and L.get('pe_place'):
        placement, pe_count = L['pe_place']
    if pe_count is None and L.get('cores'):
        pe_count = L['cores'][0]
    if pe_count is None and cfg:
        pe_count = cfg.get('pe_count')
    if placement is None and cfg:
        placement = cfg.get('placement')
    S['pe_count'] = pe_count
    S['placement'] = placement
    if pe_count is None:
        notes.append('pe_count: not found in the log or config')
    if placement is None:
        notes.append('placement: not found in the log or config')

    # --- run time ---
    cyc = run_time_from_log(L, notes)
    mhz = (L.get('cores') or (None, None))[1] or L.get('clock_mhz') or (cfg or {}).get('pe_mhz')
    S['run_time_cycles'] = cyc
    if cyc is not None and mhz:
        S['run_time_ns'] = cyc * 1000.0 / mhz
    else:
        S['run_time_ns'] = None
        notes.append('run_time_ns: needs both the cycle count and the PE clock (no "Cores: N @ F MHz" line)')
    # --- (1.14.24) the unloaded network round trip the pricing charges an access (both legs and the PE's local link) ---
    if L.get('l0_network_ns'):
        S['l0_network_ns'] = L['l0_network_ns'][0]
        S['l0_network_source'] = '%s pricing, mean over %d ROI accesses' % (L['l0_network_ns'][2], L['l0_network_ns'][1])
    else:
        S['l0_network_ns'] = None
        notes.append('l0_network_ns: no "[noc] unloaded network round trip" line in the log (a build before 1.14.24, or no bus level)')
    if cyc is not None and L.get('stats_elapsed') and L['stats_elapsed'] != cyc:
        notes.append('run_time_cycles %d differs from the %d ROI cycles the bus statistics were taken over' %
                     (cyc, L['stats_elapsed']))
    roi_s = S['run_time_ns'] * 1e-9 if S['run_time_ns'] else None

    # --- pattern ---
    mix = ((cfg or {}).get('args') or {}).get('--mix') or (L.get('busmb') or {}).get('mix')
    raw = None
    pat = None
    basis = None
    if cfg and cfg.get('pattern_token'):
        raw, basis = cfg['pattern_token'], 'config'
        pat = PATTERN_BY_TOKEN.get(raw.lower())
    else:
        nm = pattern_from_name(cell)
        if nm:
            raw, basis = nm, 'cell name'
            pat = PATTERN_BY_TOKEN.get(nm)
    # target geometry from the run itself
    geo = None
    total_units = to_int((L.get('busmb_layout') or {}).get('total_units'))
    if part:
        geo = Geometry(part, total_units)
    targets = None
    geom_level = None
    bm = L.get('busmb') or {}
    if tr and tr['rows'] and to_int(bm.get('nt')):
        nt = int(bm['nt'])
        cnt = Counter(r[3] for r in tr['rows'])
        if geo and geo.ok and to_int(bm.get('ustart')) is not None and to_int(bm.get('ustep')) is not None:
            # the targets are the units ustart + ustep * k of BUSMB_PARAMS; the trace must show every one of them
            cand = [geo.decode(int(bm['ustart']) + int(bm['ustep']) * k) for k in range(nt)]
            if all(c in cnt for c in cand):
                targets = cand
            else:
                notes.append('driven_level: the targets decoded from BUSMB_PARAMS are not all in the trace; falling '
                             'back to the most-hit banks')
        if targets is None:
            top = cnt.most_common(nt)
            share = sum(c for _, c in top) / float(len(tr['rows']))
            if share >= 0.8 and len(top) == nt:
                targets = [t for t, _ in top]
            else:
                notes.append('driven_level: the %d most-hit banks hold only %.0f%% of the ROI rows; target geometry not '
                             'derived from the trace' % (nt, 100.0 * share))
        if targets:
            geom_level = classify_targets(targets, geo)
            S['target_rows'] = sum(cnt[t] for t in set(targets))   # the ROI rows at the pattern's targets
            # the steady part of a closed-loop cell, one fixed window for every cell: the target rows the element saw
            # complete (t_done_pe_ns) from steady_from_cycles PE cycles into the ROI (after the start's unpriced epochs)
            # until the first stream completes its last target row (every stream still issuing; no straggler tail)
            tset = set(targets)
            S['target_mid_Bps_per_line_byte'] = None
            tds, last = [], {}
            for r in tr['rows']:
                if r[3] in tset and len(r) > 5 and r[5] is not None:
                    tds.append(r[5])
                    if r[5] > last.get(r[4], -1.0):
                        last[r[4]] = r[5]
            t0 = steady_from_cycles * 1000.0 / mhz if mhz else None
            t1 = min(last.values()) if last else None
            n = sum(1 for t in tds if t0 <= t < t1) if t0 is not None and t1 is not None else 0
            S['steady_window'] = {'from_cycles': steady_from_cycles, 't0_ns': t0, 't1_ns': t1, 'rows': n, 'streams': len(last)}
            if t0 is None:
                notes.append('sustained_mid_Bps: null (no PE clock to place the window start)')
            elif t1 is None or t1 <= t0 or n < 50:
                notes.append('sustained_mid_Bps: null (the window from %d cycles to the first stream\'s end holds %d target '
                             'row(s); the cell is too short)' % (steady_from_cycles, n))
            else:
                S['target_mid_Bps_per_line_byte'] = n / ((t1 - t0) * 1e-9)
    mc = mix_class(mix)
    geom_pat = PATTERN_BY_GEOM.get((geom_level, mc)) if geom_level and mc else None
    if pat is None and geom_pat and basis is None:
        pat, raw, basis = geom_pat, None, 'target geometry in the trace'
        raw = '%s x mix %s' % (geom_level, mix)
    if pat is not None and geom_pat is not None and pat != geom_pat:
        notes.append('pattern: the %s says %s but the target geometry in the trace says %s' % (basis, pat, geom_pat))
    if raw is None:
        raw = cell
    if pat is None:
        S['pattern'] = 'other'
        notes.append('pattern: "%s" is not one of sameBG_rd, diffBG_rd, sameBG_wr, sameBG_rw, rank2_rd, random_rd; '
                     'reported as other' % raw)
    else:
        S['pattern'] = pat
    S['pattern_raw'] = raw
    S['mix'] = mix

    # --- levels ---
    tck_ps = None
    for v in L['bus_levels'].values():
        if v.get('tck_ps'):
            tck_ps = tck_ps or v['tck_ps']
    if tck_ps is None and part:
        tck_ps = part.get('tCK_ps')
    if tck_ps and part and part.get('tCK_ps') and int(part['tCK_ps']) != int(tck_ps):
        notes.append('tCK: the [bus] lines say %s ps but part.json says %s ps; the [bus] value is used' %
                     (tck_ps, part['tCK_ps']))

    # refresh: all-bank tRFC and tREFI from the part record's timings
    rfc_ck = refi_ck = None
    rfc_key = None
    if part and part.get('timings_ck'):
        t = part['timings_ck']
        for k in ('nRFC', 'nRFC1', 'nRFCab'):
            if k in t:
                rfc_ck, rfc_key = t[k], k
                break
        refi_ck = t.get('nREFI')
        if part.get('refresh') and part['refresh'] != 'all-bank':
            notes.append('bound_refresh_Bps: part.json refresh mode is %s, not all-bank; the all-bank tRFC is still '
                         'used' % part['refresh'])
    if rfc_ck is None or refi_ck is None:
        notes.append('bound_refresh_Bps: no all-bank tRFC/tREFI (part.json timings_ck nRFC or nRFC1, nREFI) -> null')
    else:
        notes.append('bound_refresh_Bps: bound x (1 - tRFC/tREFI) with the all-bank tRFC = %s (%d ck) over tREFI = '
                     'nREFI (%d ck)' % (rfc_key, rfc_ck, refi_ck))

    # trace-derived per-level quantities
    W_ns = window_us * 1000.0
    tcol = 1 if window_clock == 'done' else 0
    rows = tr['rows'] if tr else []
    src_unit_coord = None
    path_valid = False
    path_counts = {}
    row_cross = None
    levels_present = [lv for lv in LEVELS if lv in L['stats'] or (lv in L['bus_levels'] and
                                                                   L['bus_levels'][lv]['kind'] == 'bus')]
    if rows and geo and geo.ok and cfg and cfg['map']:
        # place every source PE from the config's pe -> unit map and validate against the log's counts
        pe_coord = {pe: geo.decode(u) for pe, u in cfg['map'].items()}
        missing = {r[4] for r in rows if not r[4].startswith('h') and to_int(r[4]) not in pe_coord}
        if missing:
            notes.append('path model: %d source id(s) not in the config PE map; path model off' % len(missing))
        else:
            row_cross = []
            tot = Counter()
            for r in rows:
                if r[4].startswith('h'):
                    cr = {lv: 1 for lv in PATH_LEVELS}
                else:
                    cr = geo.crossings(pe_coord[int(r[4])], r[3])
                row_cross.append(cr)
                for lv, n in cr.items():
                    tot[lv] += n
            path_counts = dict(tot)
            bad = []
            for lv in PATH_LEVELS:
                st = L['stats'].get(lv)
                if st is None or 'reads' not in st:
                    continue
                lg = st['reads'] + st['writes']
                if abs(tot[lv] - lg) > max(0.02 * lg, 25):
                    bad.append('%s trace %d vs log %d' % (lv, tot[lv], lg))
            if bad:
                notes.append('path model (config PE map): does not reproduce the log counts (' + '; '.join(bad) +
                             '); not used')
                row_cross = None
            else:
                path_valid = True
                notes.append('path model: each trace row is placed from its source PE (config map) to its target; the '
                             'per-level crossings reproduce the log counts within 2%')
    levels = []
    for lv in levels_present:
        bl = L['bus_levels'].get(lv)
        st = L['stats'].get(lv)
        d = {'name': lv}
        kind = (bl or {}).get('kind') or (('router' if st and st.get('router') else 'bus') if st else None)
        d['kind'] = kind
        width = L['widths'].get(lv)
        d['link_width_bits'] = width
        burst_bytes = (int(width // 8) if width % 8 == 0 else width / 8.0) if width else None
        d['burst_bytes'] = burst_bytes
        # every data message is one cache line; a level whose burst is narrower than the line needs several bursts per line
        line_bytes = L.get('line_bytes') or LINE_BYTES
        d['line_bytes'] = line_bytes
        d['bursts_per_line'] = (int(-(-line_bytes // burst_bytes)) if burst_bytes and burst_bytes < line_bytes else 1) if burst_bytes else None
        d['bursts_per_line_booked'] = (L.get('line_bursts') or {}).get(lv, 1 if kind == 'bus' else None)
        if kind == 'bus' and d['bursts_per_line'] and d['bursts_per_line_booked'] is not None and d['bursts_per_line_booked'] < d['bursts_per_line']:
            notes.append('level %s: the run books %d burst(s) per %d-B line message but the line needs %d bursts of %g B on '
                         'this wire; the model under-occupies this bus' % (lv, d['bursts_per_line_booked'], line_bytes,
                                                                          d['bursts_per_line'], burst_bytes))
        d['lanes'] = (bl or {}).get('lanes')
        sp = (bl or {}).get('spacing')
        nbl = (bl or {}).get('nbl')
        d['spacing_ck'] = sp
        d['rank_switch_spacing_ck'] = (bl or {}).get('switch')
        d['tck_ps'] = tck_ps
        wire = None
        if part and part.get('network', {}).get('levels', {}).get(lv, {}).get('wire'):
            wire = part['network']['levels'][lv]['wire']
        else:
            wire = wire_from_table(std, lv, kind, part)
            if wire:
                notes.append('level %s: wire from script table' % lv)
        d['wire'] = wire
        # bound
        d['bound_Bps'] = d['bound_refresh_Bps'] = d['bound_rank_switch_Bps'] = d['bound_mix_Bps'] = d['bound_mix_basis'] = None
        d['bound_basis'] = None
        if kind == 'bus' and sp and burst_bytes and tck_ps and 'RD->RD' in sp:
            eff = max(sp['RD->RD'], nbl or 0)
            d['bound_Bps'] = burst_bytes / (eff * tck_ps * 1e-12)
            d['bound_basis'] = '%g B per burst / RD->RD spacing %d ck x tCK %d ps' % (burst_bytes, eff, tck_ps)
            if rfc_ck is not None and refi_ck:
                d['bound_refresh_Bps'] = d['bound_Bps'] * (1.0 - float(rfc_ck) / float(refi_ck))
            # the bound of the cell's own mix, an upper bound on the wire: R = RD->RD, W = WR->WR, RW = (RD->RD + WR->WR) / 2
            # per burst (reads and writes each batched; every read-write turnaround only lowers the rate)
            d['bound_mix_Bps'] = None
            d['bound_mix_basis'] = None
            mix_ck = None
            if mc == 'R':
                mix_ck, why_mix = float(eff), 'RD->RD %d ck' % eff
            elif mc == 'W' and 'WR->WR' in sp:
                mix_ck = float(max(sp['WR->WR'], nbl or 0)); why_mix = 'WR->WR %g ck' % mix_ck
            elif mc == 'RW' and 'WR->WR' in sp:
                mix_ck = (eff + max(sp['WR->WR'], nbl or 0)) / 2.0
                why_mix = '(RD->RD %d + WR->WR %d) / 2 ck' % (eff, max(sp['WR->WR'], nbl or 0))
            # strict line alternation (each line's direction the other of the line before), per two lines of b bursts:
            # (b-1) RD->RD + RD->WR + (b-1) WR->WR + WR->RD. Several streams interleave on the bus in no fixed order, so a
            # cell's rate lies between this and bound_mix_Bps (no turnaround at all)
            d['bound_strict_alternation_Bps'] = d['bound_strict_alternation_basis'] = None
            if mc == 'RW' and 'WR->WR' in sp and 'RD->WR' in sp and 'WR->RD' in sp:
                b = d['bursts_per_line'] or 1
                ww = max(sp['WR->WR'], nbl or 0); rw = max(sp['RD->WR'], nbl or 0); wr = max(sp['WR->RD'], nbl or 0)
                ck2 = (b - 1) * eff + rw + (b - 1) * ww + wr
                d['bound_strict_alternation_Bps'] = 2.0 * b * burst_bytes / (ck2 * tck_ps * 1e-12)
                d['bound_strict_alternation_basis'] = ('per two lines of %d bursts: %d x RD->RD %d + RD->WR %d + %d x WR->WR %d + '
                                                       'WR->RD %d = %d ck' % (b, b - 1, eff, rw, b - 1, ww, wr, ck2))
            if mix_ck:
                d['bound_mix_Bps'] = burst_bytes / (mix_ck * tck_ps * 1e-12)
                d['bound_mix_basis'] = '%g B per burst / %s x tCK %d ps (mix %s)' % (burst_bytes, why_mix, tck_ps, mix)
            sw = d['rank_switch_spacing_ck']
            if sw and 'RD->RD' in sw:
                d['bound_rank_switch_Bps'] = burst_bytes / (max(sw['RD->RD'], nbl or 0) * tck_ps * 1e-12)
            if not (bl or {}).get('labelled'):
                notes.append('level %s: legacy [bus] rule format (no "data-burst spacing" label): RD->WR and WR->RD '
                             'are command-to-command values; the bound uses RD->RD only' % lv)
            if mc in ('W', 'RW') and 'WR->WR' in sp and (max(sp['WR->WR'], nbl or 0) != eff or
                                                         max(sp.get('WR->RD', 0), nbl or 0) != eff):
                notes.append('level %s: the cell writes (mix %s) but bound_Bps uses RD->RD = %d ck, while WR->WR = %d ck '
                             'and WR->RD = %s ck; ratios against bound_Bps understate a write-bound cell: recompute '
                             'from spacing_ck if a write bound is wanted' % (lv, mix, eff, sp['WR->WR'],
                                                                              sp.get('WR->RD', 'n/a')))
            if d['bound_rank_switch_Bps'] is not None and S['pattern'] == 'rank2_rd':
                notes.append('level %s: pattern rank2 alternates ranks, but bound_Bps is the same-rank bound; the '
                             'rank-switch bound is bound_rank_switch_Bps' % lv)
        elif kind == 'bus':
            why = []
            if not sp or 'RD->RD' not in (sp or {}):
                why.append('no RD->RD spacing')
            if not burst_bytes:
                why.append('no "[bus] width level %s" line (burst bytes unknown)' % lv)
            if not tck_ps:
                why.append('no tCK')
            notes.append('level %s: bound_Bps null (%s)' % (lv, ', '.join(why)))
        else:
            notes.append('level %s: router level, no shared wire and no bound' % lv)
        # log counters
        src = {'rules': 'log' if bl else None, 'transfers': None, 'window': None, 'latency': None}
        log_count = None
        d['util_busiest'] = d['util_mean'] = d['active_buses'] = None
        d['wait_mean_ns'] = d['wait_max_ns'] = None
        if st and 'reads' in st:
            log_count = st['reads'] + st['writes']
            if 'util_busiest_pct' in st:
                d['util_busiest'] = st['util_busiest_pct'] / 100.0
                d['util_mean'] = st.get('util_mean_pct', 0.0) / 100.0
            elif 'util_pct' in st:
                d['util_busiest'] = st['util_pct'] / 100.0
            d['active_buses'] = st.get('active')
            if mhz and 'wait_mean' in st:
                d['wait_mean_ns'] = st['wait_mean'] * 1000.0 / mhz
                d['wait_max_ns'] = st.get('wait_max', 0) * 1000.0 / mhz
        # transfers and bytes
        transfers = None
        if log_count is not None:
            transfers = log_count
            src['transfers'] = 'log'
        elif rows and lv in path_counts:
            transfers = path_counts[lv]
            src['transfers'] = 'trace'
        elif rows and lv in ('bank_group', 'chip') and not L['stats']:
            transfers = len(rows)
            src['transfers'] = 'trace'
            notes.append('level %s: transfers from the trace, target side only (no per-level counts in the log)' % lv)
        d['transfers'] = transfers
        d['bytes'] = (transfers * line_bytes) if transfers is not None else None   # a transfer is one line message
        if isinstance(d['bytes'], float) and d['bytes'] == int(d['bytes']):
            d['bytes'] = int(d['bytes'])
        if transfers is None:
            notes.append('level %s: transfers null (no per-level count in the log, no usable trace)' % lv)
        d['sustained_Bps'] = (d['bytes'] / roi_s) if (d['bytes'] is not None and roi_s) else None
        # window, sustained busiest unit and latency from the trace
        d['window_us'] = window_us
        d['busiest_window_Bps'] = None
        d['sustained_busiest_unit_Bps'] = None
        d['lat_mean_ns'] = d['lat_p95_ns'] = None
        lw = (bl or {}).get('window_Bps') or (st or {}).get('window_Bps')
        crossing_rows = None   # indices of the trace rows that cross this level
        if lw is not None:
            d['busiest_window_Bps'] = lw
            src['window'] = 'log'
        if rows:
            if log_count == 0:
                crossing_rows = []
                note_why = 'the log counts no data message at this level'
            elif row_cross is not None and path_valid and lv in PATH_LEVELS:
                crossing_rows = [i for i, cr in enumerate(row_cross) if cr[lv] > 0]
                note_why = 'rows placed by the path model'
            elif lv == 'bank_group' and (log_count is None or log_count >= len(rows)):
                crossing_rows = list(range(len(rows)))
                note_why = ('every row assumed to cross its target bank group (a message always passes the bank group '
                            'of its target)')
            else:
                crossing_rows = None
                note_why = ('the sources are not placed (no config PE map, or it does not reproduce the log counts), '
                            'so the trace cannot say which of its %d rows cross this level (the log counts %s data '
                            'messages); a source in the target\'s own bank group, for one, never reaches the chip bus' %
                            (len(rows), log_count))
            if crossing_rows is not None:
                lat = sorted(rows[i][1] - rows[i][0] for i in crossing_rows)
                if lat:
                    d['lat_mean_ns'] = sum(lat) / len(lat)
                    d['lat_p95_ns'] = percentile_nearest_rank(lat, 0.95)
                    src['latency'] = 'trace'
                if kind in ('bus', 'router') and lv in PATH_LEVELS and lv != 'bank':   # a router node: its wire's rate too
                    nodecount = Counter()
                    wincount = Counter()
                    for i in crossing_rows:
                        r = rows[i]
                        nd = geo.wire_key(lv, r[3]) if geo else _node_nogeo(lv, r[3])
                        nodecount[nd] += 1
                        wincount[(nd, int(r[tcol] // W_ns))] += 1
                    if wincount and d['busiest_window_Bps'] is None:
                        mxw = max(wincount.values())
                        d['busiest_window_Bps'] = mxw * line_bytes * 1e9 / W_ns
                        src['window'] = 'trace'
                    elif not wincount and d['busiest_window_Bps'] is None:
                        d['busiest_window_Bps'] = 0.0
                        src['window'] = 'log' if log_count == 0 else 'trace'
                    if nodecount and roi_s:
                        d['sustained_busiest_unit_Bps'] = max(nodecount.values()) * line_bytes / roi_s
                    elif roi_s:
                        d['sustained_busiest_unit_Bps'] = 0.0
                    if crossing_rows:
                        notes.append('level %s: busiest_window_Bps from the trace (%s); %g us fixed bins on the trace '
                                     'clock t_%s_ns, per target-side node; %s' % (lv, 'controller-side times',
                                                                                  window_us, window_clock, note_why))
                    else:
                        notes.append('level %s: window 0: %s' % (lv, note_why))
            elif kind == 'bus':
                notes.append('level %s: busiest_window_Bps null: %s' % (lv, note_why))
        elif kind == 'bus' and d['busiest_window_Bps'] is None:
            notes.append('level %s: busiest_window_Bps null (no trace.csv.gz and no window field in the log)' % lv)
        d['source'] = src
        if (src['window'] == 'trace' and d['busiest_window_Bps'] is not None and d['bound_Bps'] and
                d['busiest_window_Bps'] > 1.01 * d['bound_Bps']):
            notes.append('level %s: busiest_window_Bps is %.3f x bound_Bps; the window comes from controller-side '
                         'trace times, which the DRAM replay does not limit by this bus (see the dramReplay note), '
                         'so it is not a measurement of the wire' % (lv, d['busiest_window_Bps'] / d['bound_Bps']))
        # the rate one wire of the level sustained (a ratio is against one wire's bound); the level's total over
        # all its buses (each line crosses a bus at the source and one at the target) is sustained_level_Bps
        d['sustained_level_Bps'] = d['sustained_Bps']
        if d.get('sustained_busiest_unit_Bps') is not None:
            d['sustained_Bps'] = d['sustained_busiest_unit_Bps']
            d['sustained_basis'] = 'the busiest wire of the level: its crossing rows x %d B / ROI time' % line_bytes
        elif kind == 'bus' and d['sustained_Bps'] is not None:
            d['sustained_basis'] = 'the level total over all its buses (no per-wire placement of the trace rows)'
            notes.append('level %s: sustained_Bps is the level total over all its buses, not one wire' % lv)
        # host / pe split
        d['host'] = None
        d['pe'] = None
        d['_crossing_rows'] = crossing_rows
        levels.append(d)

    # host/pe split only when the log shows host traffic on the levels
    if L.get('host_on_levels') or any(v.get('has_host') for v in L['stats'].values()):
        host_flag = True
    else:
        host_flag = False
    if host_flag and rows:
        notes.append('host/pe split: from trace rows by source class (host source ids start with "h"); transfers count '
                     'rows at the target side, not node crossings, so they do not add up to the level totals')
        for d in levels:
            cr = d['_crossing_rows']
            if not cr or not d.get('burst_bytes'):
                continue
            for cls, test in (('host', lambda s: s.startswith('h')), ('pe', lambda s: not s.startswith('h'))):
                sel = [i for i in cr if test(rows[i][4])]
                bb = d['line_bytes']
                lat = sorted(rows[i][1] - rows[i][0] for i in sel)
                wc = Counter()
                for i in sel:
                    nd = geo.wire_key(d['name'], rows[i][3]) if geo else _node_nogeo(d['name'], rows[i][3])
                    wc[(nd, int(rows[i][tcol] // W_ns))] += 1
                d[cls] = {'transfers': len(sel), 'bytes': len(sel) * bb,
                          'lat_mean_ns': (sum(lat) / len(lat)) if lat else None,
                          'lat_p95_ns': percentile_nearest_rank(lat, 0.95),
                          'busiest_window_Bps': (max(wc.values()) * bb * 1e9 / W_ns) if wc else 0.0}
    else:
        notes.append('host/pe split: null (no host_on_levels setting and no per-class [bus] fields in the log)')
    for d in levels:
        d.pop('_crossing_rows', None)
    S['levels'] = levels

    # replay note: why trace times are not bus-limited
    if L.get('replay_removed'):
        a, b = L['replay_removed']
        notes.append('dramReplay: %d of %d bus timing constraints above the bank tier were removed from the DRAM replay '
                     '(bank-parallel controller): trace-derived windows are controller-side times and are not limited by '
                     'the level bus spacing' % (a, a + b))
    if tr:
        notes.append('trace: %d ROI rows; latency = t_done_ns - t_ctrl_ns (not t_done_pe_ns)' % len(rows))

    # --- driven level ---
    drv = None
    by_pat = DRIVEN_BY_PATTERN.get(S['pattern'])
    if geom_level and by_pat and geom_level != by_pat:
        notes.append('driven_level: target geometry says %s but pattern %s is designed for %s; null' %
                     (geom_level, S['pattern'], by_pat))
    elif geom_level:
        drv = geom_level
        notes.append('driven_level: %s, from the target geometry (BUSMB_PARAMS units and the trace)' % drv)
    elif by_pat:
        drv = by_pat
        notes.append('driven_level: %s, from the pattern design (target geometry not derivable here)' % drv)
    else:
        notes.append('driven_level: null (pattern %s and the run geometry do not settle it)' % S['pattern'])
    S['driven_level'] = None
    S['driven_ratio'] = None
    mid = S.pop('target_mid_Bps_per_line_byte', None)
    S['_mid'] = mid
    if drv and mid is not None:
        dl0 = next((x for x in levels if x['name'] == drv), None)
        if dl0 is not None:
            dl0['sustained_mid_Bps'] = mid * (dl0.get('line_bytes') or LINE_BYTES)
            dl0['sustained_mid_basis'] = steady_basis(S)
    if drv:
        dl = next((x for x in levels if x['name'] == drv), None)
        if dl is None or dl.get('kind') != 'bus':
            notes.append('driven_level: %s is not a bus-kind level in this run; null' % drv)
        else:
            S['driven_level'] = drv
            if (dl.get('lanes') or 1) > 1:
                notes.append('driven_level: %s has %d lanes; bound_Bps and the windows are per lane (one wire)' %
                             (drv, dl['lanes']))
            if dl.get('busiest_window_Bps') is not None and (dl.get('bound_mix_Bps') or dl.get('bound_Bps')):
                S['driven_ratio'] = dl['busiest_window_Bps'] / (dl.get('bound_mix_Bps') or dl['bound_Bps'])
            else:
                notes.append('driven_ratio: null (busiest window or bound of %s is null)' % drv)
    S['clock_mhz'] = L.get('clock_mhz')
    S['notes'] = notes
    return S


def pair_router_cells(summaries):
    """A router cell (no bus-kind level) takes its bus-kind pair's bounds and driven level: the same cell name with the
    bus variant (det for rtr), the same standard and pattern. Its own up-link bound (width x network clock) is added."""
    by_cell = {S['cell']: S for S in summaries}
    for S in summaries:
        if S.get('noc_kind') != 'router':
            continue
        m = re.match(r'^(.*?)_rtr_(.*)$', S['cell'])
        P = by_cell.get('%s_det_%s' % (m.group(1), m.group(2))) if m else None
        if P is None or P.get('noc_kind') != 'bus':
            S['notes'].append('paired bus cell: none in this set (name with _det_ for _rtr_); bounds null')
            continue
        S['paired_bus_cell'] = P['cell']
        pl = {x['name']: x for x in P['levels']}
        mhz = S.get('clock_mhz')
        for d in S['levels']:
            q = pl.get(d['name'])
            if d.get('link_width_bits') and mhz:
                d['router_link_bound_Bps'] = d['link_width_bits'] / 8.0 * mhz * 1e6
            if q and q.get('kind') == 'bus':
                for k in ('bound_Bps', 'bound_mix_Bps', 'bound_mix_basis', 'bound_refresh_Bps', 'bound_rank_switch_Bps', 'bound_strict_alternation_Bps', 'bound_strict_alternation_basis', 'wire'):
                    d[k] = q.get(k)
                d['bound_basis'] = 'the paired bus cell %s: %s' % (P['cell'], q.get('bound_basis'))
        if P.get('driven_level') and not any(x['name'] == P['driven_level'] for x in S['levels']):
            # a router run prints no per-level lines: the driven wire's own entry, every target row crossing it
            q = pl[P['driven_level']]
            d = {'name': q['name'], 'kind': 'router', 'line_bytes': q.get('line_bytes') or LINE_BYTES, 'source': {}}
            for k in ('bound_Bps', 'bound_mix_Bps', 'bound_mix_basis', 'bound_refresh_Bps', 'bound_rank_switch_Bps', 'bound_strict_alternation_Bps', 'bound_strict_alternation_basis', 'wire'):
                d[k] = q.get(k)
            d['bound_basis'] = 'the paired bus cell %s: %s' % (P['cell'], q.get('bound_basis'))
            d['busiest_window_Bps'] = None
            rt = S.get('run_time_ns')
            if S.get('_mid') is not None:
                d['sustained_mid_Bps'] = S['_mid'] * d['line_bytes']
                d['sustained_mid_basis'] = steady_basis(S)
            if S.get('target_rows') is not None and rt:
                d['sustained_Bps'] = S['target_rows'] * d['line_bytes'] / (rt * 1e-9)
                d['sustained_basis'] = ('the pattern\'s target rows x %d B / ROI time (every target row crosses the targets\' '
                                        '%s node%s)' % (d['line_bytes'], d['name'],
                                                        '; rank2: only the cross-rank rows do, an upper estimate'
                                                        if S.get('pattern') == 'rank2_rd' else ''))
            else:
                d['sustained_Bps'] = None
            S['levels'].append(d)
        if P.get('driven_level'):
            S['driven_level'] = P['driven_level']
            S['driven_level_basis'] = 'the paired bus cell %s' % P['cell']
            dl = next((x for x in S['levels'] if x['name'] == S['driven_level']), None)
            b = dl and (dl.get('bound_mix_Bps') or dl.get('bound_Bps'))
            if dl and b and dl.get('busiest_window_Bps') is not None:
                S['driven_ratio'] = dl['busiest_window_Bps'] / b
            elif dl and b and dl.get('sustained_Bps') is not None:
                S['driven_ratio'] = dl['sustained_Bps'] / b
        S['notes'].append('router cell: bounds and driven level from the paired bus cell %s (the wire the router stands in '
                          'for); router_link_bound_Bps = the level\'s link width x the network clock' % P['cell'])


def _node_nogeo(level, c):
    if level == 'bank_group':
        return c[:3]
    if level == 'chip':
        return c[:2]
    if level == 'channel':
        return (c[0],)
    return c


# ----------------------------------------------------------------------------------------------------------------------
# check, manifest, driver
# ----------------------------------------------------------------------------------------------------------------------
def check_summary(S):
    bad = 0
    out = []
    for d in S['levels']:
        w, b = d.get('busiest_window_Bps'), d.get('bound_mix_Bps') or d.get('bound_Bps')
        if w is None or b is None:
            if d.get('kind') == 'bus':
                out.append('CHK-NA %s %s busiest_window_Bps=%s bound_Bps=%s' % (S['cell'], d['name'], w, b))
            continue
        ok = w <= b * 1.01
        trace = (d.get('source') or {}).get('window') == 'trace'
        if not ok and not trace:
            bad += 1
        # a trace window is timed on the controller's replay clock, not on the wire: over the bound it is information
        tag = 'CHK-OK' if ok else ('CHK-INFO' if trace else 'CHK-XX')
        out.append('%s %s %s busiest_window_Bps=%.1f bound=%.1f (%s) ratio=%.4f window_source=%s' %
                   (tag, S['cell'], d['name'], w, b, 'mix' if d.get('bound_mix_Bps') else 'RD->RD',
                    w / b if b else float('nan'), (d.get('source') or {}).get('window')))
    return out, bad


def write_summary(cell_dir, S):
    S.pop('_mid', None)
    p = os.path.join(cell_dir, 'summary.json')
    text = json.dumps(clean(S), sort_keys=True, indent=2, ensure_ascii=True) + '\n'
    with open(p, 'w', encoding='utf-8', newline='\n') as f:
        f.write(text)
    return p


MANIFEST_COLS = ['cell', 'path', 'standard', 'backend', 'noc_kind', 'pattern', 'pe_count', 'out_log_md5',
                 'summary_md5']


def update_manifest(path, entries):
    rows = {}
    if os.path.isfile(path):
        with open(path, 'r', encoding='utf-8', newline='') as f:
            for r in csv.DictReader(f):
                if r.get('cell'):
                    rows[r['cell']] = r
    for e in entries:
        rows[e['cell']] = {k: ('' if e.get(k) is None else str(e[k])) for k in MANIFEST_COLS}
    with open(path, 'w', encoding='utf-8', newline='') as f:
        w = csv.writer(f, lineterminator='\n')
        w.writerow(MANIFEST_COLS)
        for c in sorted(rows):
            w.writerow([rows[c].get(k, '') for k in MANIFEST_COLS])


def find_cells(dirpath):
    out = []
    for n in sorted(os.listdir(dirpath)):
        p = os.path.join(dirpath, n)
        if os.path.isdir(p) and os.path.isfile(os.path.join(p, 'out.log')):
            out.append(p)
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description='Write summary.json for bus-microbenchmark cell folders.')
    ap.add_argument('cells', nargs='*', help='cell folders (each holds out.log)')
    ap.add_argument('--all', metavar='DIR', help='every cell folder directly under DIR')
    ap.add_argument('--manifest', metavar='FILE', help='write or update a CSV manifest')
    ap.add_argument('--check', action='store_true', help='print CHK-OK / CHK-XX per level (window <= bound x 1.01)')
    ap.add_argument('--no-write', action='store_true', help='do not write summary.json (print it with one cell)')
    ap.add_argument('--window-us', type=float, default=20.0, help='window length in us (default 20)')
    ap.add_argument('--window-clock', choices=['done', 'ctrl'], default='done',
                    help='trace time column the windows are binned on (default t_done_ns)')
    ap.add_argument('--steady-from-cycles', type=int, default=160000,
                    help='start of the steady window (sustained_mid_Bps), in PE cycles into the ROI (default 160000: '
                         'the 16 first load-pricing epochs of 10000 cycles)')
    a = ap.parse_args(argv)
    cells = list(a.cells)
    if a.all:
        cells += find_cells(a.all)
    if not cells:
        ap.error('no cell folders given')
    entries, nxx, errs = [], 0, 0
    built = []
    for c in cells:
        if not os.path.isfile(os.path.join(c, 'out.log')):
            sys.stderr.write('skip %s: no out.log\n' % c)
            errs += 1
            continue
        try:
            S = build_summary(c, a.window_us, a.window_clock, a.steady_from_cycles)
        except Exception as e:   # one bad cell must not stop the others
            sys.stderr.write('error in %s: %s: %s\n' % (c, type(e).__name__, e))
            errs += 1
            continue
        built.append((c, S))
    pair_router_cells([S for _, S in built])
    for c, S in built:
        if a.no_write:
            if len(cells) == 1:
                sys.stdout.write(json.dumps(clean(S), sort_keys=True, indent=2) + '\n')
        else:
            sp = write_summary(c, S)
        if a.check:
            lines, bad = check_summary(S)
            nxx += bad
            for ln in lines:
                print(ln)
        if a.manifest and not a.no_write:
            rel = os.path.relpath(os.path.abspath(c), os.path.dirname(os.path.abspath(a.manifest)))
            entries.append({'cell': S['cell'], 'path': rel.replace(os.sep, '/'), 'standard': S['standard'],
                            'backend': S['backend'], 'noc_kind': S['noc_kind'], 'pattern': S['pattern'],
                            'pe_count': S['pe_count'], 'out_log_md5': md5_file(os.path.join(c, 'out.log')),
                            'summary_md5': md5_file(sp)})
    if a.manifest and entries:
        update_manifest(a.manifest, entries)
    return 2 if errs else (1 if nxx else 0)


if __name__ == '__main__':
    sys.exit(main())
