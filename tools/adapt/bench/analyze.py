#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Benchmark results: guest log -> CSV, CSV -> summary table (#14).

    analyze.py extract LOG --out CSV [--rows N] [--meta KEY=VALUE ...]
    analyze.py summary CSV [CSV ...] [--ref fixed1m] [--x PERCENT]

extract refuses a log that is incomplete: a missing BENCH_DONE, a failed run,
a row with the wrong number of fields, fewer rows than the plan promised, or a
kernel warning. summary reports the median and IQR over the repetitions of
each (kernel, config, workload, variant, pin) and compares every config with
--ref measured on the same kernel with the same workload definitions. The
kernel is the CSV's kernel_source_commit line, so a vanilla baseline and a
main baseline given together stay apart and a policy file is matched to its
own kernel's baseline. The workloads line (plan.py WORKLOADS, 1 if absent)
keeps results from before and after a workload change apart in the same way,
and so does a tag line (run_bench.sh --tag, a repeat in another boot).

Rows of a timed workload (W3-E) also get a second table, one line per idle
phase: the size of the pipe when the phase began and ended and how long it
took to shrink back. The phases are not pooled: an S2 pipe that grew again
backs off, so the third idle phase is not a repeat of the first (#22).
"""
import argparse
import csv
import re
import statistics
import sys
from pathlib import Path

ROW = 'BENCH_ROW,'
KEY = ('config', 'workload', 'variant', 'pin')
# one value per phase, joined by ';'; '-' = none (never back, not counted)
PHASED = ('busy_MBps', 'idle_start_slots', 'idle_back_ms', 'idle_end_slots',
          'idle_slot_s', 'idle_full_waits')
TEXT = KEY + ('reserved_src', 'timeline', 'idle_changes') + PHASED
_VALUE = r'(-|\d+(\.\d+)?)'
_CHANGES = r'(-|\d+:\d+(\|\d+:\d+)*(\|\.\.\.)?)'
FORMS = dict.fromkeys(PHASED, rf'({_VALUE}(;{_VALUE})*)?')
# "ms:slots" for a size change, "ms:B|I|E" for a busy / idle phase / the end
FORMS['timeline'] = r'(\d+:(\d+|[BIE])(;|$))*(\.\.\.)?'
# per idle phase the changes as "ms since the phase began:slots|..."
FORMS['idle_changes'] = rf'({_CHANGES}(;{_CHANGES})*)?'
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
            elif name in FORMS and not re.fullmatch(FORMS[name], value):
                raise ValueError(f'damaged {name}: {value[:60]}')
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


def kernel_of(meta):
    """What a row may be compared with: kernel and workload definitions."""
    kernel = (meta.get('kernel_source_commit') or meta.get('kernel_commit')
              or 'unknown')
    # a TCG file is not a measurement and must never serve as a reference
    if meta.get('accel', 'kvm') != 'kvm':
        kernel += '-tcg'
    kernel += f" w{meta.get('workloads', '1')}"
    # a repeat in another boot is compared with the baseline of that boot
    return kernel + (f" {meta['tag']}" if meta.get('tag') else '')


def load(paths):
    rows = []
    for path in paths:
        with open(path, newline='') as f:
            lines = f.read().splitlines()
        meta = dict(l[2:].split('=', 1) for l in lines
                    if l.startswith('# ') and '=' in l)
        kernel = kernel_of(meta)
        for row in csv.DictReader(l for l in lines if not l.startswith('#')):
            rows.append(dict(row, kernel=kernel))
    return rows


def iqr(values):
    if len(values) < 4:
        return max(values) - min(values)
    q = statistics.quantiles(values, n=4, method='inclusive')
    return q[2] - q[0]


def phased(value):
    """'4010;8020;-' -> [4010.0, 8020.0, None]."""
    return [None if v == '-' else float(v) for v in value.split(';') if v]


def phase_items(timed):
    """One dict per idle phase, over the repetitions of a timed workload."""
    cols = {name: [phased(r[name]) for r in timed] for name in PHASED}
    out = []
    for j in range(min(len(v) for v in cols['idle_back_ms'])):
        at = lambda name: [v[j] for v in cols[name]]
        med = lambda name: statistics.median(at(name))
        back = [v for v in at('idle_back_ms') if v is not None]
        waits = [v for v in at('idle_full_waits') if v is not None]
        out.append({
            'busy': med('busy_MBps'), 'start': med('idle_start_slots'),
            'end': med('idle_end_slots'), 'slot_s': med('idle_slot_s'),
            # of the repetitions that did get back; the others are 'miss'
            'back': statistics.median(back) if back else None,
            'back_min': min(back, default=None),
            'back_max': max(back, default=None),
            'miss': len(timed) - len(back), 'n': len(timed),
            'waits': max(waits, default=None)})
    return out


def summarize(rows, ref='fixed1m'):
    """One dict per (kernel, config, workload, variant, pin), first-seen order.

    Rows of different kernels are never pooled, and a config is compared only
    with the reference measured on its own kernel.
    """
    gkey = ('kernel',) + KEY
    groups = {}
    for row in rows:
        row.setdefault('kernel', 'unknown')
        groups.setdefault(tuple(row[k] for k in gkey), []).append(row)
    out = []
    for key, reps in groups.items():
        num = lambda name: [float(r[name]) for r in reps]
        med = lambda name: statistics.median(num(name))
        item = dict(zip(gkey, key), reps=len(reps))
        item['mbps'] = med('throughput_MBps')
        item['mbps_iqr'] = iqr(num('throughput_MBps'))
        item['mbps_min'] = min(num('throughput_MBps'))
        item['mbps_max'] = max(num('throughput_MBps'))
        for short, name in (('p50', 'rtt_p50_us'), ('p99', 'rtt_p99_us'),
                            ('res_avg', 'reserved_avg_slots'),
                            ('res_peak', 'reserved_peak_slots'),
                            ('res_end', 'reserved_end_slots'),
                            ('grow', 'grow'), ('shrink', 'shrink'),
                            ('ebusy', 'ebusy'), ('denied', 'denied'),
                            ('decide', 'decide')):
            item[short] = med(name)
        # timed workloads; files from before these columns have none
        timed = [r for r in reps if r.get('timeline')]
        item['timed'] = bool(timed)
        if timed:
            tnum = lambda name: [float(r[name]) for r in timed]
            item['phases'] = phase_items(timed)
            # the whole run, defined as in pipesim E
            item['idle_avg_slots'] = statistics.median(tnum('idle_avg_slots'))
            item['idle_back_mean_ms'] = statistics.median(
                tnum('idle_back_mean_ms'))
            item['idle_miss'] = int(sum(tnum('idle_back_miss')))
            item['idle_phases'] = len(timed) * len(item['phases'])
            item['idle_slot_s'] = statistics.median(
                [sum(phased(r['idle_slot_s'])) for r in timed])
        out.append(item)
    same = lambda i: (i['kernel'],) + tuple(i[k] for k in KEY[1:])
    base = {same(i): i for i in out if i['config'] == ref}
    for item in out:
        b = base.get(same(item))
        item['mbps_pct'] = (100 * item['mbps'] / b['mbps']
                            if b and b['mbps'] else None)
        item['p99_pct'] = (100 * item['p99'] / b['p99']
                           if b and b['p99'] else None)
        item['res_pct'] = (100 * item['res_avg'] / b['res_avg']
                           if b and b['res_avg'] else None)
        for j, phase in enumerate(item.get('phases', [])):
            same_phase = b['phases'][j:j + 1] if b and b['timed'] else []
            phase['busy_pct'] = (100 * phase['busy'] / same_phase[0]['busy']
                                 if same_phase and same_phase[0]['busy']
                                 else None)
    return out


def table(items, ref, x=None):
    pct = lambda v: '-' if v is None else f'{v:.0f}%'
    lines = [f'| kernel | config | workload | variant | pin | n | MiB/s (IQR)'
             f' | min-max | vs {ref} | p50 us | p99 us | p99 vs {ref}'
             f' | reserved avg | vs {ref} | peak | end | grow | shrink'
             f' | ebusy | denied | decide |',
             '|' + '---|' * 21]
    for i in items:
        mark = ''
        if x is not None and i['mbps_pct'] is not None and i['config'] != ref:
            mark = ' ok' if i['mbps_pct'] >= x else ' low'
        lines.append(
            f"| {i['kernel']} | {i['config']} | {i['workload']}"
            f" | {i['variant']} | {i['pin']}"
            f" | {i['reps']} | {i['mbps']:.1f} ({i['mbps_iqr']:.1f})"
            f" | {i['mbps_min']:.1f}-{i['mbps_max']:.1f}"
            f" | {pct(i['mbps_pct'])}{mark} | {i['p50']:.1f} | {i['p99']:.1f}"
            f" | {pct(i['p99_pct'])} | {i['res_avg']:.0f}"
            f" | {pct(i['res_pct'])} | {i['res_peak']:.0f}"
            f" | {i['res_end']:.0f} | {i['grow']:.0f} | {i['shrink']:.0f}"
            f" | {i['ebusy']:.0f} | {i['denied']:.0f} | {i['decide']:.0f} |")
    return '\n'.join(lines)


def idle_table(items, ref):
    """Timed workloads: every idle phase by itself, then the whole run."""
    items = [i for i in items if i['timed']]
    if not items:
        return ''
    pct = lambda v: '-' if v is None else f'{v:.0f}%'
    num = lambda v: '-' if v is None else f'{v:.0f}'
    lines = ['', '| kernel | config | workload | variant | pin | idle phase'
             f' | n | busy MiB/s before it | vs {ref} | start slots'
             ' | back to 16 slots, ms (min-max) | never back | end slots'
             ' | slot-s | full waits (max) |', '|' + '---|' * 15]
    for i in items:
        head = (f"| {i['kernel']} | {i['config']} | {i['workload']}"
                f" | {i['variant']} | {i['pin']}")
        for j, p in enumerate(i['phases'], 1):
            spread = ('' if p['back'] is None else
                      f" ({num(p['back_min'])}-{num(p['back_max'])})")
            lines.append(
                f"{head} | {j} | {p['n']} | {p['busy']:.1f}"
                f" | {pct(p['busy_pct'])} | {num(p['start'])}"
                f" | {num(p['back'])}{spread} | {p['miss']}/{p['n']}"
                f" | {num(p['end'])} | {p['slot_s']:.0f}"
                f" | {num(p['waits'])} |")
        # as pipesim E reports it: a phase never back counts 15 s
        lines.append(
            f"{head} | all | {i['reps']} | {i['mbps']:.1f}"
            f" | {pct(i['mbps_pct'])} | avg {i['idle_avg_slots']:.1f}"
            f" | mean {i['idle_back_mean_ms']:.0f}"
            f" | {i['idle_miss']}/{i['idle_phases']} | -"
            f" | {i['idle_slot_s']:.0f} | - |")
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
        items = summarize(load(args.csv), args.ref)
        print(table(items, args.ref, args.x) + idle_table(items, args.ref))
        lone = sorted({i['kernel'] for i in items} -
                      {i['kernel'] for i in items if i['config'] == args.ref})
        if lone:
            print(f"note: no {args.ref} rows for kernel {', '.join(lone)}; "
                  'its comparisons are blank', file=sys.stderr)


if __name__ == '__main__':
    main(sys.argv[1:])
