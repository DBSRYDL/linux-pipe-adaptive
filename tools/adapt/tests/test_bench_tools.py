#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Host-side checks for the [5] plan generator and result parser."""
import importlib.util
from pathlib import Path
import tempfile
import unittest

BENCH = Path(__file__).resolve().parents[1] / 'bench'


def load(name):
    spec = importlib.util.spec_from_file_location(name, BENCH / f'{name}.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


plan = load('plan')
analyze = load('analyze')
HEADER = ('config,workload,variant,pin,rep,throughput_MBps,rtt_p50_us,'
          'rtt_p99_us,reserved_avg_slots,reserved_peak_slots,grow,shrink,'
          'ebusy,denied,decide,resize_ns,elapsed_ms,bytes,'
          'reserved_end_slots,reserved_src,write_ms')


def row(config, rep, mbps, reserved=16, p99=0):
    return (f'{config},W1,64k,diff,{rep},{mbps},0.00,{p99},{reserved},'
            f'{reserved},0,0,0,0,0,0,10.0,1048576,{reserved},total_slots,1.0')


def log(rows, done='BENCH_DONE runs=2 failed=0'):
    lines = ['[    0.1] smp: Brought up 1 node, 4 CPUs',
             'BENCH_META guest_kernel=5.4.214', 'BENCH_META clocksource=tsc',
             'BENCH_ROW,' + HEADER]
    return '\n'.join(lines + ['BENCH_ROW,' + r for r in rows] + [done]) + '\n'


def build(*argv):
    return plan.build(plan.parser().parse_args(list(argv)))


class PlanTest(unittest.TestCase):
    def test_baseline_rows(self):
        lines, rows = build('baseline')
        runs = [l for l in lines if l.startswith('run ')]
        # 12 workload variants x 2 configs x 2 pins x 10 repetitions
        self.assertEqual((len(runs), rows), (48, 480))
        # W5 bursts in groups, so that a burst outlasts the decision window
        self.assertTrue(all('--pipes 1000 --group 250' in l
                            for l in runs if ' many ' in l))
        self.assertEqual(sum('--header' in l for l in runs), 1)
        self.assertEqual(sum('--size 1m' in l for l in runs), 24)
        self.assertFalse(any('softdef' in l for l in runs))

    def test_pair_sets_range_before_enabling(self):
        lines, rows = build('pair', '--grow', '3', '--shrink', '2')
        ctl = [l for l in lines if l.startswith('sysctl pipe-adaptive')]
        self.assertEqual(ctl[0], 'sysctl pipe-adaptive 0')
        self.assertEqual(ctl[-1], 'sysctl pipe-adaptive 1')
        self.assertLess(ctl.index('sysctl pipe-adaptive-max-slots 256'),
                        ctl.index('sysctl pipe-adaptive-min-slots 16'))
        self.assertEqual(rows, 13 * 2 * 10)
        self.assertTrue(all('--config adaptive-G3-S2' in l
                            for l in lines if l.startswith('run ')))

    def test_w5_lifts_and_restores_soft_limit(self):
        lines, _ = build('pair', '--grow', '1', '--only', 'W5')
        soft = [l for l in lines if 'pipe-user-pages-soft' in l]
        self.assertEqual([l.split()[-1] for l in soft],
                         ['0', '16384', '16384', '16384'])

    def test_vanilla_plan_has_no_adaptive_sysctl(self):
        lines, _ = build('baseline', '--no-adaptive')
        self.assertFalse(any('pipe-adaptive' in l for l in lines))
        with self.assertRaises(SystemExit):
            build('pair', '--grow', '1', '--no-adaptive')

    def test_only_filter(self):
        lines, rows = build('baseline', '--only', 'W3-A,W4', '--reps', '3',
                            '--pins', 'diff')
        self.assertEqual(rows, 3 * 2 * 3)
        with self.assertRaises(SystemExit):
            build('baseline', '--only', 'W9')

    def test_result_name_uses_resolved_pair(self):
        def name(*argv):
            args = plan.parser().parse_args(list(argv))
            lines, _ = plan.build(args)
            return plan.result_name(args), lines
        # --shrink defaults to 1: the file must say so (PR #19 review)
        stem, lines = name('pair', '--grow', '2')
        self.assertEqual(stem, 'policy-2-1')
        self.assertTrue(any('--config adaptive-G2-S1' in l for l in lines))
        self.assertEqual(name('pair', '--shrink', '3', '--grow', '4')[0],
                         'policy-4-3')
        self.assertEqual(name('baseline', '--only', 'W1')[0], 'baseline')
        self.assertEqual(name('smoke')[0], 'smoke')


class ExtractTest(unittest.TestCase):
    def test_complete(self):
        header, rows, meta = analyze.extract(
            log([row('fixed64k', 1, 100.0), row('fixed1m', 1, 200.0)]), 2)
        self.assertEqual((len(header), len(rows)), (21, 2))
        self.assertEqual(meta['clocksource'], 'tsc')

    def test_rejected_logs(self):
        good = [row('fixed64k', 1, 100.0), row('fixed1m', 1, 200.0)]
        noise = good[0].replace('100.0', '10[    4.7] x used greatest')
        for text, rows in [
                (log(good, ''), 2),                         # no BENCH_DONE
                (log(good, 'BENCH_DONE runs=2 failed=1'), 2),
                (log(good), 3),                             # a row is missing
                (log(good[:1] + [good[1][:-9]]), 2),        # cut-off row
                (log([noise, good[1]]), 2),                 # console noise
                (log(good) + 'BENCH_ERR run flow\n', 2),
                (log(good) + 'WARNING: CPU: 1 PID: 7\n', 2)]:
            with self.subTest(text=text[-60:]), self.assertRaises(ValueError):
                analyze.extract(text, rows)


class SummaryTest(unittest.TestCase):
    def test_median_iqr_and_reference(self):
        rows = [row('fixed1m', i, v, 256, 40) for i, v in
                enumerate([190, 200, 210, 220, 1000], 1)]
        rows += [row('adaptive-G2-S1', i, v, 64, 50) for i, v in
                 enumerate([170, 180, 190], 1)]
        text = log(rows)
        header, data, _ = analyze.extract(text)
        items = analyze.summarize([dict(zip(header, r)) for r in data])
        ref, pair = items
        self.assertEqual((ref['mbps'], ref['mbps_iqr'], ref['reps']),
                         (210, 20, 5))
        self.assertAlmostEqual(pair['mbps_pct'], 100 * 180 / 210)
        self.assertEqual((pair['res_pct'], pair['p99_pct']), (25, 125))
        table = analyze.table(items, 'fixed1m', x=85)
        self.assertIn('| 86% ok |', table)

    def write(self, directory, name, meta, rows):
        path = Path(directory) / name
        path.write_text(''.join(f'# {k}={v}\n' for k, v in meta.items()) +
                        HEADER + '\n' + '\n'.join(rows) + '\n')
        return str(path)

    def test_kernels_are_not_pooled(self):
        """PR #19 review: main 200, vanilla 100, main adaptive 160 MiB/s.

        Pooling both baselines gave a 150 MiB/s reference and "107% ok" at
        --x 90. Against main's own baseline the pair is at 80%.
        """
        main = {'kernel_commit': 'aaaa111', 'kernel_source_commit': 'kkkk111',
                'accel': 'kvm'}
        # a later tools-only commit: new HEAD, same kernel source
        later = dict(main, kernel_commit='bbbb222')
        vanilla = {'kernel_commit': '6a0d8f9', 'accel': 'kvm',
                   'kernel_source_commit': '6a0d8f9'}
        with tempfile.TemporaryDirectory() as d:
            files = [
                self.write(d, 'baseline-aaaa111.csv', main,
                           [row('fixed1m', i, 200.0, 256) for i in (1, 2)]),
                self.write(d, 'baseline-6a0d8f9.csv', vanilla,
                           [row('fixed1m', i, 100.0, 256) for i in (1, 2)]),
                self.write(d, 'policy-2-1-bbbb222.csv', later,
                           [row('adaptive-G2-S1', i, 160.0, 64)
                            for i in (1, 2)])]
            items = analyze.summarize(analyze.load(files))
        by = {(i['kernel'], i['config']): i for i in items}
        self.assertEqual(len(items), 3)
        self.assertEqual(by['kkkk111 w1', 'fixed1m']['mbps'], 200)
        self.assertEqual(by['6a0d8f9 w1', 'fixed1m']['mbps'], 100)
        self.assertEqual(by['kkkk111 w1', 'adaptive-G2-S1']['mbps_pct'], 80)
        self.assertIn('| 80% low |', analyze.table(items, 'fixed1m', x=90))

    def test_no_reference_on_the_same_kernel(self):
        vanilla = {'kernel_source_commit': '6a0d8f9', 'accel': 'kvm'}
        other = {'kernel_source_commit': 'kkkk111', 'accel': 'kvm'}
        tcg = dict(other, accel='tcg')
        with tempfile.TemporaryDirectory() as d:
            files = [
                self.write(d, 'a.csv', vanilla, [row('fixed1m', 1, 100.0)]),
                self.write(d, 'b.csv', tcg, [row('fixed1m', 1, 500.0)]),
                self.write(d, 'c.csv', other,
                           [row('adaptive-G2-S1', 1, 160.0)])]
            items = analyze.summarize(analyze.load(files))
        pair = [i for i in items if i['config'] == 'adaptive-G2-S1'][0]
        # neither the vanilla nor the TCG baseline is its reference
        self.assertIsNone(pair['mbps_pct'])
        self.assertEqual({i['kernel'] for i in items},
                         {'6a0d8f9 w1', 'kkkk111-tcg w1', 'kkkk111 w1'})

    def test_workload_versions_are_not_pooled(self):
        """A baseline from before a workload change is no reference after."""
        old = {'kernel_source_commit': 'kkkk111', 'accel': 'kvm'}
        new = dict(old, workloads='2')
        with tempfile.TemporaryDirectory() as d:
            files = [
                self.write(d, 'old.csv', old, [row('fixed1m', 1, 300.0)]),
                self.write(d, 'new.csv', new, [row('fixed1m', 1, 200.0)]),
                self.write(d, 'pair.csv', new,
                           [row('adaptive-G2-S1', 1, 150.0)])]
            items = analyze.summarize(analyze.load(files))
        by = {(i['kernel'], i['config']): i for i in items}
        self.assertEqual(by['kkkk111 w1', 'fixed1m']['mbps'], 300)
        self.assertEqual(by['kkkk111 w2', 'fixed1m']['mbps'], 200)
        self.assertEqual(by['kkkk111 w2', 'adaptive-G2-S1']['mbps_pct'], 75)


if __name__ == '__main__':
    unittest.main()
