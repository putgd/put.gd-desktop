#!/usr/bin/env python3
"""Split a configured build's CTest suite into shards and name what one shard must build.

  ctest_shard.py --build build/dev --shard 2/4 --seconds tools/ci/test-seconds.json --output DIR [-- --preset dev]

CTEST_ARGS after `--` choose the tests to split, such as a test preset; give
ctest_run.py the same ones. Without them it splits every registered test.

Every shard runs this on the same configured tree and makes the same split, so
together they run each registered test exactly once. It writes to DIR:

- tests.txt: this shard's tests, for `ctest_run.py --tests`;
- targets.txt: the ninja targets their commands name and all of the app's own programs, for
  `xargs cmake --build ... --target`. Ninja builds what those depend on. The app looks for its
  helpers beside the running program, so a test finds the same ones as in a full build without
  naming them. Any other program a test starts has to be a CMake dependency of that test's program;
- shard.json: the whole split, kept with the job's reports.

With --only-test-programs, targets.txt names just the programs in the selected
commands. Use it for contracts whose runtime helpers are CMake dependencies.
The planner also seeds CTest's cost data, so the longest tests start first.

SECONDS holds the measured seconds per test (`ctest_shard.py --record` writes it
from the JUnit reports of finished jobs). A test it doesn't name counts as the
median. A stale entry only makes the shards uneven: it never drops a test.
"""
import argparse
import json
from pathlib import Path
import re
import statistics
import subprocess
import sys
from xml.etree import ElementTree

# What linking one more test program costs a shard, in the same seconds: tests
# that share a program stay together unless that would unbalance the shards.
PROGRAM_SECONDS = 3


def shard_number(text):
    index, separator, count = text.partition('/')
    if not separator or not index.isdigit() or not count.isdigit() or not 1 <= int(index) <= int(count):
        raise argparse.ArgumentTypeError(f'{text!r} is not I/N with 1 <= I <= N')
    return int(index), int(count)


def build_targets(build):
    """{file or phony name ninja can build in this tree: the rule that makes it}."""
    output = subprocess.check_output(['ninja', '-C', str(build), '-t', 'targets', 'all'], text=True)
    return {name: rule.strip() for name, colon, rule in (line.rpartition(':') for line in output.splitlines()) if colon}


def app_programs(targets):
    """The programs put.gd consists of, not its benchmarks, preview tools and test fixtures."""
    programs = {name for name, rule in targets.items()
                if 'EXECUTABLE_LINKER' in rule and re.fullmatch(r'putgd(-[a-z0-9-]+)?', name)
                and not re.match(r'putgd-(bench-|ui-catalog$|preview-walkthrough$)|.*-fixture$', name)}
    if 'putgd' not in programs:
        raise SystemExit('This build makes no putgd program')
    return programs


ADD_TEST = re.compile(r'^\s*add_test\((?:\[=\[(.+?)\]=\]|"([^"]+)"|([^\s"]+)) (.*)\)$', re.M)
QUOTED = re.compile(r'"((?:[^"\\]|\\.)*)"')


def registered_commands(build):
    """{test name: [arguments]} as CMake wrote them. CTest's own listing leaves out a program that isn't built yet."""
    commands = {}
    for path in sorted(build.rglob('CTestTestfile.cmake')):
        for match in ADD_TEST.finditer(path.read_text()):
            commands[match[1] or match[2] or match[3]] = [re.sub(r'\\(.)', r'\1', text) for text in QUOTED.findall(match[4])]
    return commands


def test_programs(names, commands, build, known):
    """{test name: [ninja targets its command names]}."""
    roots = {str(build.absolute()) + '/', str(build.resolve()) + '/'}
    programs = {}
    for name in names:
        if name not in commands:
            raise SystemExit(f'No add_test() for {name} in {build}')
        inside = {argument[len(root):] for argument in commands[name] for root in roots if argument.startswith(root)}
        programs[name] = sorted(inside & known.keys())
        program = commands[name][0]
        if not programs[name] and any(program.startswith(root) for root in roots):
            raise SystemExit(f'{name} runs {program}, which nothing in this build makes')
    return programs


def split(programs, seconds, count):
    """[[test names]] per shard: longest first, each to the shard it leaves shortest."""
    default = statistics.median(seconds.values()) if seconds else 1
    order = sorted(programs, key=lambda name: (-seconds.get(name, default), name))
    shards = [{'load': 0.0, 'tests': [], 'programs': set()} for _ in range(count)]
    for name in order:
        def load_with(shard):
            return shard['load'] + seconds.get(name, default) + PROGRAM_SECONDS * len(set(programs[name]) - shard['programs'])
        best = min(shards, key=load_with)
        best['load'] = load_with(best)
        best['tests'].append(name)
        best['programs'].update(programs[name])
    return shards


def record(reports):
    """The seconds of each passed test, averaged over CTest JUnit reports."""
    runs = {}
    for path in reports:
        for case in ElementTree.parse(path).findall(".//testcase"):
            if case.get("status") == "run" and case.find("failure") is None and case.find("skipped") is None:
                runs.setdefault(case.attrib["name"], []).append(float(case.attrib["time"]))
    return {name: round(statistics.mean(values), 1) for name, values in sorted(runs.items())}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--seconds', required=True, type=Path)
    parser.add_argument('--record', nargs='+', type=Path, metavar="JUNIT", help='rewrite SECONDS from these ctest-results.xml files')
    parser.add_argument('--build', type=Path)
    parser.add_argument('--shard', type=shard_number, metavar='I/N')
    parser.add_argument('--output', type=Path)
    parser.add_argument('--only-test-programs', action='store_true',
                        help='rely on the selected targets to build the helpers they need')
    parser.add_argument('ctest_args', nargs='*', metavar='CTEST_ARGS')
    args = parser.parse_args(argv)
    if args.record:
        args.seconds.write_text(json.dumps(record(args.record), indent=1) + '\n')
        return 0
    if not (args.build and args.shard and args.output):
        parser.error('--build, --shard and --output are required')

    chosen = args.ctest_args or ['--test-dir', str(args.build)]
    listing = json.loads(subprocess.check_output(['ctest', *chosen, '--show-only=json-v1'], text=True))
    names = [test['name'] for test in listing['tests']]
    if not names:
        raise SystemExit(f'No test is registered in {args.build}')
    seconds = json.loads(args.seconds.read_text())
    targets = build_targets(args.build)
    programs = test_programs(names, registered_commands(args.build), args.build, targets)
    index, count = args.shard
    shards = split(programs, seconds, count)
    mine = shards[index - 1]
    if not mine['tests']:
        raise SystemExit(f'Shard {index} of {count} has no tests')
    args.output.mkdir(parents=True, exist_ok=True)
    (args.output / 'tests.txt').write_text(''.join(name + '\n' for name in mine['tests']))
    build = mine['programs'] if args.only_test_programs else mine['programs'] | app_programs(targets)
    (args.output / 'targets.txt').write_text(''.join(name + '\n' for name in sorted(build)))
    (args.output / 'shard.json').write_text(json.dumps({
        'shard': index, 'count': count, 'registered': len(programs),
        'unmeasured': sorted(set(programs) - set(seconds)),
        'shards': [{'seconds': round(shard['load'], 1), 'tests': shard['tests']} for shard in shards]}, indent=1) + '\n')
    # CTest's own format: name, runs, average seconds; then a line and last time's failures.
    costs = args.build / 'Testing/Temporary/CTestCostData.txt'
    costs.parent.mkdir(parents=True, exist_ok=True)
    costs.write_text(''.join(f'{name} 1 {seconds[name]}\n' for name in mine['tests'] if name in seconds) + '---\n')
    print(f'Shard {index} of {count}: {len(mine["tests"])} of {len(programs)} tests, {len(mine["programs"])} programs, '
          f'{mine["load"]:.0f} s; all shards: ' + ', '.join(f'{shard["load"]:.0f} s' for shard in shards))
    return 0


if __name__ == '__main__':
    sys.exit(main())
