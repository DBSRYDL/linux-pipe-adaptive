#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Benchmark results: guest log -> CSV, CSV -> summary table (#14).

    analyze.py extract LOG --out CSV [--rows N] [--meta KEY=VALUE ...]
    analyze.py summary CSV [CSV ...] [--ref fixed1m] [--x PERCENT]

extract refuses a log that is incomplete: a missing BENCH_DONE, a failed run,
a row with the wrong number of fields, fewer rows than the plan promised, or a
kernel warning. summary reports the median and IQR over the repetitions of
each (config, workload, variant, pin) and compares every config with --ref
measured in the same files.
"""
import argparse
import csv
import re
import statistics
import sys
from pathlib import Path

ROW = 'BENCH_ROW,'
KEY = ('config', 'workload', 'variant', 'pin')
TEXT = KEY + ('reserved_src',)
BAD = (r'BUG:|WARNING:|KASAN:|INFO: possible|Kernel panic|Oops:|'
       r'general protection fault|sleeping function called from invalid '
       r'context|invalid opcode|possible circular locking')


def extract(text, expect_rows=None):
    """Return (header, rows, meta) or raise ValueError."""
    if re.search(BAD, text):
        raise ValueError('kernel warning in the guest log')
    errors = re.findall(r'^BENCH_ERR (.*)$', text, re.M)
    if errors:
        raise ValueError(f'guest reported: {errors[0].strip()}')
    done = re.findall(r'^BENCH_DONE runs=(\d+) failed=(\d+)\s*$', text, re.M)
    if len(done) != 1:
        raise ValueError('BENCH_DONE missing: the guest did not finish')
    if int(done[0][1]):
        raise ValueError(f'{done[0][1]} plan steps failed')
    lines = [l[len(ROW):].strip() for l in text.splitlines()
             if l.startswith(ROW)]
    if len(lines) < 2:
        raise ValueError('no result rows')
    header, rows = lines[0].split(','), []
    if header[:len(KEY)] != list(KEY):
        raise ValueError('first row is not the header')
    for line in lines[1:]:
        row = line.split(',')
        if len(row) != len(header):
            raise ValueError(f'damaged row: {line[:60]}')
        for name, value in zip(header, row):
            if name not in TEXT:
                float(value)    # ValueError on console noise inside a row
        rows.append(row)
    if expect_rows is not None and len(rows) != expect_rows:
        raise ValueError(f'{len(rows)} rows, the plan has {expect_rows}')
    meta = dict(m.split('=', 1) for m in
                re.findall(r'^BENCH_META (\S+=.*?)\s*$', text, re.M))
    return header, rows, meta


def write_csv(path, header, rows, meta):
    with open(path, 'w', newline='') as f:
        for key in sorted(meta):
            f.write(f'# {key}={meta[key]}\n')
        out = csv.writer(f, lineterminator='\n')
        out.writerow(header)
        out.writerows(rows)


def load(paths):
    rows = []
    for path in paths:
        with open(path, newline='') as f:
            rows += list(csv.DictReader(l for l in f if not l.startswith('#')))
    return rows


def iqr(values):
    if len(values) < 4:
        return max(values) - min(values)
    q = statistics.quantiles(values, n=4, method='inclusive')
    return q[2] - q[0]


def summarize(rows, ref='fixed1m'):
    """One dict per (config, workload, variant, pin), in first-seen order."""
    groups = {}
    for row in rows:
        groups.setdefault(tuple(row[k] for k in KEY), []).append(row)
    out = []
    for key, reps in groups.items():
        num = lambda name: [float(r[name]) for r in reps]
        med = lambda name: statistics.median(num(name))
        item = dict(zip(KEY, key), reps=len(reps))
        item['mbps'] = med('throughput_MBps')
        item['mbps_iqr'] = iqr(num('throughput_MBps'))
        for short, name in (('p50', 'rtt_p50_us'), ('p99', 'rtt_p99_us'),
                            ('res_avg', 'reserved_avg_slots'),
                            ('res_peak', 'reserved_peak_slots'),
                            ('res_end', 'reserved_end_slots'),
                            ('grow', 'grow'), ('shrink', 'shrink'),
                            ('ebusy', 'ebusy'), ('denied', 'denied')):
            item[short] = med(name)
        out.append(item)
    base = {tuple(i[k] for k in KEY[1:]): i for i in out if i['config'] == ref}
    for item in out:
        b = base.get(tuple(item[k] for k in KEY[1:]))
        item['mbps_pct'] = (100 * item['mbps'] / b['mbps']
                            if b and b['mbps'] else None)
        item['p99_pct'] = (100 * item['p99'] / b['p99']
                           if b and b['p99'] else None)
        item['res_pct'] = (100 * item['res_avg'] / b['res_avg']
                           if b and b['res_avg'] else None)
    return out


def table(items, ref, x=None):
    pct = lambda v: '-' if v is None else f'{v:.0f}%'
    lines = [f'| config | workload | variant | pin | n | MiB/s (IQR) | vs {ref}'
             f' | p50 us | p99 us | p99 vs {ref} | reserved avg | vs {ref}'
             ' | peak | end | grow | shrink | ebusy | denied |',
             '|' + '---|' * 18]
    for i in items:
        mark = ''
        if x is not None and i['mbps_pct'] is not None and i['config'] != ref:
            mark = ' ok' if i['mbps_pct'] >= x else ' low'
        lines.append(
            f"| {i['config']} | {i['workload']} | {i['variant']} | {i['pin']}"
            f" | {i['reps']} | {i['mbps']:.1f} ({i['mbps_iqr']:.1f})"
            f" | {pct(i['mbps_pct'])}{mark} | {i['p50']:.1f} | {i['p99']:.1f}"
            f" | {pct(i['p99_pct'])} | {i['res_avg']:.0f}"
            f" | {pct(i['res_pct'])} | {i['res_peak']:.0f}"
            f" | {i['res_end']:.0f} | {i['grow']:.0f} | {i['shrink']:.0f}"
            f" | {i['ebusy']:.0f} | {i['denied']:.0f} |")
    return '\n'.join(lines)


def main(argv):
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sub = p.add_subparsers(dest='cmd', required=True)
    e = sub.add_parser('extract')
    e.add_argument('log')
    e.add_argument('--out', required=True)
    e.add_argument('--rows', type=int)
    e.add_argument('--meta', action='append', default=[])
    s = sub.add_parser('summary')
    s.add_argument('csv', nargs='+')
    s.add_argument('--ref', default='fixed1m')
    s.add_argument('--x', type=float,
                   help='mark configs at or above this %% of --ref throughput')
    args = p.parse_args(argv)
    if args.cmd == 'extract':
        text = Path(args.log).read_text(errors='replace')
        try:
            header, rows, meta = extract(text, args.rows)
        except ValueError as error:
            raise SystemExit(f'BENCH_RESULT: FAIL ({error})')
        meta.update(m.split('=', 1) for m in args.meta)
        write_csv(args.out, header, rows, meta)
        print(f'BENCH_RESULT: OK ({len(rows)} rows -> {args.out})')
    else:
        print(table(summarize(load(args.csv), args.ref), args.ref, args.x))


if __name__ == '__main__':
    main(sys.argv[1:])
