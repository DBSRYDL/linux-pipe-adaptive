#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Host-side checks for the [5] plan generator and result parser."""
import importlib.util
from pathlib import Path
import shutil
import subprocess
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


# the columns timed workloads added; older files end at write_ms
TIMED = ('busy_MBps,idle_avg_slots,idle_back_mean_ms,idle_back_miss,'
         'idle_start_slots,idle_back_ms,idle_end_slots,idle_slot_s,'
         'idle_changes,idle_full_waits,timeline')
HEADER2 = HEADER + ',' + TIMED
TIMELINE = '0:16;0:B;800:64;10001:I;14010:16;25000:B;35000:I;50000:E'


def timed_row(config, rep, mbps, **phases):
    """A W3-E row; keyword arguments replace the per-phase columns."""
    cols = dict.fromkeys(TIMED.split(','), '')
    cols.update(idle_avg_slots=0, idle_back_mean_ms=0, idle_back_miss=0)
    cols.update(phases)
    return (f'{config},W3,E,diff,{rep},{mbps},0.00,0,16,16,2,2,0,0,750,0,'
            f'75000.0,1048576,16,total_slots,1.0,'
            + ','.join(str(cols[c]) for c in TIMED.split(',')))


# S2-like: back after 4 s and 8 s, the third idle phase ends at 64 slots
BACKOFF = dict(busy_MBps='37.0;36.0;35.0', idle_avg_slots=88.7,
               idle_back_mean_ms=9010, idle_back_miss=1,
               idle_start_slots='256;256;256', idle_back_ms='4010;8020;-',
               idle_end_slots='16;16;64', idle_slot_s='739.7;1394.2;1856.0',
               idle_changes='1200:128|4010:16;8020:16;2000:128|10000:64',
               idle_full_waits='0;0;2', timeline=TIMELINE)
NEVER = dict(busy_MBps='38.0;38.0;38.0', idle_avg_slots=256,
             idle_back_mean_ms=15000, idle_back_miss=3,
             idle_start_slots='256;256;256', idle_back_ms='-;-;-',
             idle_end_slots='256;256;256', idle_slot_s='3840.0;3840.0;3840.0',
             idle_changes='-;-;-', idle_full_waits='-;-;-',
             timeline='0:256;0:B;10000:I')


class PlanTest(unittest.TestCase):
    def test_baseline_rows(self):
        lines, rows = build('baseline')
        runs = [l for l in lines if l.startswith('run ')]
        # 16 workload variants x 2 configs x 2 pins x 10 repetitions, and
        # the timed W3-E with 3
        self.assertEqual((len(runs), rows), (68, 640 + 2 * 2 * 3))
        # W5 bursts in groups, so that a burst outlasts the decision window
        self.assertTrue(all('--pipes 1000 --group 250 --burst-bytes 512k'
                            in l and '--rwork-us 20' in l
                            for l in runs if ' many ' in l))
        self.assertEqual(sum('--header' in l for l in runs), 1)
        self.assertEqual(sum('--size 1m' in l for l in runs), 34)
        self.assertFalse(any('softdef' in l for l in runs))

    def test_read_size_is_on_every_line(self):
        """PR #21 review: the definition must not rest on a default."""
        lines, _ = build('baseline', '--pins', 'diff')
        runs = [l for l in lines if l.startswith('run ')]
        for line in runs:
            if ' flow ' in line or ' many ' in line:
                self.assertEqual(line.count('--rbuf'), 1, line)
            else:
                self.assertNotIn('--rbuf', line)
        # #23 B-3: W1 once more with the read size of the first run
        big = [l for l in runs if '--rbuf 1m' in l]
        self.assertEqual(len(big), 3 * 2)
        self.assertTrue(all('--label W1 --variant ' in l and '-r1m ' in l
                            for l in big))
        self.assertEqual(sum('--rbuf 64k' in l and '--label W1 ' in l
                             for l in runs), 4 * 2)
        # #22: the judged W1 runs for seconds, not for three windows
        long = [l for l in runs if '--variant 64k-long ' in l]
        self.assertEqual(len(long), 2)
        self.assertTrue(all('--bytes 40g --block 64k --rbuf 64k' in l
                            for l in long))

    def test_pair_sets_range_before_enabling(self):
        lines, rows = build('pair', '--grow', '3', '--shrink', '2')
        ctl = [l for l in lines if l.startswith('sysctl pipe-adaptive')]
        self.assertEqual(ctl[0], 'sysctl pipe-adaptive 0')
        self.assertEqual(ctl[-1], 'sysctl pipe-adaptive 1')
        self.assertLess(ctl.index('sysctl pipe-adaptive-max-slots 256'),
                        ctl.index('sysctl pipe-adaptive-min-slots 16'))
        self.assertEqual(rows, 17 * 2 * 10 + 2 * 3)
        self.assertEqual(sum('slots' in l for l in ctl), 2)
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

    def test_shrink_workload_is_timed_and_short_on_reps(self):
        """#23 B-2: pipesim E, 10 s busy / 15 s idle, three times."""
        lines, rows = build('pair', '--grow', '2', '--only', 'W3-E')
        runs = [l for l in lines if l.startswith('run ')]
        self.assertEqual((len(runs), rows), (2, 2 * 3))
        for line in runs:
            self.assertIn('--warmup 0 --reps 3 ', line)
            self.assertIn('--phases 3 --busy-ms 10000 --idle-ms 15000 '
                          '--idle-wwork-us 1950 --rbuf 64k', line)
            self.assertIn('--wwork-us 100 --rrun-ms 30 --rpause-ms 15', line)
            self.assertNotIn('--bytes', line)
        # fewer repetitions when asked, never more than three
        _, rows = build('pair', '--grow', '2', '--only', 'W3-E', '--reps',
                        '2', '--pins', 'diff')
        self.assertEqual(rows, 2)
        lines, rows = build('smoke', '--only', 'W3-E')
        self.assertTrue(all('--busy-ms 300 --idle-ms 450' in l
                            for l in lines if l.startswith('run ')))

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

    def test_settings_are_recorded_with_their_defaults(self):
        """handoff 5 9-2: window and params must be in every pair CSV."""
        args = plan.parser().parse_args(['pair', '--grow', '4'])
        plan.build(args)
        self.assertEqual(plan.settings(args), {
            'grow': 4, 'shrink': 1, 'min_slots': 16, 'max_slots': 256,
            'window_ms': 100, 'params': '0 0 0 0'})
        args = plan.parser().parse_args(
            ['pair', '--grow', '5', '--shrink', '2', '--window-ms', '50',
             '--params', '10 1000 0 0'])
        lines, _ = plan.build(args)
        got = plan.settings(args)
        self.assertEqual((got['window_ms'], got['params']),
                         (50, '10 1000 0 0'))
        # the same values the guest is told to set
        self.assertIn('sysctl pipe-adaptive-window-ms 50', lines)
        self.assertIn('sysctl pipe-adaptive-params 10 1000 0 0', lines)
        base = plan.parser().parse_args(['baseline'])
        plan.build(base)
        self.assertEqual(plan.settings(base), {})

    def test_other_slot_range_gets_its_own_names(self):
        """#23 B-4: min = max = 16 keeps deciding but cannot resize."""
        args = plan.parser().parse_args(
            ['pair', '--grow', '3', '--min-slots', '16', '--max-slots', '16'])
        lines, _ = plan.build(args)
        self.assertEqual(plan.result_name(args), 'policy-3-1-r16-16')
        self.assertEqual(plan.slot_range(args), (16, 16))
        self.assertTrue(all('--config adaptive-G3-S1-r16-16 ' in l
                            for l in lines if l.startswith('run ')))
        # widest range first: no write may see min > max
        ctl = [l.split('pipe-adaptive-')[1] for l in lines if 'slots' in l]
        self.assertEqual(ctl, ['max-slots 256', 'min-slots 16',
                               'max-slots 16'])
        lines, _ = build('pair', '--grow', '1', '--min-slots', '64',
                         '--max-slots', '128')
        ctl = [l.split('pipe-adaptive-')[1] for l in lines if 'slots' in l]
        self.assertEqual(ctl, ['max-slots 256', 'min-slots 64',
                               'max-slots 128'])
        # the agreed range keeps the plain names
        args = plan.parser().parse_args(
            ['pair', '--grow', '3', '--min-slots', '16', '--max-slots', '256'])
        plan.build(args)
        self.assertEqual(plan.result_name(args), 'policy-3-1')
        base = plan.parser().parse_args(['baseline'])
        plan.build(base)
        self.assertIsNone(plan.slot_range(base))
        for argv in (['baseline', '--min-slots', '16'],
                     ['pair', '--grow', '1', '--min-slots', '64',
                      '--max-slots', '32']):
            with self.subTest(argv=argv), self.assertRaises(SystemExit):
                build(*argv)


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


class TimelineTest(unittest.TestCase):
    def log2(self, rows):
        return log(rows).replace(HEADER, HEADER2)

    def test_timed_rows(self):
        rows = [timed_row('fixed1m', 1, 38.0, **NEVER),
                timed_row('adaptive-G2-S2', 1, 36.0, **BACKOFF),
                timed_row('fixed64k', 1, 26.0)]
        header, data, _ = analyze.extract(self.log2(rows), 3)
        self.assertEqual((len(header), len(data)), (32, 3))
        got = dict(zip(header, data[1]))
        # #22: every idle phase keeps its own values
        self.assertEqual(got['idle_back_ms'], '4010;8020;-')
        self.assertEqual(got['idle_end_slots'], '16;16;64')
        self.assertEqual(analyze.phased(got['idle_back_ms']),
                         [4010, 8020, None])
        self.assertEqual(data[2][-1], '')

    def test_damaged_phase_columns_are_rejected(self):
        bad = [('timeline', '0:16;0:B;80[   4.2] x'),
               ('timeline', '0:16;;3:I'), ('timeline', '0:Q'),
               ('idle_back_ms', '4010;80[  4.2] x;-'),
               ('idle_back_ms', '4010;;-'), ('idle_end_slots', '16;x'),
               ('idle_changes', '1200:128|;-'), ('idle_changes', '1200|16'),
               ('busy_MBps', '37.0;36.')]
        for name, value in bad:
            with self.subTest(name=name, value=value), \
                    self.assertRaises(ValueError):
                analyze.extract(self.log2(
                    [timed_row('fixed64k', 1, 26.0, **{name: value})]), 1)
        ok = dict(timeline='0:16;5:32;' * 100 + '9:E;...',
                  idle_changes='1:32|2:16|...;-;3:64')
        analyze.extract(self.log2([timed_row('fixed64k', 1, 26.0, **ok)]), 1)

    @unittest.skipUnless(shutil.which('gcc'), 'needs gcc')
    def test_pipebench_reports_each_idle_phase(self):
        """PR #26 review: the third idle phase never gets back to 16 slots.

        pipebench selftest runs its phase arithmetic on a made-up run:
        three 15 s idle phases that start at 256 slots; back at 16 slots
        after 4.01 s and 8.02 s, and never in the third, which ends at 64.
        """
        with tempfile.TemporaryDirectory() as d:
            exe = str(Path(d) / 'pipebench')
            subprocess.run(['gcc', '-O2', '-Wall', '-Wextra', '-Werror',
                            '-o', exe, str(BENCH / 'pipebench.c')],
                           check=True)
            out = subprocess.run([exe, 'selftest'], check=True,
                                 capture_output=True, text=True).stdout
        header, row = [l.split(',') for l in out.splitlines()]
        self.assertEqual(','.join(header), HEADER2)
        got = dict(zip(header, row))
        self.assertEqual(got['idle_start_slots'], '256;256;256')
        self.assertEqual(got['idle_back_ms'], '4010;8020;-')
        self.assertEqual(got['idle_end_slots'], '16;16;64')
        self.assertEqual(got['idle_slot_s'], '739.7;1394.2;1856.0')
        self.assertEqual(got['idle_changes'], '1200:128|2400:64|4010:16;'
                         '2000:128|8020:16;2000:128|10000:64')
        self.assertEqual(got['idle_full_waits'], '0;0;2')
        self.assertEqual(got['busy_MBps'], '37.00;36.00;35.00')
        self.assertEqual(got['throughput_MBps'], '36.00')
        # the pipesim E numbers: the phase never back counts its 15 s
        self.assertEqual((got['idle_back_mean_ms'], got['idle_back_miss'],
                          got['idle_avg_slots']), ('9010', '1', '88.7'))
        self.assertTrue(got['timeline'].startswith('0:B;0:16;1000:256;'))
        self.assertTrue(got['timeline'].endswith(';70000:64;75000:E'))
        # and the row is one the result parser takes
        analyze.extract(log([','.join(row)]).replace(HEADER, HEADER2), 1)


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
        # #23 B-5: the spread next to the median
        self.assertEqual((ref['mbps_min'], ref['mbps_max']), (190, 1000))
        self.assertIn('| 210.0 (20.0) | 190.0-1000.0 |', table)
        # files from before the timed columns have no second table
        self.assertEqual(analyze.idle_table(items, 'fixed1m'), '')

    def write(self, directory, name, meta, rows, header=HEADER):
        path = Path(directory) / name
        path.write_text(''.join(f'# {k}={v}\n' for k, v in meta.items()) +
                        header + '\n' + '\n'.join(rows) + '\n')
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

    def test_idle_phases_of_a_timed_workload(self):
        meta = {'kernel_source_commit': 'kkkk111', 'accel': 'kvm',
                'workloads': '3'}
        # second repetition: back later in phase 1, not at all in phase 2
        late = dict(BACKOFF, idle_back_ms='5010;-;-', idle_back_miss=2,
                    idle_end_slots='16;32;64', busy_MBps='37.4;30.0;35.0')
        third = dict(BACKOFF, idle_back_ms='4510;8030;-')
        with tempfile.TemporaryDirectory() as d:
            files = [
                self.write(d, 'b.csv', meta, [
                    timed_row('fixed1m', 1, 38.0, **NEVER)], HEADER2),
                self.write(d, 'p.csv', meta, [
                    timed_row('adaptive-G2-S2', 1, 36.0, **BACKOFF),
                    timed_row('adaptive-G2-S2', 2, 34.0, **late),
                    timed_row('adaptive-G2-S2', 3, 36.0, **third)],
                    HEADER2)]
            items = analyze.summarize(analyze.load(files))
        ref, got = items
        one, two, three = got['phases']
        # each idle phase by itself, over the three repetitions
        self.assertEqual((one['back'], one['back_min'], one['back_max'],
                          one['miss'], one['n']), (4510, 4010, 5010, 0, 3))
        self.assertEqual((two['back'], two['miss']), (8025, 1))
        self.assertEqual((three['back'], three['miss'], three['end']),
                         (None, 3, 64))
        self.assertEqual(two['end'], 16)
        self.assertEqual(three['waits'], 2)
        # the busy phase before it, against the same phase of fixed 1 MiB
        self.assertAlmostEqual(two['busy_pct'], 100 * 36 / 38)
        # the whole run: 4 of the 9 idle phases never got back
        self.assertEqual((got['idle_miss'], got['idle_phases']), (4, 9))
        self.assertEqual((ref['idle_miss'], ref['idle_phases']), (3, 3))
        text = analyze.idle_table(items, 'fixed1m')
        self.assertIn('| adaptive-G2-S2 | W3 | E | diff | 1 | 3 | 37.0 '
                      '| 97% | 256 | 4510 (4010-5010) | 0/3 | 16 | 740 '
                      '| 0 |', text)
        self.assertIn('| diff | 3 | 3 | 35.0 | 92% | 256 | - | 3/3 | 64 '
                      '| 1856 | 2 |', text)
        self.assertIn('| diff | all | 3 | 36.0 | 95% | avg 88.7 '
                      '| mean 9010 | 4/9 | - | 3990 | - |', text)
        self.assertIn('| fixed1m | W3 | E | diff | 1 | 1 | 38.0 | 100% '
                      '| 256 | - | 1/1 | 256 | 3840 | - |', text)

    def test_tagged_repeat_is_not_pooled(self):
        """#23 B-5: a repeat in another boot stays a separate group."""
        meta = {'kernel_source_commit': 'kkkk111', 'accel': 'kvm'}
        again = dict(meta, tag='boot2')
        with tempfile.TemporaryDirectory() as d:
            files = [
                self.write(d, 'b.csv', meta, [row('fixed1m', 1, 200.0)]),
                self.write(d, 'p.csv', meta,
                           [row('adaptive-G2-S1', 1, 180.0)]),
                self.write(d, 'b2.csv', again, [row('fixed1m', 1, 100.0)]),
                self.write(d, 'p2.csv', again,
                           [row('adaptive-G2-S1', 1, 95.0)])]
            items = analyze.summarize(analyze.load(files))
        by = {(i['kernel'], i['config']): i for i in items}
        self.assertEqual(len(items), 4)
        self.assertEqual(by['kkkk111 w1', 'adaptive-G2-S1']['mbps_pct'], 90)
        self.assertEqual(by['kkkk111 w1 boot2', 'adaptive-G2-S1']
                         ['mbps_pct'], 95)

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

    def test_other_slot_range_is_its_own_config(self):
        meta = {'kernel_source_commit': 'kkkk111', 'accel': 'kvm',
                'workloads': '3'}
        with tempfile.TemporaryDirectory() as d:
            files = [
                self.write(d, 'b.csv', meta, [row('fixed1m', 1, 200.0)]),
                self.write(d, 'p.csv', meta,
                           [row('adaptive-G3-S1', 1, 180.0)]),
                self.write(d, 'r.csv', dict(meta, min_slots='16',
                                            max_slots='16'),
                           [row('adaptive-G3-S1-r16-16', 1, 100.0)])]
            items = analyze.summarize(analyze.load(files))
        by = {i['config']: i for i in items}
        self.assertEqual(len(items), 3)
        self.assertEqual(by['adaptive-G3-S1']['mbps_pct'], 90)
        self.assertEqual(by['adaptive-G3-S1-r16-16']['mbps_pct'], 50)


if __name__ == '__main__':
    unittest.main()
