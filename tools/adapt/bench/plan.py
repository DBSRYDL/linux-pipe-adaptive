#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Write the guest plan for one benchmark boot (#14).

A plan is a list of lines that tools/adapt/bench/init executes in order:

    sysctl NAME VALUE...     write /proc/sys/fs/NAME
    gen text|tree PATH SIZE  pipebench gen (inputs for W6)
    run ARGS...              pipebench ARGS, one CSV row per measured rep

Presets:
    baseline  fixed 64 KiB and fixed 1 MiB, W1-W6
    pair      one adaptive pair (--grow G --shrink S), W1-W6. --min-slots
              and --max-slots change the range the policy may move in
    smoke     a few tiny runs of everything; functional check only
"""
import argparse

PREFIX = 'BENCH_ROW,'
# Bump when a workload's definition changes, so that results measured with
# different definitions are never compared (analyze.py keeps them apart).
#   1  first run (2026-11-30): 1 MiB reads, W5 one pipe after the other
#   2  64 KiB reads (W1-W3, W5), W5 bursts in groups of 250 pipes
#   3  W5 bursts of 512 KiB per pipe (was 256 KiB); W1 also with 1 MiB reads
#      and as one long run (new variants: nothing measured before changes)
#      W3-E, the timed shrink workload, is new as well
WORKLOADS = 3
# Read size of W1-W3 and W5, passed on every run line: the definition must
# not follow a changed pipebench default. See the README for why not 1 MiB.
RBUF = '--rbuf 64k'
# 11/24 decision; other values get their own config and file names
MIN_SLOTS, MAX_SLOTS = 16, 256
TAR = '/bin/busybox tar cf - -C /tmp tree -- /bin/busybox gzip -c'
SORT = '/bin/busybox cat /tmp/big.txt -- /bin/busybox sort'


def size(n):
    """Bytes as the shortest k/m/g string pipebench accepts."""
    n = max(int(n), 4096)
    for shift, unit in ((30, 'g'), (20, 'm'), (10, 'k')):
        if n % (1 << shift) == 0:
            return f'{n >> shift}{unit}'
    return str(n)


def workloads(scale):
    """(label, variant, pipebench mode and arguments, overrides) in order.

    The overrides are per-workload limits on the plan's --reps and --warmup.
    """
    b = lambda n: size(n * scale)
    count = max(int(200000 * scale), 2000)
    pipes = max(int(1000 * scale), 20)
    active_ms = max(int(3000 * scale), 200)
    # A quarter of the pipes burst together, 64 KiB to each in turn. The
    # reader's 20 us per 4 KiB is part of the definition: it holds the reader
    # near 200 MiB/s, so the pipes stay full and a group's burst (250 pipes
    # x 512 KiB) takes over half a second, several 100 ms windows, instead
    # of a pipe's burst ending within a millisecond. With 256 KiB (version
    # 2) every pipe grew exactly once.
    many = (f'many --pipes {pipes} --group {max(pipes // 4, 1)} '
            f'--burst-bytes 512k --active 4 --active-ms {active_ms} '
            f'--rwork-us 20 {RBUF}')
    stream = [(v, f'flow --bytes {b(1 << 30)} --block {v}')
              for v in ('4k', '64k', '1m')]
    busy_ms = max(int(10000 * scale), 300)
    idle_ms = max(int(15000 * scale), 450)
    loads = [
        *[('W1', v, f'{cmd} {RBUF}') for v, cmd in stream],
        # the read size of the first run (version 1), to see what it changes
        *[('W1', f'{v}-r1m', f'{cmd} --rbuf 1m') for v, cmd in stream],
        # #22: the judged W1. 1 GiB is over in 0.3 s on fixed 1 MiB (two
        # CPUs), three decision windows; 40 GiB takes about 12 s there.
        ('W1', '64k-long', f'flow --bytes {b(40 << 30)} --block 64k {RBUF}'),
        # reader does 50 us of work per 4 KiB: about 80 MiB/s
        ('W2', 'r50us', f'flow --bytes {b(256 << 20)} --block 64k '
                        f'--rwork-us 50 {RBUF}'),
        # writer: 1 MiB at once, then 50 ms off; reader about 40 MiB/s
        ('W3', 'burst', f'flow --bytes {b(64 << 20)} --block 64k '
                        f'--burst-bytes 1m --wpause-ms 50 --rwork-us 100 '
                        f'{RBUF}'),
        # pipesim A and D (tools/adapt/policy/README.md): producer about
        # 37 MiB/s, consumer pauses 15 ms after 30 ms / after 3 s
        ('W3', 'A', f'flow --bytes {b(128 << 20)} --block 4k --wwork-us 100 '
                    f'--rrun-ms 30 --rpause-ms 15 {RBUF}'),
        ('W3', 'D', f'flow --bytes {b(1 << 30)} --block 4k --wwork-us 100 '
                    f'--rrun-ms 3000 --rpause-ms 15 {RBUF}'),
        # pipesim E (#23 B-2): W3-A for 10 s, then 15 s with the producer at
        # about 2 MiB/s (1950 us per 4 KiB), three times. It ends by time.
        # One repetition is 75 s and holds three idle phases, so three
        # repetitions and no warm-up: 7.5 minutes per config.
        ('W3', 'E', f'flow --block 4k --wwork-us 100 --rrun-ms 30 '
                    f'--rpause-ms 15 --phases 3 --busy-ms {busy_ms} '
                    f'--idle-ms {idle_ms} --idle-wwork-us 1950 {RBUF}',
         {'reps': 3, 'warmup': 0}),
        ('W4', '1b', f'pingpong --msg 1 --count {count}'),
        ('W4', '512b', f'pingpong --msg 512 --count {count}'),
        # soft limit lifted for this run, see emit()
        ('W5', f'p{pipes}', many),
        ('W5', f'p{pipes}-softdef', many),
        ('W6', 'tar-gzip', f'exec --bytes {b(128 << 20)} -- {TAR}'),
        ('W6', 'cat-sort', f'exec --bytes {b(64 << 20)} -- {SORT}'),
    ]
    return [(*load, {})[:4] for load in loads]


def slot_range(args):
    """(min, max) slots of the adaptive config, None when there is none."""
    if args.grow is None:
        return None
    return args.min_slots, args.max_slots


def settings(args):
    """What the adaptive config of this plan runs with, defaults included.

    The CSV gets one '#' line per item: a file must say how it was measured
    also when no option was given (handoff 5 section 9-2, #23 B-4).
    """
    if args.grow is None:
        return {}
    return {'grow': args.grow, 'shrink': args.shrink,
            'min_slots': args.min_slots, 'max_slots': args.max_slots,
            'window_ms': args.window_ms, 'params': args.params}


def range_tag(args):
    """'' for the agreed range, else '-r<min>-<max>'.

    A run with another range must not look like the pair's normal result,
    neither in the config column nor in the file name.
    """
    if slot_range(args) in (None, (MIN_SLOTS, MAX_SLOTS)):
        return ''
    return f'-r{args.min_slots}-{args.max_slots}'


def configs(args):
    """(name, sysctl lines, extra pipebench arguments)."""
    off = [] if args.no_adaptive else ['pipe-adaptive 0']
    fixed = [('fixed64k', off, ''), ('fixed1m', off, '--size 1m')]
    pair = None
    if args.grow is not None:
        # The kernel rejects min > max at every write: open the range to
        # its widest first, then narrow it from below, then from above.
        narrow = ([f'pipe-adaptive-max-slots {args.max_slots}']
                  if args.max_slots != MAX_SLOTS else [])
        pair = (f'adaptive-G{args.grow}-S{args.shrink}{range_tag(args)}', [
            'pipe-adaptive 0',
            f'pipe-adaptive-grow {args.grow}',
            f'pipe-adaptive-shrink {args.shrink}',
            f'pipe-adaptive-max-slots {MAX_SLOTS}',
            f'pipe-adaptive-min-slots {args.min_slots}',
            *narrow,
            f'pipe-adaptive-window-ms {args.window_ms}',
            f'pipe-adaptive-params {args.params}',
            'pipe-adaptive 1',
        ], '')
    if args.preset == 'baseline':
        return fixed
    if args.preset == 'pair':
        return [pair]
    return fixed + ([pair] if pair else [])


def result_name(args):
    """File name stem of the result, from the values the plan really uses."""
    if args.preset == 'pair':
        return f'policy-{args.grow}-{args.shrink}{range_tag(args)}'
    return args.preset


def build(args):
    """Return (plan lines, number of CSV rows the plan must produce)."""
    if args.preset == 'smoke':
        args.scale, args.reps, args.warmup = min(args.scale, 1 / 64), 1, 0
        args.pins = args.pins if args.pins != 'same,diff' else 'diff'
        if args.grow is None and not args.no_adaptive:
            args.grow, args.shrink = 2, 1
    if args.preset == 'pair' and args.grow is None:
        raise SystemExit('pair needs --grow and --shrink')
    if args.grow is not None and args.no_adaptive:
        raise SystemExit('this kernel has no adaptive sysctls')
    given = (args.min_slots, args.max_slots) != (None, None)
    if given and (args.grow is None or args.preset == 'baseline'):
        raise SystemExit('--min-slots / --max-slots need an adaptive pair')
    args.min_slots = MIN_SLOTS if args.min_slots is None else args.min_slots
    args.max_slots = MAX_SLOTS if args.max_slots is None else args.max_slots
    if args.min_slots > args.max_slots:
        raise SystemExit('--min-slots is larger than --max-slots')
    only = set(filter(None, args.only.split(',')))
    loads = [w for w in workloads(args.scale)
             if not only or w[0] in only or f'{w[0]}-{w[1]}' in only]
    if not loads:
        raise SystemExit(f'--only {args.only} selects nothing')
    lines, rows, header = [], 0, ' --header'
    if any(w[0] == 'W6' for w in loads):
        lines += [f'gen tree /tmp/tree {size((128 << 20) * args.scale)}',
                  f'gen text /tmp/big.txt {size((64 << 20) * args.scale)}']
    for name, sysctls, extra in configs(args):
        lines += [f'sysctl {s}' for s in sysctls]
        for label, variant, cmd, limit in loads:
            reps = min(args.reps, limit.get('reps', args.reps))
            warmup = min(args.warmup, limit.get('warmup', args.warmup))
            softdef = variant.endswith('-softdef')
            # the default soft limit only matters to automatic growth
            if softdef and not name.startswith('adaptive'):
                continue
            if label == 'W5':
                lines.append('sysctl pipe-user-pages-soft '
                             + ('16384' if softdef else '0'))
            mode, rest = cmd.split(' ', 1)
            for pin in args.pins.split(','):
                lines.append(
                    f'run {mode} --prefix {PREFIX}{header} --config {name} '
                    f'--label {label} --variant {variant} --pin {pin} '
                    f'--warmup {warmup} --reps {reps} '
                    + (f'{extra} ' if extra else '') + rest)
                header = ''
                rows += reps
            if label == 'W5':
                lines.append('sysctl pipe-user-pages-soft 16384')
    return lines, rows


def parser():
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    p.add_argument('preset', choices=['baseline', 'pair', 'smoke'])
    p.add_argument('--grow', type=int, choices=range(1, 6))
    p.add_argument('--shrink', type=int, choices=range(1, 4), default=1)
    slots = [1 << n for n in range(4, 9)]
    p.add_argument('--min-slots', type=int, choices=slots,
                   help=f'pair: smallest pipe, default {MIN_SLOTS}')
    p.add_argument('--max-slots', type=int, choices=slots,
                   help=f'pair: largest pipe, default {MAX_SLOTS}')
    p.add_argument('--window-ms', type=int, default=100)
    p.add_argument('--params', default='0 0 0 0')
    p.add_argument('--reps', type=int, default=10)
    p.add_argument('--warmup', type=int, default=2)
    p.add_argument('--pins', default='same,diff')
    p.add_argument('--only', default='',
                   help='comma list of W1..W6 or W3-A style names')
    p.add_argument('--scale', type=float, default=1.0,
                   help='shrink data sizes and counts (not a measurement)')
    p.add_argument('--no-adaptive', action='store_true',
                   help='kernel without pipe-adaptive sysctls (vanilla)')
    p.add_argument('--rows', action='store_true',
                   help='print only the expected number of CSV rows')
    p.add_argument('--name', action='store_true',
                   help='print only the result file name stem')
    p.add_argument('--workloads', action='store_true',
                   help='print only the workload definition version')
    p.add_argument('--range', action='store_true',
                   help='print only "MIN MAX" slots of the adaptive config')
    p.add_argument('--meta', action='store_true',
                   help='print only the adaptive settings as key=value lines')
    return p


if __name__ == '__main__':
    options = parser().parse_args()
    plan, expected = build(options)
    if options.workloads:
        print(WORKLOADS)
    elif options.range:
        print(*(slot_range(options) or ()))
    elif options.meta:
        print('\n'.join(f'{k}={v}' for k, v in settings(options).items()))
    elif options.name:
        print(result_name(options))
    elif options.rows:
        print(expected)
    else:
        print('\n'.join(plan))
