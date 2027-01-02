"""Escaping and bounds for nightly sanitizer failure reports."""
import importlib.util
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('sanitizer_report', ROOT / 'tools/ci/sanitizer_report.py')
report = importlib.util.module_from_spec(spec)
spec.loader.exec_module(report)


class SanitizerReportEscaping(unittest.TestCase):
    def test_untrusted_output_is_escaped_and_bounded(self):
        noisy = 'PASS : ok\n==1==ERROR: AddressSanitizer: boom\n```\nping @alice and @org/team\n' + '\n'.join(f'line {i}' for i in range(30))
        block = report.safe_block(noisy)
        self.assertTrue(block.startswith('```text\n==1==ERROR: AddressSanitizer: boom\n'))
        self.assertEqual(block.count('```'), 2)
        self.assertNotIn('@alice', block)
        self.assertNotIn('@org/team', block)
        self.assertLessEqual(len(block.splitlines()), 17)
        body = report.failure_body([(f'test_{i}', block) for i in range(7)], 'https://example.invalid/run')
        self.assertIn('2 more failed test(s)', body)


if __name__ == '__main__':
    unittest.main()
