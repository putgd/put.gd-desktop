"""Run the complete lab and surface inventories from the staged pin."""
import io
import json
from pathlib import Path
import sys
import tempfile
import textwrap
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from tools.ci import contracts, harness_tree  # noqa: E402


class LabPin(unittest.TestCase):
    def setUp(self):
        self.checkout = self.enterContext(patch.object(harness_tree.harness, 'checkout'))
        self.stage = self.enterContext(patch.object(harness_tree, 'prepare'))
        self.run_group = self.enterContext(patch.object(contracts, 'run_group', return_value=7))
        inventory = (contracts.ROOT / 'tests/ci/lab-suites.txt').read_text().splitlines()
        self.assertTrue(inventory)
        self.suites = self.enterContext(patch.object(contracts, 'suites', return_value=inventory))

    def test_default_uses_a_temporary_pin_and_propagates_errors(self):
        with patch.object(sys, 'argv', ['contracts.py', 'lab']), self.assertRaises(SystemExit) as stop:
            contracts.main()
        self.assertEqual(stop.exception.code, 7)
        pin, tree = self.stage.call_args.args
        self.checkout.assert_called_once_with(pin)
        self.stage.assert_called_once_with(pin, tree, contracts=True)
        self.run_group.assert_called_once_with('lab', contracts.ROOT / 'build/contracts', tree)
        self.assertNotEqual(tree, contracts.ROOT)
        self.assertFalse(tree.parent.exists())

    def test_missing_proof_suite_blocks_an_explicit_pin_without_fetching(self):
        self.suites.return_value.remove('tests/desktop/test_map_suite_proof.py')
        with self.assertRaisesRegex(ValueError, 'pinned lab suites'):
            contracts.run_pinned('lab', Path('output'), Path('pin'))
        self.checkout.assert_not_called()
        self.run_group.assert_not_called()


class SurfacePin(unittest.TestCase):
    def setUp(self):
        self.inventory = (contracts.ROOT / 'tests/ci/surface-suites.txt').read_text().splitlines()
        self.files = self.inventory.copy()
        self.enterContext(patch.object(harness_tree, 'prepare', side_effect=self.stage))
        self.run_group = self.enterContext(patch.object(contracts, 'run_group', return_value=7))
        self.output = Path(self.enterContext(tempfile.TemporaryDirectory()))

    def stage(self, pin, tree, *, contracts):
        self.assertTrue(contracts)
        (tree / 'tests/desktop').mkdir(parents=True)
        for name in self.files:
            (tree / name).touch()

    def test_every_suite_of_the_inventory_runs_and_reports(self):
        def run_group(group, output, tree, report, **extra):
            self.assertEqual((group, output, report), ('surface', self.output, self.output / 'surface-tests'))
            self.assertCountEqual(contracts.suites(group, tree), self.inventory)
            self.assertEqual(extra, {'PUTGD_MAP_HARNESS': 'pin'})
            return 7
        self.run_group.side_effect = run_group
        self.assertEqual(contracts.run_pinned('surface', self.output, Path('pin')), 7)
        self.run_group.assert_called_once()

    def test_missing_or_extra_suite_blocks_the_run(self):
        for missing in ('test_surface_editor_input.py', 'test_surface_inflight.py'):
            with self.subTest(missing=missing):
                self.files = self.inventory.copy()
                self.files.remove('tests/desktop/' + missing)
                with self.assertRaisesRegex(ValueError, 'pinned surface suites'):
                    contracts.run_pinned('surface', self.output, Path('pin'))
        self.files = [*self.inventory, 'tests/desktop/test_surface_extra.py']
        with self.assertRaisesRegex(ValueError, 'pinned surface suites'):
            contracts.run_pinned('surface', Path('output'), Path('pin'))
        self.run_group.assert_not_called()


class RunGroup(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        folder = self.root / 'tests/desktop'
        folder.mkdir(parents=True)
        # The last suite is the largest, so it starts first.
        for name, text in (('a', ''), ('b', "if __name__ == '__main__':\n    pass\n"), ('c', '#' * 99)):
            (folder / f'test_surface_{name}.py').write_text(text)

    def test_the_report_keeps_the_suite_order_and_the_first_failure(self):
        codes = {'a': 0, 'b': 3, 'c': 4}

        def run_suite(command, root, extra):
            self.assertEqual(extra, {'PUTGD_MAP_HARNESS': 'pin'})
            return {'command': command[1:], 'exitCode': codes[command[-1][-4]], 'seconds': 1}, 'words\n'
        with patch.object(contracts, 'run_suite', side_effect=run_suite):
            self.assertEqual(contracts.run_group('surface', self.root, self.root, PUTGD_MAP_HARNESS='pin'), 3)
        report = json.loads((self.root / 'surface-contracts.json').read_text())
        self.assertEqual([suite['command'][-1][-4] for suite in report['suites']], ['a', 'b', 'c'])

    def test_named_tests_each_run_in_their_own_process(self):
        commands = []

        def run_suite(command, root, extra):
            commands.append(command)
            return {'command': command[1:], 'exitCode': 0, 'seconds': 1}, ''
        with patch.object(contracts, 'run_suite', side_effect=run_suite):
            self.assertEqual(contracts.run_tests(
                'some', ['tests/desktop/test_surface_a.py::One', 'tests/desktop/test_surface_a.py::Two::test_x[1]',
                         'tests/desktop/test_surface_[bc].py'], self.root, self.root), 0)
        self.assertCountEqual([command[-1] for command in commands], [
            'tests/desktop/test_surface_a.py::One', 'tests/desktop/test_surface_a.py::Two::test_x[1]',
            'tests/desktop/test_surface_b.py', 'tests/desktop/test_surface_c.py'])
        self.assertEqual(len({command[-2] for command in commands}), 4, 'two processes write the same report')
        for command in commands:
            self.assertIn('pytest', command)
            self.assertNotIn('-n', command)
        for wrong in ('tests/desktop/test_gone_*.py', 'tests/desktop/test_gone.py::Case', 'tests/desktop', '', '::Case'):
            with self.subTest(wrong), self.assertRaisesRegex(ValueError, 'No test file matches'):
                contracts.run_tests('some', [wrong], self.root, self.root)

    def test_a_long_suite_is_dealt_out_and_every_test_runs_once(self):
        suite = 'tests/desktop/test_surface_a.py'
        (self.root / 'pytest.ini').write_text('[pytest]\n')
        # What only pytest knows about: parameters, a class, and tests that no `def test_` in the file shows.
        (self.root / suite).write_text(textwrap.dedent("""
            import pathlib, unittest, pytest
            def ran(name):
                with pathlib.Path('ran.txt').open('a') as out:
                    out.write(name + '\\n')
            @pytest.mark.parametrize('n', ['1', 'two words', '3.5'])
            def test_parameters(n):
                ran(n)
            class Case(unittest.TestCase):
                def test_in_a_class(self):
                    ran('class')
            test_made = lambda: ran('made')
            def test_fails():
                ran('fails')
                assert False
        """))
        with patch.dict(contracts.PARTS, {suite: 4}, clear=True), patch.object(contracts, 'suites', return_value=[suite]), \
                patch.object(sys, 'stderr', io.StringIO()) as errors:
            self.assertEqual(contracts.run_group('lab', self.root, self.root), 1)
        self.assertCountEqual((self.root / 'ran.txt').read_text().splitlines(),
                              ['1', 'two words', '3.5', 'class', 'made', 'fails'])
        self.assertRegex(errors.getvalue(), r'(?m)^Failed: tests/desktop/test_surface_a\.py \(part \d of 4\)$')
        self.assertEqual(len(json.loads((self.root / 'lab-contracts.json').read_text())['suites']), 4)

    def test_a_suite_whose_tests_cannot_be_listed_runs_whole(self):
        suite = 'tests/desktop/test_surface_a.py'
        for code, text in ((2, f'{suite}::test_a\n1 error in 0.1s\n'), (0, f'{suite}::test_a\n2 tests collected in 0.1s\n')):
            with self.subTest(text), patch.dict(contracts.PARTS, {suite: 4}, clear=True), \
                    patch.object(contracts, 'run_suite', return_value=({'exitCode': code}, text)):
                self.assertEqual(contracts.suite_commands(suite, self.root),
                                 [(suite, contracts.suite_command(suite, self.root))])

    def test_the_dealt_out_suites_exist(self):
        inventory = (contracts.ROOT / 'tests/ci/lab-suites.txt').read_text().splitlines()
        self.assertLessEqual(set(contracts.PARTS), set(inventory))

    def test_only_named_tests_take_names_and_a_root(self):
        for wrong in (['release', 'extra'], ['release', '--name', 'some'], ['release', '--root', '/'],
                      ['tests', '--name', 'some'], ['tests', 'tests/ci/test_lab_pin.py']):
            with self.subTest(wrong), patch.object(sys, 'argv', ['contracts.py', *wrong]), \
                    patch.object(sys, 'stderr'), self.assertRaises(SystemExit) as stop:
                contracts.main()
            self.assertEqual(stop.exception.code, 2)

    def test_no_job_shares_a_suite_between_pytest_workers(self):
        # pytest-xdist runs some tests outside the main thread, where they can't set a signal (#4156).
        for path in sorted((contracts.ROOT / '.github').rglob('*.yml')):
            self.assertNotRegex(path.read_text(), r'xdist|pytest[^\n]* -n ', path.name)

    def test_a_reported_suite_always_runs_under_pytest(self):
        script = 'tests/desktop/test_surface_b.py'
        self.assertNotIn('pytest', contracts.suite_command(script, self.root))
        command = contracts.suite_command(script, self.root, Path('/reports'))
        self.assertIn('pytest', command)
        self.assertIn('--junitxml=/reports/test_surface_b.xml', command)
