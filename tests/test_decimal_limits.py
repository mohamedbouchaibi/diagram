import os
import subprocess
import sys
import unittest
from pathlib import Path


class DecimalLimits(unittest.TestCase):
    @unittest.skipUnless(hasattr(sys, 'get_int_max_str_digits'), 'configurable integer limit')
    def test_parser_reads_its_own_output_at_minimum_host_limit(self):
        result = subprocess.run(
            [sys.executable, '-c',
             'from scalar import decimal_int, decimal_text\n'
             'for n in (10**639, 10**640, -(10**700), 10**5000):\n'
             '    assert decimal_int(decimal_text(n)) == n'],
            cwd=Path(__file__).resolve().parents[1],
            env={**os.environ, 'PYTHONINTMAXSTRDIGITS': '640'},
            capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
