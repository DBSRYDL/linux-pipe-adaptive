#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""A perf smoke must never substitute for a sanitized merge gate."""
from pathlib import Path
import subprocess
import tempfile
import unittest

CHECK = Path(__file__).resolve().parents[1] / 'check_config.sh'
DEBUG = {'PROVE_LOCKING', 'KASAN', 'DEBUG_ATOMIC_SLEEP', 'DEBUG_FS'}
PERF = {'HYPERVISOR_GUEST', 'PARAVIRT', 'KVM_GUEST', 'DEBUG_FS'}


class ConfigProfileTest(unittest.TestCase):
    def check(self, profile, enabled, valid):
        with tempfile.TemporaryDirectory() as directory:
            config = Path(directory) / '.config'
            config.write_text(''.join(f'CONFIG_{key}=y\n'
                                      for key in sorted(enabled)))
            result = subprocess.run(['bash', str(CHECK), profile, str(config)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode == 0, valid, result.stdout)

    def test_debug_merge(self):
        self.check('merge', DEBUG, True)
        for option in DEBUG:
            with self.subTest(missing=option):
                self.check('merge', DEBUG - {option}, False)

    def test_perf_cannot_pass_merge(self):
        self.check('merge', PERF, False)

    def test_perf_smoke(self):
        self.check('perf', PERF, True)
        for option in PERF:
            with self.subTest(missing=option):
                self.check('perf', PERF - {option}, False)

    def test_instrumented_perf_is_rejected(self):
        for option in ['PROVE_LOCKING', 'KASAN', 'DEBUG_ATOMIC_SLEEP', 'LOCKDEP']:
            with self.subTest(debug=option):
                self.check('perf', PERF | {option}, False)

    def test_unknown_profile(self):
        self.check('typo', DEBUG | PERF, False)


if __name__ == '__main__':
    unittest.main()
