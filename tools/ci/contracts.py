#!/usr/bin/env python3
"""Run one group of hosted Python contract suites and retain a structured report.

Every suite in a group runs even after an earlier failure, one per processor at a time. The tests
inside a suite run one after another, unless PARTS deals them out: some have only seconds to finish, and
some search all processes for one that another test of the same suite starts too. The report records each command and exit code
in suite order; the process exits with the first failing code.

`contracts.py tests TEST... --name NAME` does the same for the named test files, pytest node ids or
quoted patterns, below --root. Side by side always means one process per suite: threads or worker
processes that share a suite's tests would run some of them outside the main thread, where a test
can't set a signal.

For lab and surface, --harness points to a clean checkout of the map's pin.
Omitting --harness for lab checks out the pin in a temporary directory.
No suite can reach the desktop of whoever runs this (tests/__init__.py).
"""
import argparse
import ast
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from tests import without_desktop  # noqa: E402

SURFACE = ('tests/desktop/test_surface*.py', 'tests/desktop/test_review_adversarial.py')
GROUPS = {
    'release': {
        'globs': ('tests/ci/test_*.py', 'tests/releases/test_*.py', 'tests/unit/test_*.py'),
        'scope': 'Release, packaging and CI tool contracts; no package build or publication',
    },
    'proton': {
        'globs': ('tools/proton/test_crypto_source.py', 'tools/proton/test_redistribution.py'),
        'scope': 'Proton helper source and redistribution contracts; the runtime is provisioned by build jobs',
    },
    'lab': {
        'globs': ('tests/desktop/test_*.py', 'tests/maintenance/test_*.py'),
        'exclude': SURFACE,
        'scope': 'Host protocol and storage safety contracts only; no graphical desktop acceptance',
    },
    'surface': {
        'globs': SURFACE,
        'scope': 'Surface driver, map, fixture, redact and recipe contracts; no graphical desktop acceptance',
    },
}
# Suites that take minutes, and the number of processes their tests are dealt out to.
PARTS = {'tests/desktop/test_map_suite_proton.py': 12}


def suites(group, root=ROOT):
    excluded = {path for pattern in GROUPS[group].get('exclude', ())
                for path in root.glob(pattern)}
    found = sorted({path.relative_to(root).as_posix() for pattern in GROUPS[group]['globs']
                    for path in root.glob(pattern) if path.is_file() and path not in excluded})
    if not found:
        raise ValueError('Contract group has no suites: ' + group)
    return found


def is_script(suite, root=ROOT):
    """True when the file runs its own tests: it has an `if __name__ == '__main__'` entry point."""
    tree = ast.parse((root / suite).read_text(), suite)
    return any(isinstance(node, ast.If) and isinstance(node.test, ast.Compare)
               and isinstance(node.test.left, ast.Name) and node.test.left.id == '__name__'
               for node in tree.body)


def suite_command(suite, root=ROOT, report=None):
    """A script-style suite runs as a script. Any other suite is written for a test runner and
    runs under pytest, which exits 5 when it collects no test, so a suite cannot pass unrun.
    Python 3.12's unittest.main() exits 5 the same way. With report, every suite runs under
    pytest and writes its JUnit report into that folder."""
    if report is None and is_script(suite, root):
        return [sys.executable, suite]
    path, _, node = suite.partition('::')
    name = Path(path).stem + (re.sub(r'\W+', '-', '-' + node) if node else '')
    junit = [f'--junitxml={report / name}.xml'] if report else []
    return [sys.executable, '-m', 'pytest', '-q', '-p', 'no:cacheprovider', *junit, suite]


def suite_commands(suite, root=ROOT, report=None):
    """One command, or one per part for a suite in PARTS. Every test function is in exactly one part."""
    if report or suite not in PARTS:
        return [suite_command(suite, root, report)]
    body = ast.parse((root / suite).read_text(), suite).body
    if any(isinstance(node, ast.ClassDef) and (node.bases or node.name.startswith('Test')) for node in body):
        raise ValueError(f'{suite} has a test class, and only test functions are dealt out')
    tests = [f'{suite}::{node.name}' for node in body
             if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)) and node.name.startswith('test')]
    if not tests:
        raise ValueError(f'{suite} has no test function')
    return [[*suite_command(suite, root)[:-1], *tests[part::PARTS[suite]]]
            for part in range(min(PARTS[suite], len(tests)))]


def run_suite(command, root, extra):
    started = time.monotonic()
    with tempfile.TemporaryDirectory(prefix='putgd-tests-', ignore_cleanup_errors=True) as runtime:
        environment = without_desktop(os.environ, runtime)
        result = subprocess.run(command, cwd=root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, env=dict(environment, PYTHONDONTWRITEBYTECODE='1', **extra))
    seconds = round(time.monotonic() - started, 2)
    others = sum('::' in argument for argument in command[:-1])
    name = command[-1] + (f' and {others} more' if others else '')
    print(f"{'ok  ' if result.returncode == 0 else 'FAIL'} {name} ({seconds}s)", flush=True)
    return {'command': command[1:], 'exitCode': result.returncode, 'seconds': seconds}, result.stdout


def run_group(group, output, root=ROOT, report=None, **extra):
    """Run every suite of the group; extra holds more environment variables for them."""
    return run_suites(group, suites(group, root), GROUPS[group]['scope'], output, root, report, **extra)


def run_suites(name, found, scope, output, root, report, **extra):
    commands = [command for suite in found for command in suite_commands(suite, root, report)]
    with ThreadPoolExecutor(os.cpu_count()) as pool:
        # The largest files first, so a long suite doesn't start last and run on alone.
        running = {command[-1]: pool.submit(run_suite, command, root, extra)
                   for command in sorted(commands, key=lambda c: -(root / c[-1].partition('::')[0]).stat().st_size)}
    done = [running[command[-1]].result() for command in commands]
    results = [result for result, _ in done]
    log = ['$ python3 ' + ' '.join(result['command']) + '\n' + text for result, text in done]
    (output / (name + '-contracts.log')).write_text('\n'.join(log))
    (output / (name + '-contracts.json')).write_text(json.dumps(
        {'suites': results, 'scope': scope}, indent=2) + '\n')
    failures = [(result, text) for result, text in zip(results, log) if result['exitCode']]
    # The job log names each failing case and its traceback, not only the suite.
    for _, text in failures:
        print(text, file=sys.stderr, flush=True)
    for failure, _ in failures:
        print('Failed: ' + failure['command'][-1], file=sys.stderr)
    return failures[0][0]['exitCode'] if failures else 0


def run_tests(name, wanted, output, root):
    """Run the wanted test files, node ids or patterns, each in its own pytest process."""
    found = []
    for test in wanted:
        path, node, _ = test.partition('::')
        matches = [root / path] if node else sorted(root.glob(path)) if path else []
        if not matches or not all(match.is_file() for match in matches):
            raise ValueError(f'No test file matches {test!r}')
        found += [test] if node else [match.relative_to(root).as_posix() for match in matches]
    report = output.resolve() / (name + '-tests')
    report.mkdir(parents=True, exist_ok=True)
    return run_suites(name, found, 'The named tests, each file in its own process', output, root, report)


def run_evidence(output):
    """Replay the saved source114 live-S3 numeric evidence; not a fresh cloud run."""
    command = [sys.executable, 'docs/evidence/live-s3-memory/source114/replay.py',
               '--manifest', 'docs/evidence/live-s3-memory/source114/manifest.json', '--require-target']
    result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True)
    (output / 'live-s3-evidence-replay.log').write_text(result.stdout + result.stderr)
    (output / 'live-s3-evidence-replay.json').write_text(json.dumps({
        'command': command[1:], 'exitCode': result.returncode,
        'scope': 'Saved numeric evidence replay only; no fresh desktop or cloud acceptance',
        'result': json.loads(result.stdout) if result.returncode == 0 else None
    }, indent=2) + '\n')
    print(result.stdout, end='')
    print(result.stderr, end='', file=sys.stderr)
    return result.returncode


def check_inventory(group, files):
    inventory = f'tests/ci/{group}-suites.txt'
    expected = (ROOT / inventory).read_text().splitlines()
    if not files or files != expected:
        raise ValueError(f'The pinned {group} suites differ from {inventory}')


def run_pinned(group, output, pin):
    from tools.ci.harness_tree import harness, prepare

    with tempfile.TemporaryDirectory(prefix='pg-') as folder:
        if pin is None:
            pin = Path(folder) / 'pin'
            harness.checkout(pin)
        tree = Path(folder) / 'suite'
        prepare(pin, tree, contracts=True)
        if group == 'lab':
            check_inventory(group, [p for p in suites(group, tree) if p.startswith('tests/desktop/')])
            return run_group(group, output, tree)
        check_inventory(group, [path.relative_to(tree).as_posix() for pattern in SURFACE
                                for path in sorted(tree.glob(pattern)) if path.is_file()])
        report = output.resolve() / 'surface-tests'
        report.mkdir(parents=True, exist_ok=True)
        return run_group(group, output, tree, report, PUTGD_MAP_HARNESS=str(pin))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('group', choices=(*GROUPS, 'evidence', 'tests'))
    parser.add_argument('tests', nargs='*', metavar='TEST')
    parser.add_argument('--name')
    parser.add_argument('--root', type=Path)
    parser.add_argument('--harness', type=Path)
    parser.add_argument('--output', type=Path, default=ROOT / 'build/contracts')
    args = parser.parse_args()
    if args.harness is not None and args.group not in ('lab', 'surface'):
        parser.error('--harness only applies to lab and surface')
    if args.group == 'surface' and args.harness is None:
        parser.error('surface requires --harness')
    if args.group == 'tests' and not (args.name and args.tests):
        parser.error('tests requires --name and at least one TEST')
    if args.group != 'tests' and (args.name or args.tests or args.root):
        parser.error('only tests takes TEST, --name and --root')
    args.output.mkdir(parents=True, exist_ok=True)
    if args.group == 'tests':
        raise SystemExit(run_tests(args.name, args.tests, args.output, (args.root or ROOT).resolve()))
    if args.group in ('lab', 'surface'):
        raise SystemExit(run_pinned(args.group, args.output, args.harness.absolute() if args.harness else None))
    if args.group == 'evidence':
        raise SystemExit(run_evidence(args.output))
    raise SystemExit(run_group(args.group, args.output))


if __name__ == '__main__':
    main()
