"""Run one CTest selection once, streaming failed tests to the job log."""
import argparse
import json
from pathlib import Path
import re
import subprocess
from xml.etree import ElementTree


def registered(args, cwd=None):
    listing = subprocess.check_output(['ctest', *args, '--show-only=json-v1'], cwd=cwd)
    return {test['name']: next((p['value'] for p in test.get('properties', []) if p['name'] == 'LABELS'), [])
            for test in json.loads(listing)['tests']}


def check_coverage(expected, reports):
    seen = set()
    for path in reports:
        cases = ElementTree.parse(path).findall('.//testcase')
        if not cases:
            raise SystemExit(f'No tests reported in {path}')
        for case in cases:
            name = case.attrib['name']
            if name in seen:
                raise SystemExit(f'{name} reported more than once')
            seen.add(name)
    missing = set(expected) - seen
    extra = seen - set(expected)
    if missing or extra or len(expected) != len(seen):
        raise SystemExit(f'CTest coverage mismatch: missing {sorted(missing)}, unexpected {sorted(extra)}, '
                         f'{len(expected)} expected, {len(seen)} reported')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--junit', required=True, type=Path)
    parser.add_argument('--tests', type=Path)
    parser.add_argument('args', nargs=argparse.REMAINDER)
    options = parser.parse_args()
    args = options.args[1:] if options.args[:1] == ['--'] else options.args
    if options.tests:
        expected = options.tests.read_text().splitlines()
        if not expected or not all(expected):
            raise SystemExit(f'Empty test selection in {options.tests}')
        args += ['-R', '^(' + '|'.join(map(re.escape, expected)) + ')$']
    else:
        expected = registered(args)
    result = subprocess.run(['ctest', *args, '--output-on-failure',
                             '--output-junit', str(options.junit)])
    if result.returncode:
        raise SystemExit(result.returncode)
    check_coverage(expected, [options.junit])


if __name__ == '__main__':
    main()
