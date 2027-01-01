"""Check the source tree against the project include rules."""
from pathlib import Path
import subprocess
import sys
import unittest


class SourceLayers(unittest.TestCase):
    def test_includes(self):
        checker = Path(__file__).resolve().parents[2] / 'tools/ci/check_layers.py'
        result = subprocess.run([sys.executable, checker], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr or result.stdout)


if __name__ == '__main__':
    unittest.main()
