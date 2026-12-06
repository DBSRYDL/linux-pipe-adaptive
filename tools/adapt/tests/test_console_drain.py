#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise the real console helper on a tty and on a non-tty output."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


@unittest.skipUnless(sys.platform.startswith('linux') and shutil.which('gcc'),
                     'requires Linux tty support and GCC')
class ConsoleDrainTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory(prefix='pipe-console-test-')
        cls.addClassCleanup(cls.directory.cleanup)
        cls.binary = Path(cls.directory.name) / 'pipe_console_drain'
        subprocess.run(['gcc', '-O2', '-Wall', '-Wextra', '-Werror',
                        str(Path(__file__).with_name('pipe_console_drain.c')),
                        '-o', str(cls.binary)], check=True)

    def test_tty_output_drains(self):
        master, slave = os.openpty()
        try:
            os.write(slave, b'ADAPT_TEST_RESULT: PASS\n')
            result = subprocess.run([self.binary], stdout=slave,
                                    stderr=subprocess.PIPE, timeout=5)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(b'ADAPT_TEST_RESULT: PASS', os.read(master, 4096))
        finally:
            os.close(slave)
            os.close(master)

    def test_non_tty_output_fails(self):
        result = subprocess.run([self.binary], stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, timeout=5)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b'console drain', result.stderr)


if __name__ == '__main__':
    unittest.main()
