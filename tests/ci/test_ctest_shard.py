"""The Linux shards together run every registered test once, whatever the seconds file says."""
import json
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools/ci'))
import ctest_retry  # noqa: E402
import ctest_shard  # noqa: E402
import reuse_ci  # noqa: E402


class Shards(unittest.TestCase):
    def test_every_test_runs_in_exactly_one_shard(self):
        programs = {f'test{i}': [f'program{i % 7}'] if i % 5 else [] for i in range(60)}
        for seconds in ({}, {'test3': 90, 'gone': 400}, {name: i for i, name in enumerate(programs)}):
            for count in (1, 4, 9):
                with self.subTest(seconds=len(seconds), count=count):
                    shards = ctest_shard.split(programs, seconds, count)
                    self.assertEqual(sorted(name for shard in shards for name in shard['tests']), sorted(programs))
                    self.assertEqual(shards, ctest_shard.split(dict(reversed(programs.items())), seconds, count))
                    for shard in shards:
                        self.assertEqual(shard['programs'], {p for name in shard['tests'] for p in programs[name]})

    def test_commands_name_the_programs_to_build(self):
        with tempfile.TemporaryDirectory(prefix='pg-shard-') as tmp:
            build = Path(tmp)
            (build / 'CTestTestfile.cmake').write_text(
                f'add_test([=[x11]=] "/usr/bin/xvfb-run" "-s" "-screen 0 \\"x\\"" "{build}/test_x11" "{build}/fixture.json")\n'
                'set_tests_properties([=[x11]=] PROPERTIES  TIMEOUT "60")\nsubdirs("sub")\n')
            (build / 'sub').mkdir()
            (build / 'sub/CTestTestfile.cmake').write_text(f'add_test(script "/usr/bin/python3" "/src/check.py")\nadd_test(lost "{build}/gone")\n')
            commands = ctest_shard.registered_commands(build)
            self.assertEqual(commands['x11'][1:3], ['-s', '-screen 0 "x"'])
            self.assertEqual(ctest_shard.test_programs(['x11', 'script'], commands, build, {'test_x11': 'LINK', 'other': 'phony'}),
                             {'x11': ['test_x11'], 'script': []})
            for unknown in ('lost', 'unregistered'):
                with self.subTest(unknown=unknown), self.assertRaises(SystemExit):
                    ctest_shard.test_programs([unknown], commands, build, {'test_x11': 'LINK'})

    def test_every_shard_builds_the_apps_own_programs(self):
        link = 'CXX_EXECUTABLE_LINKER__{}_Debug'.format
        targets = {name: link(name) for name in ('putgd', 'putgd-ui', 'putgd-s3-worker', 'test_x11', 'bench_ocr_method',
                                                 'putgd-bench-theme-switch', 'putgd-ui-catalog', 'putgd-preview-walkthrough',
                                                 'putgd-title-window-fixture')}
        targets |= {'putgd-tool': 'phony', 'libputgd_ui.a': 'CXX_STATIC_LIBRARY_LINKER__putgd_ui_Debug'}
        self.assertEqual(ctest_shard.app_programs(targets), {'putgd', 'putgd-ui', 'putgd-s3-worker'})
        with self.assertRaises(SystemExit):
            ctest_shard.app_programs({'test_x11': link('test_x11')})

    def test_a_new_contract_needs_no_list_of_build_targets(self):
        with tempfile.TemporaryDirectory(prefix='pg-shard-') as tmp:
            build = Path(tmp)
            (build / 'CTestTestfile.cmake').write_text(
                f'add_test(new_contract "{build}/test_new")\nadd_test(other "{build}/test_other")\n')
            (build / 'seconds.json').write_text('{}')
            args = ['--build', tmp, '--shard', '1/1', '--seconds', str(build / 'seconds.json'), '--output', tmp]
            targets = {name: 'CXX_EXECUTABLE_LINKER' for name in ('putgd', 'putgd-ui', 'test_new', 'test_other')}
            ctest = ['--preset', 'clang-asan', '-LE', '^asan-scroll-[1-5]$']
            with patch.object(ctest_shard, 'build_targets', return_value=targets), \
                    patch.object(ctest_shard.subprocess, 'check_output', return_value='{"tests":[{"name":"new_contract"}]}') as listing:
                for flags, expected in [([], ['putgd', 'putgd-ui', 'test_new']), (['--only-test-programs'], ['test_new'])]:
                    self.assertEqual(ctest_shard.main([*args, *flags, '--', *ctest]), 0)
                    listing.assert_called_with(['ctest', *ctest, '--show-only=json-v1'], text=True)
                    self.assertEqual((build / 'targets.txt').read_text().splitlines(), expected)
                    self.assertEqual((build / 'tests.txt').read_text().splitlines(), ['new_contract'])

    def test_the_workflow_runs_every_shard_the_nightly_requires(self):
        linux = (ROOT / '.github/workflows/ci.yml').read_text().split('\n  linux:\n', 1)[1].split('\n  sanitizers:\n', 1)[0]
        parts = re.search(r'^ +part: \[(.+)\]$', linux, re.M)[1].split(', ')
        releases = re.findall(r"'([\d.]+)'", re.search(r'^ +distribution: \[(.+)\]$', linux, re.M)[1])
        self.assertEqual(parts, ['build', *(str(i) for i in range(1, len(parts)))])
        self.assertIn(f"--shard '${{{{ matrix.part }}}}/{len(parts) - 1}'", linux)
        self.assertEqual(reuse_ci.LINUX_JOBS, {f'linux ({release}, {part})' for release in releases for part in parts})

    def test_a_selected_test_ctest_does_not_report_fails(self):
        with tempfile.TemporaryDirectory(prefix='pg-shard-') as tmp:
            tmp = Path(tmp)
            (tmp / 'tests.txt').write_text('one\ntwo\n')

            # `two` never appears in the first report. Test `one` may fail there and pass its retry.
            for label, status in (('unit', 'run'), ('integration', 'run'), ('integration', 'fail')):
                calls = []

                def run(args, junit, selection=None):
                    calls.append(selection)
                    junit.write_text(f'<testsuite><testcase name="one" status="{"run" if len(calls) > 1 else status}"/></testsuite>')
                    return int(status == 'fail' and len(calls) == 1), 1, ['ctest']

                with self.subTest(label=label, status=status), \
                        patch.object(ctest_retry, 'registered', return_value={'one': [label], 'two': [label]}), \
                        patch.object(ctest_retry, 'run_ctest', run):
                    self.assertEqual(ctest_retry.main(['--ledger', str(tmp / 'ledger.json'), '--junit', str(tmp / 'first.xml'),
                                                       '--tests', str(tmp / 'tests.txt')]), 1)
                    self.assertEqual(calls, [['one', 'two']] + [['one']] * (status == 'fail'))
                    ledger = json.loads((tmp / 'ledger.json').read_text())
                    self.assertEqual(ledger['summary']['failed'], ['two'])


if __name__ == '__main__':
    unittest.main()
