"""Nightly full-suite sanitizer report parsing, escaping and issue lifecycle."""
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from xml.sax.saxutils import escape

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('sanitizer_report', ROOT / 'tools/ci/sanitizer_report.py')
report = importlib.util.module_from_spec(spec)
spec.loader.exec_module(report)


def write_reports(root, expected, shard_cases):
    build = root / 'ctest-clang-asan-all-build/clang-asan'
    build.mkdir(parents=True)
    (build / 'preset.json').write_text(json.dumps({'tests': [{'name': name} for name in expected]}))
    for index, cases in enumerate(shard_cases, 1):
        shard = root / f'ctest-clang-asan-all-{index}/clang-asan'
        shard.mkdir(parents=True)
        entries = []
        for name, failed, output in cases:
            status = 'fail' if failed else 'run'
            failure = '<failure message="Failed"/>' if failed else ''
            entries.append(f'<testcase name="{escape(name)}" status="{status}">{failure}'
                           f'<system-out>{escape(output)}</system-out></testcase>')
        (shard / 'ctest-results.xml').write_text('<testsuite>' + ''.join(entries) + '</testsuite>')


class SanitizerReportTests(unittest.TestCase):
    def test_issue_lifecycle_and_incomplete_runs(self):
        url = 'https://github.com/putgd/put.gd-desktop/actions/runs/53234553928/attempts/1'
        sha = 'a' * 40
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            write_reports(root, ['alpha', 'pages_integration'], [
                [('alpha', False, 'PASS')],
                [('pages_integration', True,
                  'PASS   : ok()\n==3973==ERROR: AddressSanitizer: heap-use-after-free\n'
                  '    #0 PageService::repin\nSUMMARY: AddressSanitizer: heap-use-after-free\n')],
            ])
            failures, count, complete = report.collect_failures(root, 2, 'failure')
            self.assertEqual((len(failures), count, complete), (1, 2, False))
            created = report.plan_issue(failures, count, complete, url, sha, [])
            self.assertEqual((created['action'], created['labels']), ('create', ['area: tests']))
            self.assertIn('pages_integration', created['body'])
            self.assertIn('heap-use-after-free', created['body'])
            self.assertIn(url, created['body'])

            open_issue = [{'number': 4216, 'title': report.TITLE}]
            commented = report.plan_issue(failures, count, complete, url, sha, open_issue)
            self.assertEqual((commented['action'], commented['number']), ('comment', 4216))

            # An incomplete or skipped run must never close an open tracking issue.
            skipped, _, skipped_clean = report.collect_failures(root, 2, 'skipped')
            self.assertFalse(skipped_clean)
            self.assertEqual(report.plan_issue(skipped, 0, skipped_clean, url, sha, open_issue)['action'], 'comment')

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            write_reports(root, ['alpha', 'pages_integration'], [
                [('alpha', False, 'PASS')],
                [('pages_integration', False, 'PASS')],
            ])
            failures, count, complete = report.collect_failures(root, 2, 'success')
            self.assertEqual((failures, count, complete), ([], 2, True))
            self.assertEqual(report.plan_issue(failures, count, complete, url, sha, [])['action'], 'noop')
            closed = report.plan_issue(failures, count, complete, url, sha, open_issue)
            self.assertEqual((closed['action'], closed['number']), ('close', 4216))
            self.assertIn(url, closed['comment'])
            # Non-success suite_result never closes even if JUnit files look passing.
            red, _, red_clean = report.collect_failures(root, 2, 'failure')
            self.assertFalse(red_clean)
            self.assertEqual(report.plan_issue(red, count, red_clean, url, sha, open_issue)['action'], 'comment')

    def test_untrusted_output_cannot_break_fence_or_ping_mentions(self):
        untrusted = '==1==ERROR: AddressSanitizer: boom\n```\nhello @patrick-hudson and @putgd/devs\n' + 'x' * 500
        lines = report.extract_report_lines(untrusted)
        body = report.format_failure_report([('evil`test', 'failed @alice', lines)], 'https://example.invalid/run')
        self.assertIn('````text\n', body)
        self.assertNotIn('@patrick-hudson', body)
        self.assertNotIn('@putgd/devs', body)
        self.assertNotIn('@alice', body)
        self.assertLessEqual(len(body), report.MAX_BODY_CHARS + 500)


if __name__ == '__main__':
    unittest.main()
