#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Write the guest plan for one benchmark boot (#14).

A plan is a list of lines that tools/adapt/bench/init executes in order:

    sysctl NAME VALUE...     write /proc/sys/fs/NAME
    gen text|tree PATH SIZE  pipebench gen (inputs for W6)
    run ARGS...              pipebench ARGS, one CSV row per measured rep

Presets:
    baseline  fixed 64 KiB and fixed 1 MiB, W1-W6
    pair      one adaptive pair (--grow G --shrink S), W1-W6
    smoke     a few tiny runs of everything; functional check only
"""
import argparse

PREFIX = 'BENCH_ROW,'
# Bump when a workload's definition changes, so that results measured with
# different definitions are never compared (analyze.py keeps them apart).
#   1  first run (2026-11-30): 1 MiB reads, W5 one pipe after the other
#   2  64 KiB reads (W1-W3, W5), W5 bursts in groups of 250 pipes
WORKLOADS = 2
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
    """(label, variant, pipebench mode and arguments) in running order."""
    b = lambda n: size(n * scale)
    count = max(int(200000 * scale), 2000)
    pipes = max(int(1000 * scale), 20)
    active_ms = max(int(3000 * scale), 200)
    # a quarter of the pipes burst together: each burst then spans about
    # three 100 ms windows instead of ending within a millisecond
    many = (f'many --pipes {pipes} --group {max(pipes // 4, 1)} '
            f'--burst-bytes 256k --active 4 --active-ms {active_ms} '
            '--rwork-us 20')
    return [
        ('W1', '4k', f'flow --bytes {b(1 << 30)} --block 4k'),
        ('W1', '64k', f'flow --bytes {b(1 << 30)} --block 64k'),
        ('W1', '1m', f'flow --bytes {b(1 << 30)} --block 1m'),
        # reader does 50 us of work per 4 KiB: about 80 MiB/s
        ('W2', 'r50us', f'flow --bytes {b(256 << 20)} --block 64k '
                        '--rwork-us 50'),
        # writer: 1 MiB at once, then 50 ms off; reader about 40 MiB/s
        ('W3', 'burst', f'flow --bytes {b(64 << 20)} --block 64k '
                        '--burst-bytes 1m --wpause-ms 50 --rwork-us 100'),
        # pipesim A and D (tools/adapt/policy/README.md): producer about
        # 37 MiB/s, consumer pauses 15 ms after 30 ms / after 3 s
        ('W3', 'A', f'flow --bytes {b(128 << 20)} --block 4k --wwork-us 100 '
                    '--rrun-ms 30 --rpause-ms 15'),
        ('W3', 'D', f'flow --bytes {b(1 << 30)} --block 4k --wwork-us 100 '
                    '--rrun-ms 3000 --rpause-ms 15'),
        ('W4', '1b', f'pingpong --msg 1 --count {count}'),
        ('W4', '512b', f'pingpong --msg 512 --count {count}'),
        # soft limit lifted for this run, see emit()
        ('W5', f'p{pipes}', many),
        ('W5', f'p{pipes}-softdef', many),
        ('W6', 'tar-gzip', f'exec --bytes {b(128 << 20)} -- {TAR}'),
        ('W6', 'cat-sort', f'exec --bytes {b(64 << 20)} -- {SORT}'),
    ]


def configs(args):
    """(name, sysctl lines, extra pipebench arguments)."""
    off = [] if args.no_adaptive else ['pipe-adaptive 0']
    fixed = [('fixed64k', off, ''), ('fixed1m', off, '--size 1m')]
    pair = None
    if args.grow is not None:
        pair = (f'adaptive-G{args.grow}-S{args.shrink}', [
            'pipe-adaptive 0',
            f'pipe-adaptive-grow {args.grow}',
            f'pipe-adaptive-shrink {args.shrink}',
            'pipe-adaptive-max-slots 256',
            'pipe-adaptive-min-slots 16',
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
        return f'policy-{args.grow}-{args.shrink}'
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
        for label, variant, cmd in loads:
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
                    f'--warmup {args.warmup} --reps {args.reps} '
                    + (f'{extra} ' if extra else '') + rest)
                header = ''
                rows += args.reps
            if label == 'W5':
                lines.append('sysctl pipe-user-pages-soft 16384')
    return lines, rows


def parser():
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    p.add_argument('preset', choices=['baseline', 'pair', 'smoke'])
    p.add_argument('--grow', type=int, choices=range(1, 6))
    p.add_argument('--shrink', type=int, choices=range(1, 4), default=1)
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
    return p


if __name__ == '__main__':
    options = parser().parse_args()
    plan, expected = build(options)
    if options.workloads:
        print(WORKLOADS)
    elif options.name:
        print(result_name(options))
    elif options.rows:
        print(expected)
    else:
        print('\n'.join(plan))
