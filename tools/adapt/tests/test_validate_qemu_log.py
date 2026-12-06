#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Host-side negative cases for the merge-gate log parser."""
import importlib.util
from pathlib import Path
import unittest

spec = importlib.util.spec_from_file_location(
    'qemu_validator', Path(__file__).resolve().parents[1] / 'validate_qemu_log.py')
validator = importlib.util.module_from_spec(spec)
spec.loader.exec_module(validator)

def complete_log():
    names = ['pipeline-256m', 'fcntl-sizes', 'unprivileged-cap',
             'nonblock-full', 'four-writers-four-readers']
    lines = [f'ADAPT_TEST PASS {mode}/{name}'
             for mode in ['off', 'on'] for name in names]
    lines += ['[0.0] smp: Brought up 1 node, 4 CPUs']
    lines += [f'ok {i} - constraint {i}' for i in range(1, 115)]
    return '\n'.join(lines + ['# 114 tests, 0 failed',
        'CONSTRAINT_TEST_RESULT: PASS', 'POLICY_TEST PASS sysctl-validation',
        'POLICY_TEST_RESULT: PASS', 'RESIZE_TEST PASS counters-present',
        'RESIZE_TEST_RESULT: PASS', 'ADAPT_TEST_RESULT: PASS']) + '\n'

class ValidatorTest(unittest.TestCase):
    def test_complete(self):
        self.assertEqual(validator.validate(complete_log(), True), 114)

    def test_single_cpu_guest_is_rejected(self):
        with self.assertRaises(ValueError):
            validator.validate(complete_log().replace('4 CPUs', '1 CPU'), True)

    def test_missing_named_result(self):
        with self.assertRaises(ValueError):
            validator.validate(complete_log().replace(
                'ADAPT_TEST PASS on/pipeline-256m\n', ''), True)

    def test_duplicate_named_result(self):
        with self.assertRaises(ValueError):
            validator.validate(complete_log() +
                'ADAPT_TEST PASS on/pipeline-256m\n', True)

    def test_truncated_suite(self):
        with self.assertRaises(ValueError):
            validator.validate(complete_log().replace('ok 94 - constraint 94\n', ''), True)

    def test_sequence_gap(self):
        with self.assertRaises(ValueError):
            validator.validate(complete_log().replace('ok 50 - ', 'ok 49 - '), True)

    def test_kernel_warnings(self):
        for warning in ['KASAN:', 'WARNING:', 'sysctl duplicate entry',
                        'possible circular locking', 'BUG:', 'Oops:']:
            with self.subTest(warning=warning), self.assertRaises(ValueError):
                validator.validate(complete_log() + warning, True)

    def test_kernel_ring_dump_still_rejects_warnings(self):
        # Info printk can be silenced on the console, but never in validation.
        for warning in ['WARNING: suspicious state', 'KASAN: bad access',
                        'INFO: possible circular locking dependency']:
            text = (complete_log() + 'ADAPT_KERNEL_LOG_BEGIN\n' + warning +
                    '\nADAPT_KERNEL_LOG_END\n')
            with self.subTest(warning=warning), self.assertRaises(ValueError):
                validator.validate(text, True)

    def test_kernel_info_dump_is_allowed(self):
        text = (complete_log() + 'ADAPT_KERNEL_LOG_BEGIN\n'
                '[0.0] smp: Brought up 1 node, 4 CPUs\n'
                'busybox (66) used greatest stack depth: 42 bytes left\n'
                'ADAPT_KERNEL_LOG_END\n')
        self.assertEqual(validator.validate(text, True), 114)

    def test_false_success(self):
        for text in [complete_log().replace('ADAPT_TEST_RESULT: PASS\n', ''),
                     complete_log() + 'not ok 95 - failure\n',
                     complete_log() + 'ADAPT_TEST FAIL on/pipeline-256m\n',
                     complete_log().replace('POLICY_TEST_RESULT: PASS\n', ''),
                     complete_log() + 'POLICY_TEST FAIL stream-G1-S1\n',
                     complete_log().replace('RESIZE_TEST_RESULT: PASS\n', ''),
                     complete_log() + 'RESIZE_TEST FAIL off/close-returns\n']:
            with self.assertRaises(ValueError):
                validator.validate(text, True)

if __name__ == '__main__':
    unittest.main()
