#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Require every named smoke test, a complete TAP suite and clean kernel logs."""
import re
import sys
from pathlib import Path

def validate(text, selftest):
    bad = (r'BUG:|WARNING:|KASAN:|INFO: possible|Kernel panic|Oops:|'
           r'general protection fault|sleeping function called from invalid context|'
           r'INFO: trying to register|DEBUG_LOCKS_WARN_ON|invalid opcode|'
           r'sysctl duplicate entry|possible circular locking')
    if re.search(bad, text) or re.search(
            r'^(?:not ok |ADAPT_TEST FAIL|POLICY_TEST FAIL|RESIZE_TEST FAIL)',
            text, re.M):
        raise ValueError('test failure or kernel warning')
    if not re.search(r'smp: Brought up .*\b4 CPUs\b', text):
        raise ValueError('guest did not bring up four CPUs')
    names = ['pipeline-256m', 'fcntl-sizes', 'unprivileged-cap',
             'nonblock-full', 'four-writers-four-readers']
    expected = {f'{mode}/{name}' for mode in ['off', 'on'] for name in names}
    passed = re.findall(r'^ADAPT_TEST PASS (\S+)\s*$', text, re.M)
    if set(passed) != expected or len(passed) != len(expected):
        raise ValueError('missing, unexpected or duplicate named smoke verdicts')
    tap = re.findall(r'^ok (\d+) - ', text, re.M)
    summaries = re.findall(r'^# (\d+) tests, (\d+) failed\s*$', text, re.M)
    if len(summaries) != 1:
        raise ValueError('constraint summary missing or duplicated')
    count, failures = map(int, summaries[0])
    if failures or count != len(tap) or count < (114 if selftest else 32):
        raise ValueError('incomplete constraint suite')
    if list(map(int, tap)) != list(range(1, count + 1)):
        raise ValueError('constraint sequence incomplete')
    for marker in ['CONSTRAINT_TEST_RESULT: PASS', 'POLICY_TEST_RESULT: PASS',
                   'RESIZE_TEST_RESULT: PASS', 'ADAPT_TEST_RESULT: PASS']:
        if len(re.findall(r'^' + re.escape(marker) + r'\s*$', text, re.M)) != 1:
            raise ValueError('final verdict missing or duplicated')
    return count

if __name__ == '__main__':
    try:
        count = validate(Path(sys.argv[1]).read_text(errors='replace'),
                         '--selftest' in sys.argv[2:])
    except (OSError, ValueError) as error:
        raise SystemExit(f'RESULT: FAIL ({error})')
    print(f'RESULT: PASS (10 named smoke checks; {count} constraint checks)')
