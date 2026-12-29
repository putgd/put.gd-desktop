"""The daily verdict covers the full CTest preset and every failed attempt."""
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/ci'))
import flake_ledger


class SanitizerReports(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.preset = self.report('build', 'preset.json', {'tests': [{'name': 'one'}, {'name': 'two'}]})
        self.first = self.shard(1, 'one')
        self.second = self.shard(2, 'two')

    def report(self, part, name, value):
        path = self.root / f'ctest-clang-asan-all-{part}/clang-asan' / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(value))
        return path

    def shard(self, part, name, outcome='passed', report=None, unexplained=False):
        return self.report(part, 'flake-ledger.json', {
            'schemaVersion': 1, 'summary': {'unexplainedCtestFailure': unexplained},
            'tests': {name: {'outcome': outcome, 'attempts': [{'sanitizer': report or []}]}},
        })

    def test_complete_disjoint_reports(self):
        self.assertEqual(flake_ledger.shard_failures(self.root, 2), [])
        self.shard(2, 'two', 'passed_on_retry')
        self.assertEqual(flake_ledger.shard_failures(self.root, 2), [])

    def test_skipped_matrix_alerts_once_even_when_no_reports_exist(self):
        summary = self.root / 'summary.md'
        env = dict(GITHUB_REPOSITORY='example/test', GITHUB_RUN_ID='42', GITHUB_TOKEN='fixture')
        with patch.dict(flake_ledger.os.environ, env, clear=True), patch.object(flake_ledger, 'GitHub') as github:
            call = github.return_value.call
            call.side_effect = [{'items': [{'title': 'daily', 'number': 7, 'html_url': 'example'}]}, {}]
            result = flake_ledger.main(['failures', str(self.root / 'absent'), '--shards', '5',
                                        '--suite-result', 'skipped', '--job', 'suite', '--title', 'daily',
                                        '--output', str(summary)])
        self.assertEqual(result, 1)
        self.assertEqual(call.call_count, 2)
        self.assertEqual(call.call_args.args[:2], ('POST', '/repos/example/test/issues/7/comments'))
        comment = call.call_args.args[2]['body']
        self.assertIn('The sanitizer suite did not start', comment)
        self.assertIn('actions/runs/42/attempts/1', comment)
        self.assertNotIn('ledger', comment)
        self.assertIn(comment, summary.read_text())

    def test_missing_or_invalid_artifact_blocks_success(self):
        for path in (self.first, self.second, self.preset):
            with self.subTest(path=path):
                data = path.read_bytes()
                path.unlink()
                self.assertTrue(flake_ledger.shard_failures(self.root, 2))
                for invalid in ('{}', 'null', '[]', '{'):
                    path.write_text(invalid)
                    self.assertTrue(flake_ledger.shard_failures(self.root, 2))
                path.write_bytes(data)

    def test_a_name_without_a_result_does_not_count_as_coverage(self):
        self.shard(2, 'two', 'unknown')
        self.assertTrue(flake_ledger.shard_failures(self.root, 2))
        ledger = json.loads(self.shard(2, 'two').read_text())
        ledger['tests']['two']['attempts'] = []
        self.second.write_text(json.dumps(ledger))
        self.assertTrue(flake_ledger.shard_failures(self.root, 2))

    def test_duplicate_missing_and_unexpected_tests_block_success(self):
        self.shard(2, 'one')
        self.assertEqual({name for name, _, _ in flake_ledger.shard_failures(self.root, 2)}, {'one', 'two'})
        self.shard(2, 'extra')
        self.assertEqual({name for name, _, _ in flake_ledger.shard_failures(self.root, 2)}, {'extra', 'two'})

    def test_one_report_keeps_failures_from_both_shards_and_hidden_sanitizer_errors(self):
        self.shard(1, 'one', 'failed', unexplained=True)
        self.shard(2, 'two', 'passed_on_retry', ['runtime error: fixture'])
        with patch.object(flake_ledger, 'failures', return_value=1) as report:
            result = flake_ledger.main(['failures', str(self.root), '--shards', '2', '--job', 'daily', '--title', 'test'])
        self.assertEqual(result, 1)
        report.assert_called_once()
        failures = report.call_args.kwargs['found']
        self.assertCountEqual([name for name, _, _ in failures], ['one', None, 'two'])
        self.assertIn(('two', 'sanitizer report, then passed its retry', ['runtime error: fixture']), failures)
