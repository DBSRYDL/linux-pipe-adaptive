#!/usr/bin/env python3
"""v3 analysis: tables (markdown) and SVG charts from ~/lpa-v3 results.

Pure Python (no numpy/matplotlib). Every number comes from a result file;
missing data is left out and reported as missing, never filled in.
usage: analyze.py [V3_DIR] [OUT_DIR]
"""
import csv, glob, math, os, re, statistics, sys

HOME = os.path.expanduser('~')
V3 = sys.argv[1] if len(sys.argv) > 1 else f'{HOME}/lpa-v3'
OUT = sys.argv[2] if len(sys.argv) > 2 else f'{V3}/analysis'
os.makedirs(OUT, exist_ok=True)
CELLS = ['U64', 'LEG16', 'LEG2', 'NEW', 'NEWnoidle', 'NEW16']
CELL_DESC = {
    'U64': 'original Linux, 64 KiB fixed',
    'LEG16': 'legacy adaptive G3-S1, min 16 slots (64 KiB)',
    'LEG2': 'legacy adaptive G3-S1, min 2 slots (8 KiB)',
    'NEW': 'new v3 G3-S1, min 2 slots + idle reclaim 1 s',
    'NEWnoidle': 'new v3 G3-S1, min 2 slots, idle reclaim off',
    'NEW16': 'new v3 G3-S1, min 16 slots + idle reclaim 1 s',
}
COLORS = ['#4e79a7', '#f28e2b', '#e15759', '#59a14f', '#76b7b2', '#b07aa1',
          '#edc948', '#9c755f', '#bab0ac', '#ff9da7']


def num(v):
    try:
        f = float(v)
        return f
    except (TypeError, ValueError):
        return None


def parse_kv(line):
    d = {}
    for tok in line.split()[1:]:
        if '=' in tok:
            k, v = tok.split('=', 1)
            d[k] = v
    return d


def load_rows(pattern):
    rows = []
    for f in sorted(glob.glob(pattern)):
        src = os.path.basename(f).rsplit('.', 1)[0]
        for line in open(f, errors='replace'):
            if line.startswith('V3ROW') or line.startswith('V3TL'):
                d = parse_kv(line)
                d['_src'] = src
                d['_t'] = 'row' if line.startswith('V3ROW') else 'tl'
                rows.append(d)
    return rows


def mean_sd(xs):
    xs = [x for x in xs if x is not None]
    if not xs:
        return None, None, 0
    if len(xs) == 1:
        return xs[0], 0.0, 1
    return statistics.mean(xs), statistics.stdev(xs), len(xs)


def fmt(m, sd=None, n=None, nd=1):
    if m is None:
        return 'n/a'
    s = f'{m:.{nd}f}'
    if sd is not None and n and n > 1:
        s += f' ± {sd:.{nd}f}'
    if n is not None:
        s += f' (n={n})'
    return s


# ---------------------------------------------------------------- SVG
def esc(s):
    return str(s).replace('&', '&amp;').replace('<', '&lt;').replace('>', '&gt;')


def nice_max(v):
    if v <= 0:
        return 1
    e = 10 ** math.floor(math.log10(v))
    for m in (1, 1.2, 1.5, 2, 2.5, 3, 4, 5, 6, 8, 10):
        if m * e >= v:
            return m * e
    return 10 * e


def svg_bar(path, title, groups, series, ylabel, errs=None, note=''):
    """groups: x labels; series: list of (name, [values per group])."""
    W, H, L, R, T, B = 900, 460, 80, 20, 50, 110
    vals = [v for _, vs in series for v in vs if v is not None]
    if not vals:
        return False
    ymin = min(0, min(vals))
    ymax = nice_max(max(vals) * 1.1 if max(vals) > 0 else 1)
    if ymin < 0:
        ymin = -nice_max(-ymin * 1.1)
    pw, ph = W - L - R, H - T - B
    y = lambda v: T + ph * (ymax - v) / (ymax - ymin)
    o = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" font-family="sans-serif" font-size="12">',
         f'<rect width="{W}" height="{H}" fill="white"/>',
         f'<text x="{W/2}" y="22" text-anchor="middle" font-size="15" font-weight="bold">{esc(title)}</text>']
    for i in range(6):
        v = ymin + (ymax - ymin) * i / 5
        o.append(f'<line x1="{L}" x2="{W-R}" y1="{y(v):.1f}" y2="{y(v):.1f}" stroke="#ddd"/>')
        o.append(f'<text x="{L-6}" y="{y(v)+4:.1f}" text-anchor="end">{v:g}</text>')
    o.append(f'<line x1="{L}" x2="{W-R}" y1="{y(0):.1f}" y2="{y(0):.1f}" stroke="#333"/>')
    o.append(f'<text transform="translate(18,{T+ph/2}) rotate(-90)" text-anchor="middle">{esc(ylabel)}</text>')
    ng, ns = len(groups), len(series)
    gw = pw / max(ng, 1)
    bw = gw * 0.8 / max(ns, 1)
    for gi, g in enumerate(groups):
        x0 = L + gi * gw + gw * 0.1
        for si, (name, vs) in enumerate(series):
            v = vs[gi] if gi < len(vs) else None
            if v is None:
                continue
            x = x0 + si * bw
            y1, y2 = sorted((y(0), y(v)))
            o.append(f'<rect x="{x:.1f}" y="{y1:.1f}" width="{bw-1:.1f}" height="{max(y2-y1,0.5):.1f}" fill="{COLORS[si % len(COLORS)]}"><title>{esc(name)} {esc(g)}: {v:.3g}</title></rect>')
            if errs and errs[si][gi]:
                e = errs[si][gi]
                xc = x + bw / 2
                o.append(f'<line x1="{xc:.1f}" x2="{xc:.1f}" y1="{y(v+e):.1f}" y2="{y(v-e):.1f}" stroke="#222"/>')
        o.append(f'<text transform="translate({L+gi*gw+gw/2:.1f},{T+ph+14}) rotate(30)" font-size="11">{esc(g)}</text>')
    lx = L
    for si, (name, _) in enumerate(series):
        o.append(f'<rect x="{lx}" y="{H-22}" width="12" height="12" fill="{COLORS[si % len(COLORS)]}"/>')
        o.append(f'<text x="{lx+16}" y="{H-12}">{esc(name)}</text>')
        lx += 16 + 7.5 * len(name) + 18
    if note:
        o.append(f'<text x="{W-R}" y="{H-40}" text-anchor="end" font-size="10" fill="#555">{esc(note)}</text>')
    o.append('</svg>')
    open(path, 'w').write('\n'.join(o))
    return True


def svg_line(path, title, series, xlabel, ylabel, note='', ymax=None):
    """series: list of (name, [(x, y), ...])."""
    W, H, L, R, T, B = 900, 430, 80, 20, 50, 80
    pts = [p for _, ps in series for p in ps if p[1] is not None]
    if not pts:
        return False
    xmax = max(p[0] for p in pts) or 1
    ym = ymax or nice_max(max(p[1] for p in pts) * 1.05 or 1)
    pw, ph = W - L - R, H - T - B
    X = lambda v: L + pw * v / xmax
    Y = lambda v: T + ph * (1 - v / ym)
    o = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" font-family="sans-serif" font-size="12">',
         f'<rect width="{W}" height="{H}" fill="white"/>',
         f'<text x="{W/2}" y="22" text-anchor="middle" font-size="15" font-weight="bold">{esc(title)}</text>']
    for i in range(6):
        v = ym * i / 5
        o.append(f'<line x1="{L}" x2="{W-R}" y1="{Y(v):.1f}" y2="{Y(v):.1f}" stroke="#ddd"/>')
        o.append(f'<text x="{L-6}" y="{Y(v)+4:.1f}" text-anchor="end">{v:g}</text>')
        xv = xmax * i / 5
        o.append(f'<text x="{X(xv):.1f}" y="{T+ph+16}" text-anchor="middle">{xv:g}</text>')
    o.append(f'<text x="{L+pw/2}" y="{T+ph+34}" text-anchor="middle">{esc(xlabel)}</text>')
    o.append(f'<text transform="translate(18,{T+ph/2}) rotate(-90)" text-anchor="middle">{esc(ylabel)}</text>')
    for si, (name, ps) in enumerate(series):
        ps = [p for p in ps if p[1] is not None]
        if not ps:
            continue
        d = ' '.join(f'{X(a):.1f},{Y(min(b, ym)):.1f}' for a, b in ps)
        o.append(f'<polyline fill="none" stroke="{COLORS[si % len(COLORS)]}" stroke-width="2" points="{d}"><title>{esc(name)}</title></polyline>')
    lx = L
    for si, (name, _) in enumerate(series):
        o.append(f'<rect x="{lx}" y="{H-20}" width="12" height="12" fill="{COLORS[si % len(COLORS)]}"/>')
        o.append(f'<text x="{lx+16}" y="{H-10}">{esc(name)}</text>')
        lx += 16 + 7.5 * len(name) + 18
    if note:
        o.append(f'<text x="{W-R}" y="{T-8}" text-anchor="end" font-size="10" fill="#555">{esc(note)}</text>')
    o.append('</svg>')
    open(path, 'w').write('\n'.join(o))
    return True


def svg_scatter(path, title, pts, xlabel, ylabel, note=''):
    """pts: list of (label, x, y, xerr, yerr)."""
    W, H, L, R, T, B = 900, 460, 80, 30, 50, 60
    if not pts:
        return False
    xm = nice_max(max(p[1] for p in pts) * 1.1)
    ym = nice_max(max(p[2] for p in pts) * 1.1)
    pw, ph = W - L - R, H - T - B
    X = lambda v: L + pw * v / xm
    Y = lambda v: T + ph * (1 - v / ym)
    o = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" font-family="sans-serif" font-size="12">',
         f'<rect width="{W}" height="{H}" fill="white"/>',
         f'<text x="{W/2}" y="22" text-anchor="middle" font-size="15" font-weight="bold">{esc(title)}</text>']
    for i in range(6):
        o.append(f'<text x="{L-6}" y="{Y(ym*i/5)+4:.1f}" text-anchor="end">{ym*i/5:g}</text>')
        o.append(f'<line x1="{L}" x2="{W-R}" y1="{Y(ym*i/5):.1f}" y2="{Y(ym*i/5):.1f}" stroke="#ddd"/>')
        o.append(f'<text x="{X(xm*i/5):.1f}" y="{T+ph+16}" text-anchor="middle">{xm*i/5:g}</text>')
    o.append(f'<text x="{L+pw/2}" y="{T+ph+36}" text-anchor="middle">{esc(xlabel)}</text>')
    o.append(f'<text transform="translate(18,{T+ph/2}) rotate(-90)" text-anchor="middle">{esc(ylabel)}</text>')
    for i, (lab, x, y, xe, ye) in enumerate(pts):
        c = COLORS[i % len(COLORS)]
        o.append(f'<circle cx="{X(x):.1f}" cy="{Y(y):.1f}" r="6" fill="{c}"/>')
        o.append(f'<text x="{X(x)+9:.1f}" y="{Y(y)-8:.1f}">{esc(lab)}</text>')
    if note:
        o.append(f'<text x="{W-R}" y="{H-8}" text-anchor="end" font-size="10" fill="#555">{esc(note)}</text>')
    o.append('</svg>')
    open(path, 'w').write('\n'.join(o))
    return True


md = []
charts = []


def chart(fname, ok, caption):
    if ok:
        charts.append((fname, caption))
        md.append(f'![{caption}](charts/{fname})\n')


os.makedirs(f'{OUT}/charts', exist_ok=True)
C = lambda n: f'{OUT}/charts/{n}'

# ---------------------------------------------------------------- synthetic
syn = [r for r in (load_rows(f'{V3}/results/syn-*.rows') + load_rows(f'{V3}/results/w9z-*.rows')) if 'w' in r and r['_t'] == 'row']
rep = [r for r in load_rows(f'{V3}/results/rep-*.rows') if 'w' in r and r['_t'] == 'row']
tls = [r for r in (load_rows(f'{V3}/results/syn-*.tl') + load_rows(f'{V3}/results/w9z-*.tl')) if r['_t'] == 'tl']
status = {}
for f in glob.glob(f'{V3}/results/*.status'):
    status[os.path.basename(f)[:-7]] = open(f).read().strip()

md.append('# v3 results (generated by analyze.py)\n')
md.append('All values come from result files under `~/lpa-v3`. n = number of '
          'measured repetitions. "n/a" = not measured (yet).\n')
md.append('## Run status\n')
md.append('| run | status |\n|---|---|')
for k in sorted(status):
    md.append(f'| {k} | {status[k]} |')
md.append('')
md.append('## Cells\n')
for c in CELLS:
    md.append(f'- **{c}**: {CELL_DESC[c]}')
md.append('')


def by(rows, w, label, extra=None):
    out = [r for r in rows if r.get('w') == w and r.get('label') == label]
    if extra:
        out = [r for r in out if all(r.get(k) == v for k, v in extra.items())]
    return out


def metric_table(rows, w, metrics, labels, extra=None, nd=1, title=None):
    if title:
        md.append(title)
    md.append('| cell | ' + ' | '.join(m for m, _ in metrics) + ' |')
    md.append('|---|' + '---|' * len(metrics))
    res = {}
    for lab in labels:
        rs = by(rows, w, lab, extra)
        if not rs:
            continue
        cols = []
        for m, _ in metrics:
            mm, sd, n = mean_sd([num(r.get(m)) for r in rs if num(r.get(m)) is not None and num(r.get(m)) != -1 or m.endswith('_ms') is False and num(r.get(m)) is not None])
            res[(lab, m)] = (mm, sd, n)
            cols.append(fmt(mm, sd, n, nd))
        md.append(f'| {lab} | ' + ' | '.join(cols) + ' |')
    md.append('')
    return res


# W9
md.append('## W9: UID budget redistribution (500 idle + 500 low-load + 2 busy pipes, same UID)\n')
md.append('Budget: `pipe-user-pages-soft` = slots of all test pipes at start + 64 '
          'slots headroom (same rule for every cell). Busy pipes stream 64 KiB '
          'writes on different vCPUs; integrity is checked on every byte.\n')
w9m = [('busy_mbps', ''), ('busy_mbps_2nd_half', ''), ('busy_slots_end', ''),
       ('busy_reach_max_ms', ''), ('idle_slots_end', ''), ('low_slots_end', ''),
       ('low_lat_p99_us', '')]
r9 = metric_table(syn, 'W9', w9m, CELLS + ['NEW-nobudget'])
base = r9.get(('U64', 'busy_mbps'), (None,))[0]
if base:
    md.append('Busy-pipe throughput vs U64 (whole 15 s run): ' + ', '.join(
        f'{c} {100*(r9[(c,"busy_mbps")][0]/base-1):+.1f}%' for c in CELLS if (c, 'busy_mbps') in r9) + '\n')
groups = [c for c in CELLS if (c, 'busy_mbps') in r9]
chart('g7_w9_busy_throughput.svg', svg_bar(C('g7_w9_busy_throughput.svg'),
      'W9: busy-pipe throughput under the same UID budget', groups,
      [('whole run', [r9[(c, 'busy_mbps')][0] for c in groups]),
       ('2nd half', [r9[(c, 'busy_mbps_2nd_half')][0] for c in groups])],
      'MB/s (2 busy pipes total)',
      errs=[[r9[(c, 'busy_mbps')][1] for c in groups], [r9[(c, 'busy_mbps_2nd_half')][1] for c in groups]],
      note='mean ± sd over repetitions'), 'Graph 7: W9 busy throughput, same budget')

# W9 timelines (rep 1)
def tl_series(w, label, key, rep='1', scale=1.0):
    pts = []
    for r in tls:
        if r.get('w') == w and r.get('label') == label and r.get('rep') == rep and 't_ms' in r and key in r:
            v = num(r[key])
            if v is not None and v >= 0:
                pts.append((num(r['t_ms']) / 1000, v * scale))
    return sorted(pts)

for key, fn, title, yl, cap in [
        ('busy_slots', 'g4_w9_busy_slots.svg', 'W9 rep 1: reserved slots of the 2 busy pipes', 'slots', 'Graph 4: busy-pipe capacity over time'),
        ('idle_slots', 'g3_w9_idle_slots.svg', 'W9 rep 1: reserved slots of the 500 idle pipes', 'slots', 'Graph 3a: idle-pipe capacity over time'),
        ('low_slots', 'g3_w9_low_slots.svg', 'W9 rep 1: reserved slots of the 500 low-load pipes', 'slots', 'Graph 3b: low-load capacity over time'),
        ('busy_mbps', 'g7_w9_busy_mbps_tl.svg', 'W9 rep 1: busy-pipe throughput per 100 ms', 'MB/s', 'Graph 7b: busy throughput over time')]:
    ser = [(c, tl_series('W9', c, key)) for c in CELLS]
    ser = [s for s in ser if s[1]]
    chart(fn, svg_line(C(fn), title, ser, 'seconds since start', yl), cap)

# graph 5: UID total (v3 kernel only reports uid_bufs; others: sum of our pipes)
ser = []
for c in CELLS:
    pts = []
    for r in tls:
        if r.get('w') == 'W9' and r.get('label') == c and r.get('rep') == '1' and 'idle_slots' in r:
            s = sum(num(r.get(k)) or 0 for k in ('idle_slots', 'low_slots', 'busy_slots'))
            pts.append((num(r['t_ms']) / 1000, s))
    if pts:
        ser.append((c, sorted(pts)))
chart('g5_w9_uid_total.svg', svg_line(C('g5_w9_uid_total.svg'),
      'W9 rep 1: total reserved slots of the test UID (sum of its pipes)', ser,
      'seconds since start', 'slots', note='F_GETPIPE_SZ over all 1002 pipes every 100 ms'),
      'Graph 5: UID total reservation over time')

# graph 6: NEW timeline of reclaim vs grow
for c in ('NEW', 'LEG16'):
    pts_rec = tl_series('W9', c, 'idle_reclaim_slots')
    pts_grow = tl_series('W9', c, 'grow')
    pts_den = tl_series('W9', c, 'denied_budget')
    if pts_rec or pts_grow:
        def rel(p):
            return [(a, b - p[0][1]) for a, b in p] if p else p
        chart(f'g6_w9_budget_{c}.svg', svg_line(C(f'g6_w9_budget_{c}.svg'),
              f'W9 rep 1 ({c}): slots returned by idle reclaim vs grow events', [
                  ('idle-reclaimed slots (cum.)', rel(pts_rec)),
                  ('grow count x100 (cum.)', [(a, b * 100) for a, b in rel(pts_grow)]),
                  ('budget denials x10 (cum.)', [(a, b * 10) for a, b in rel(pts_den)])],
              'seconds since start', 'count (scaled)', note='debugfs counters, relative to t=0'),
              f'Graph 6: budget return and grow timing ({c})')

# W9 with a fully booked budget
md.append('### W9-H0: same, budget fully booked (headroom 0)\n')
md.append('Every pipe of the UID starts at 16 slots and the soft limit equals their sum, so no pipe can grow until some other pipe of the same UID gives capacity back.\n')
labs0 = [c + '-H0' for c in CELLS]
r90 = metric_table(syn, 'W9', w9m + [('denied_budget', ''), ('grow_retry_ok', '')], labs0)
b0 = r90.get(('U64-H0', 'busy_mbps'), (None,))[0]
if b0:
    md.append('Busy-pipe throughput vs U64 (headroom 0): ' + ', '.join(
        f'{c} {100*(r90[(c+"-H0","busy_mbps")][0]/b0-1):+.1f}%' for c in CELLS if (c + '-H0', 'busy_mbps') in r90) + '\n')
g0 = [c for c in CELLS if (c + '-H0', 'busy_mbps') in r90]
chart('g7_w9h0_busy_throughput.svg', svg_bar(C('g7_w9h0_busy_throughput.svg'),
      'W9-H0: busy-pipe throughput, budget fully booked', g0,
      [('whole run', [r90[(c + '-H0', 'busy_mbps')][0] for c in g0]),
       ('2nd half', [r90[(c + '-H0', 'busy_mbps_2nd_half')][0] for c in g0])],
      'MB/s (2 busy pipes total)',
      errs=[[r90[(c + '-H0', 'busy_mbps')][1] for c in g0], [r90[(c + '-H0', 'busy_mbps_2nd_half')][1] for c in g0]],
      note='mean ± sd over repetitions'), 'Graph 7 (H0): busy throughput, fully booked budget')
for key, fn, title, yl in [
        ('busy_slots', 'g4_w9h0_busy_slots.svg', 'W9-H0 rep 1: reserved slots of the 2 busy pipes', 'slots'),
        ('idle_slots', 'g3_w9h0_idle_slots.svg', 'W9-H0 rep 1: reserved slots of the 500 idle pipes', 'slots'),
        ('low_slots', 'g3_w9h0_low_slots.svg', 'W9-H0 rep 1: reserved slots of the 500 low-load pipes', 'slots'),
        ('busy_mbps', 'g7_w9h0_busy_mbps_tl.svg', 'W9-H0 rep 1: busy throughput per 100 ms', 'MB/s')]:
    ser = [(c, tl_series('W9', c + '-H0', key)) for c in CELLS]
    chart(fn, svg_line(C(fn), title, [x for x in ser if x[1]], 'seconds since start', yl), title)
ser = []
for c in CELLS:
    pts = []
    for r in tls:
        if r.get('w') == 'W9' and r.get('label') == c + '-H0' and r.get('rep') == '1' and 'idle_slots' in r:
            pts.append((num(r['t_ms']) / 1000, sum(num(r.get(k)) or 0 for k in ('idle_slots', 'low_slots', 'busy_slots'))))
    if pts:
        ser.append((c, sorted(pts)))
chart('g5_w9h0_uid_total.svg', svg_line(C('g5_w9h0_uid_total.svg'), 'W9-H0 rep 1: total reserved slots of the test UID', ser, 'seconds since start', 'slots'), 'Graph 5 (H0): UID total')
for c in ('NEW', 'LEG16', 'LEG2'):
    lab = c + '-H0'
    pr, pg, pd = tl_series('W9', lab, 'idle_reclaim_slots'), tl_series('W9', lab, 'grow'), tl_series('W9', lab, 'denied_budget')
    if pg:
        rel = lambda p: [(a, b - p[0][1]) for a, b in p] if p else p
        chart(f'g6_w9h0_budget_{c}.svg', svg_line(C(f'g6_w9h0_budget_{c}.svg'),
              f'W9-H0 rep 1 ({c}): idle-reclaimed slots, grows and budget denials', [
                  ('idle-reclaimed slots (cum.)', rel(pr)),
                  ('grow count x100 (cum.)', [(a, b * 100) for a, b in rel(pg)]),
                  ('budget denials x10 (cum.)', [(a, b * 10) for a, b in rel(pd)])],
              'seconds since start', 'count (scaled)', note='debugfs counters relative to t=0'),
              f'Graph 6 (H0): budget return vs grow ({c})')

# W9b
md.append('### W9b: 450 idle + 450 low + 100 busy pipes (headroom 256 slots)\n')
labs = [c + '-W9b' for c in CELLS]
r9b = metric_table(syn, 'W9', w9m, labs)

# graph 8: trade-off
pts = []
for c in CELLS:
    rs = by(syn, 'W9', c)
    if rs:
        res = [sum(num(r.get(k)) or 0 for k in ('busy_slots_end', 'idle_slots_end', 'low_slots_end')) for r in rs]
        pts.append((c, statistics.mean(res), statistics.mean(num(r['busy_mbps']) for r in rs), 0, 0))
chart('g8_tradeoff.svg', svg_scatter(C('g8_tradeoff.svg'),
      'W9: reserved capacity at end vs busy throughput', pts,
      'total reserved slots of the UID at the end', 'busy MB/s'),
      'Graph 8: reserved capacity vs throughput')

# W7
md.append('## W7: shrink below 64 KiB under low load (256 B every 50 ms)\n')
metric_table(syn, 'W7', [('slots_end', ''), ('t_le32k_ms', ''), ('t_le16k_ms', ''), ('t_le8k_ms', ''),
                         ('lat_p50_us', ''), ('lat_p99_us', ''), ('msg_per_s', '')], CELLS)
ser = []
for c in CELLS:
    p = tl_series('W7', c, 'slots')
    if p:
        ser.append((c, p))
chart('g3_w7_slots.svg', svg_line(C('g3_w7_slots.svg'), 'W7 rep 1: pipe capacity under low load',
      ser, 'seconds', 'slots'), 'Graph 3c: W7 capacity over time')

# W8
md.append('## W8: idle pipe reclaim without further I/O\n')
md.append('| case | ' + ' | '.join(CELLS) + ' |\n|---|' + '---|' * len(CELLS))
for case in ('unused', 'stop64', 'stopgrown', 'lowfreq', 'blkreader', 'blkwriter', 'data'):
    cols = []
    for c in CELLS:
        rs = by(syn, 'W8', c, {'case': case})
        if not rs:
            cols.append('n/a')
            continue
        cols.append('; '.join(f"{r.get('slots0')}→{r.get('slots_end')} @{r.get('t_first_change_ms')}ms" +
                              (f" data_ok={r.get('data_ok')}" if case == 'data' else '') for r in rs))
    md.append(f'| {case} | ' + ' | '.join(cols) + ' |')
md.append('\n(slots at start → slots at end of 9 s, @ = first change seen by a 100 ms sampler, -1 = never)\n')

# W10
md.append('## W10: reactivation after shrink (3 s idle, then 3 s stream)\n')
r10 = metric_table(syn, 'W10', [('slots_before', ''), ('t_ge16_ms', ''), ('t_ge256_ms', ''),
                                ('mbps_first100ms', ''), ('mbps_first500ms', ''), ('mbps_first1s', ''),
                                ('mbps_all', ''), ('wlat_p99_us', ''), ('wlat_max_us', '')], CELLS)
ser = [(c, tl_series('W10', c, 'slots')) for c in CELLS]
chart('g_w10_slots.svg', svg_line(C('g_w10_slots.svg'), 'W10 rep 1: capacity after a sudden stream',
      [s for s in ser if s[1]], 'seconds since stream start', 'slots'), 'W10 reactivation: capacity')
ser = [(c, tl_series('W10', c, 'mbps')) for c in CELLS]
chart('g_w10_mbps.svg', svg_line(C('g_w10_mbps.svg'), 'W10 rep 1: throughput per 20 ms after a sudden stream',
      [s for s in ser if s[1]], 'seconds since stream start', 'MB/s'), 'W10 reactivation: throughput')

# W11
md.append('## W11: occupancy vs utilisation\n')
md.append('hl = high throughput, low occupancy (512 B writes, fast reader); hh = high/high; '
          'll = low/low (256 B every 20 ms); lh = low throughput, high occupancy (reader 4 KiB every 20 ms)\n')
md.append('| mode | ' + ' | '.join(CELLS) + ' |\n|---|' + '---|' * len(CELLS))
for m in ('hl', 'hh', 'll', 'lh'):
    cols = []
    for c in CELLS:
        rs = by(syn, 'W11', c, {'mode': m})
        if not rs:
            cols.append('n/a')
            continue
        mb = mean_sd([num(r['mbps']) for r in rs])
        sa = mean_sd([num(r['slots_avg']) for r in rs])
        cols.append(f'{mb[0]:.1f} MB/s, avg {sa[0]:.0f} slots, end {rs[-1]["slots_end"]}')
    md.append(f'| {m} | ' + ' | '.join(cols) + ' |')
md.append('')

# W12
md.append('## W12: concurrency and lifetime\n')
md.append('| mode | ' + ' | '.join(CELLS) + ' |\n|---|' + '---|' * len(CELLS))
for m in ('churn', 'uid', 'resize'):
    cols = []
    for c in CELLS:
        rs = by(syn, 'W12', c, {'mode': m})
        if not rs:
            cols.append('n/a')
            continue
        res = ','.join(r.get('result', '?') for r in rs)
        if m == 'churn':
            ops = mean_sd([num(r['pipe_ops_per_s']) for r in rs])
            cols.append(f'{ops[0]:.0f} pipes/s ({res})')
        else:
            cols.append(res)
    md.append(f'| {m} | ' + ' | '.join(cols) + ' |')
md.append('')

# small messages
md.append('## Small messages (graph 10)\n')
md.append('| cell | msg | stream MB/s | ping-pong/s | RTT p50 us | RTT p99 us |\n|---|---|---|---|---|---|')
sm = {}
for c in CELLS:
    for msg in ('64', '512'):
        rs = by(syn, 'SMALL', c, {'msg': msg})
        if not rs:
            continue
        a = mean_sd([num(r['stream_mbps']) for r in rs]); b = mean_sd([num(r['pingpong_per_s']) for r in rs])
        p50 = mean_sd([num(r['rtt_p50_us']) for r in rs]); p99 = mean_sd([num(r['rtt_p99_us']) for r in rs])
        sm[(c, msg)] = (a, b)
        md.append(f'| {c} | {msg} | {fmt(*a, 2)} | {fmt(*b, 0)} | {p50[0]:.2f} | {p99[0]:.2f} |')
md.append('')
g = [c for c in CELLS if (c, '64') in sm]
if g and ('U64', '64') in sm:
    chart('g10_small_messages.svg', svg_bar(C('g10_small_messages.svg'),
          'Small messages: relative to U64 (100 = same)', g,
          [(f'{m} B stream', [100 * sm[(c, m)][0][0] / sm[('U64', m)][0][0] if (c, m) in sm else None for c in g]) for m in ('64', '512')] +
          [(f'{m} B ping-pong', [100 * sm[(c, m)][1][0] / sm[('U64', m)][1][0] if (c, m) in sm else None for c in g]) for m in ('64', '512')],
          '% of U64'), 'Graph 10: small-message overhead')

# replicate boots
if rep:
    md.append('## Independent-boot replicate (W9, W10; 3 reps each)\n')
    metric_table(rep, 'W9', [('busy_mbps', ''), ('busy_slots_end', ''), ('busy_reach_max_ms', '')], CELLS,
                 title='W9 replicate boot:\n')
    metric_table(rep, 'W10', [('t_ge256_ms', ''), ('mbps_first1s', ''), ('mbps_all', '')], CELLS,
                 title='W10 replicate boot:\n')

# ---------------------------------------------------------------- mixed
mix = [r for r in load_rows(f'{V3}/results/mix-*.rows') + load_rows(f'{V3}/results/mixrep-*.rows') if r['_t'] == 'row']
if mix:
    md.append('## Group D: controlled mix of real programs under one UID budget\n')
    md.append('Real programs (GNU tar 1.35, lz4 1.10, busybox) but the idle/low-load population is '
              'constructed: 300 `sleep | cat` idle pipelines and 100 `tail -f | grep` log followers fed every '
              '100 ms. This is a controlled mixed workload, not a recorded production trace. Budget = '
              '16 x (pipelines) + headroom (0 unless the boot meta says otherwise). H1 = tar|lz4 of the Linux 5.4 tree, H2 = lz4 -dc|tar -x, run together.\n')
    md.append('| boot | cell | H1 ms | H2 ms | grows/rep | budget denials/rep | total slots end | integrity |\n|---|---|---|---|---|---|---|---|')
    mres = {}
    for src in sorted({r['_src'] for r in mix}):
        rs = [r for r in mix if r['_src'] == src and r.get('w') == 'MIX' and r.get('phase') == 'M']
        if not rs:
            continue
        cell = rs[0]['label']
        h1 = mean_sd([num(r['h1_ms']) for r in rs]); h2 = mean_sd([num(r['h2_ms']) for r in rs])
        gr = mean_sd([num(r['grow']) for r in rs]); dn = mean_sd([num(r['denied_budget']) for r in rs])
        ts = mean_sd([num(r['total_slots_end']) for r in rs])
        ver = [r for r in mix if r['_src'] == src and r.get('w') == 'MIXVERIFY']
        mres.setdefault(cell, []).append((h1, h2))
        md.append(f'| {src} | {cell} | {fmt(*h1, 0)} | {fmt(*h2, 0)} | {fmt(gr[0], None, None, 1)} | {fmt(dn[0], None, None, 1)} | {fmt(ts[0], None, None, 0)} | {ver[0]["integrity"] if ver else "n/a"} |')
    md.append('')
    if 'U64' in mres:
        b1 = mres['U64'][0][0][0]; b2 = mres['U64'][0][1][0]
        g = [c for c in CELLS if c in mres]
        chart('g9_mix_vs_u64.svg', svg_bar(C('g9_mix_vs_u64.svg'),
              'Group D mix: time change vs U64 (negative = faster)', g,
              [('H1 tar|lz4', [100 * (mres[c][0][0][0] / b1 - 1) for c in g]),
               ('H2 lz4 -dc|tar -x', [100 * (mres[c][0][1][0] / b2 - 1) for c in g])],
              '% time vs U64 (first boot of each cell)'), 'Graph 9b: mixed real-program load')
        md.append('Time change vs U64 (first boot): ' + ', '.join(
            f'{c}: H1 {100*(mres[c][0][0][0]/b1-1):+.1f}%, H2 {100*(mres[c][0][1][0]/b2-1):+.1f}%' for c in g) + '\n')

# ---------------------------------------------------------------- real (V2 runner)
def load_csv(path):
    rows = []
    with open(path) as f:
        lines = [l for l in f if not l.startswith('#')]
    for r in csv.DictReader(lines):
        rows.append(r)
    return rows

# 12/07 V2 initramfs (real/, tags v3n, v3l) did not know the *-m2 configs: the guest
# init ran them with adaptive off. Only U64 (v3o) and A64 (v3n) from real/ are valid.
# Adaptive real runs come from real2/ (overlay init that knows *-m2).
def real_key(path, cfg):
    tag = path.rsplit('-', 1)[1][:-4]
    if '/real/results/' in path:
        if tag == 'v3o' and cfg in ('U64', 'U1M'):
            return cfg
        if tag == 'v3n' and cfg in ('A64', 'A1M'):
            return cfg
        return None
    if cfg in ('U64', 'U1M', 'A64', 'A1M'):
        return cfg
    if tag.startswith('v3n'):
        return 'New ' + cfg
    if tag.startswith('v3l'):
        return 'Leg ' + cfg
    return None

real_files = sorted(glob.glob(f'{V3}/real/results/v2-*-v3*.csv') + glob.glob(f'{V3}/real2/results/v2-*-v3*.csv'))
if real_files:
    md.append('## Real workloads (V2 runner, tonight; 2 warm-up + 10 measured)\n')
    md.append('The first adaptive real runs of the night (12/08 07:07-08:56, `real/`, tags v3n/v3l) are **not used**: the 12/07 V2 initramfs did not know the `*-m2` config names, so G3-S1-m2/G4-S1-m2 ran with adaptive off (decide=0, grow=0 in every row). They were re-run from `real2/` with a guest init that knows them. U64 and A64 from the first runs are valid.\n')
    data, slots = {}, {}
    for f in real_files:
        for r in load_csv(f):
            k = real_key(f, r['config'])
            if not k:
                continue
            data.setdefault((r['variant'], k), []).append(num(r['elapsed_ms']))
            slots.setdefault((r['variant'], k), []).append(num(r['reserved_avg_slots']))
    cells = sorted({k[0] for k in data})
    cfgs = ['U64', 'U1M', 'A64', 'A1M', 'Leg G3-S1', 'Leg G3-S1-m2', 'New G3-S1-m2', 'New G4-S1-m2']
    cmp_cfgs = cfgs[1:2] + cfgs[3:]
    md.append('| cell | ' + ' | '.join(f'{c} ms' for c in cfgs) + ' | ' + ' | '.join(f'{c} vs U64' for c in cmp_cfgs) + ' |\n|---|' + '---|' * (len(cfgs) + len(cmp_cfgs)))
    pct = {}
    for cell in cells:
        cols, med = [], {}
        for c in cfgs:
            xs = [x for x in data.get((cell, c), []) if x]
            if xs:
                med[c] = statistics.median(xs)
                sl = [x for x in slots.get((cell, c), []) if x is not None]
                extra = f', {statistics.mean(sl):.0f} slot' if sl and c not in ('U64',) else ''
                cols.append(f'{med[c]:.0f} (n={len(xs)}{extra})')
            else:
                cols.append('n/a')
        p = []
        for c in cmp_cfgs:
            if 'U64' in med and c in med:
                v = 100 * (med['U64'] / med[c] - 1)
                pct[(cell, c)] = v
                p.append(f'{v:+.1f}%')
            else:
                p.append('n/a')
        md.append(f'| {cell} | ' + ' | '.join(cols) + ' | ' + ' | '.join(p) + ' |')
    md.append('\n(median elapsed ms; slot = mean reserved slots; % = throughput change vs U64 = U64 time / config time - 1; positive = faster)\n')
    g = [c for c in cells if any((c, x) in pct for x in cmp_cfgs)]
    if g:
        chart('g9_real_vs_u64.svg', svg_bar(C('g9_real_vs_u64.svg'),
              'Real workloads: throughput change vs U64', g,
              [(c, [pct.get((x, c)) for x in g]) for c in cmp_cfgs if any((x, c) in pct for x in g)],
              '% vs U64 (median)'), 'Graph 9: real workload improvement')
    else:
        md.append('(adaptive re-runs not finished yet)\n')

# ---------------------------------------------------------------- W1-W6 regression
bench_new = sorted(glob.glob('/home/leeyungyo/lpa-new/tools/adapt/bench/results/policy-*-v3.csv'))
bench_leg = sorted(glob.glob(f'{HOME}/linux-pipe-adaptive/tools/adapt/bench/results/policy-3-1-*-v3leg.csv'))
base_r2 = f'{HOME}/linux-pipe-adaptive/tools/adapt/bench/results/baseline-ff40c98bd-r2.csv'
base_new = sorted(glob.glob('/home/leeyungyo/lpa-new/tools/adapt/bench/results/baseline-*-v3.csv'))
if bench_new or bench_leg:
    md.append('## W1-W6 regression (pipebench, reps 5 + warm-up 1)\n')
    def agg(path, cfg_filter=None):
        out = {}
        for r in load_csv(path):
            if cfg_filter and not cfg_filter(r['config']):
                continue
            k = (r['config'] if cfg_filter is None else 'x', r['workload'], r['variant'], r['pin'])
            out.setdefault(k[1:], []).append(num(r['throughput_MBps']))
        return {k: statistics.mean([x for x in v if x is not None]) for k, v in out.items() if v}
    cols = {}
    if os.path.exists(base_r2):
        cols['fixed64k (r2, 12/06)'] = agg(base_r2, lambda c: c == 'fixed64k')
        cols['fixed1m (r2, 12/06)'] = agg(base_r2, lambda c: c == 'fixed1m')
    for p in base_new:
        cols['fixed64k (v3 kernel)'] = agg(p, lambda c: c == 'fixed64k')
        cols['fixed1m (v3 kernel)'] = agg(p, lambda c: c == 'fixed1m')
    for p in bench_leg:
        cols['Legacy G3-S1 (min16, tonight)'] = agg(p, lambda c: True)
    for p in bench_new:
        nm = os.path.basename(p)
        g = 'G4' if 'policy-4' in nm else 'G3'
        cols[f'New {g}-S1 (min2+idle, tonight)'] = agg(p, lambda c: True)
    keys = sorted(set().union(*[set(v) for v in cols.values()]))
    names = list(cols)
    md.append('| workload | variant | pin | ' + ' | '.join(names) + ' |\n|---|---|---|' + '---|' * len(names))
    for k in keys:
        b = cols.get('fixed64k (r2, 12/06)', {}).get(k)
        vals = []
        for n in names:
            v = cols[n].get(k)
            if v is None:
                vals.append('n/a')
            elif b and 'fixed64k' not in n:
                vals.append(f'{v:.1f} ({100*(v/b-1):+.0f}%)')
            else:
                vals.append(f'{v:.1f}')
        md.append(f'| {k[0]} | {k[1]} | {k[2]} | ' + ' | '.join(vals) + ' |')
    md.append('\n(MB/s mean; % vs fixed 64 KiB from the 12/06 round-2 baseline on the same host and settings)\n')
    sel = [k for k in keys if k[2] == 'diff' and k[0] in ('W1', 'W3', 'W5', 'W6')]
    b = cols.get('fixed64k (r2, 12/06)', {})
    sers = []
    for n in names:
        if 'fixed64k' in n:
            continue
        sers.append((n, [100 * (cols[n][k] / b[k] - 1) if k in cols[n] and b.get(k) else None for k in sel]))
    chart('g1_g2_w1w6.svg', svg_bar(C('g1_g2_w1w6.svg'),
          'W1-W6 (diff cores): throughput vs fixed 64 KiB', [f'{k[0]} {k[1]}' for k in sel], sers,
          '% vs fixed 64 KiB'), 'Graphs 1-2: W1-W6 vs 64 KiB, Legacy vs New')

open(f'{OUT}/summary.md', 'w').write('\n'.join(md) + '\n')
print(f'wrote {OUT}/summary.md and {len(charts)} charts')
