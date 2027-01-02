#!/usr/bin/env python3
"""Open or comment on the nightly ASan/UBSan tracking issue on failure, or close it when clean."""
import argparse
import json
from pathlib import Path
import re
import subprocess
from xml.etree import ElementTree

TITLE = 'Tests fail under ASan/UBSan in the nightly run of every test'
LABEL = 'area: tests'
MARKERS = ('ERROR: AddressSanitizer', 'ERROR: LeakSanitizer', 'ERROR: UndefinedBehaviorSanitizer', 'runtime error:')


def clean_text(text):
    text = re.sub(r'\x1b\[[0-9;?]*[ -/]*[@-~]', '', text or '')
    text = re.sub(r'[\x00-\x08\x0b-\x1f\x7f]', '', text).replace('\r', '')
    return re.sub(r'@(?=[A-Za-z0-9])', '@ ', text).replace('`', "'")


def safe_block(text):
    lines = [clean_text(raw.rstrip())[:240] for raw in (text or '').splitlines()]
    start = next((i for i, line in enumerate(lines) if any(marker in line for marker in MARKERS)), None)
    picked = lines[start:start + 15] if start is not None else [line for line in lines if line][:15]
    return '```text\n' + '\n'.join(picked) + '\n```' if picked else ''


def failed_tests(root):
    found = []
    for path in sorted(root.glob('ctest-clang-asan-all-*/clang-asan/ctest-results.xml')):
        try:
            cases = ElementTree.parse(path).findall('.//testcase')
        except (OSError, ElementTree.ParseError):
            continue
        for case in cases:
            if case.find('failure') is not None or case.find('error') is not None or case.get('status') == 'fail':
                name = clean_text(' '.join((case.get('name') or 'unknown').split()))
                found.append((name, safe_block(case.findtext('system-out') or '')))
    return found


def failure_body(tests, run_url):
    lines = [f'The nightly ASan/UBSan suite failed ([run]({run_url})).']
    if not tests:
        lines += ['', 'The suite failed without a failed test in the JUnit reports; see the run.']
    else:
        lines.append('')
        for name, block in tests[:5]:
            lines.append(f'- `{name}`')
            if block:
                lines.append(block)
        if len(tests) > 5:
            lines.append(f'- … and {len(tests) - 5} more failed test(s); see the run.')
    return '\n'.join(lines) + '\n'


def find_open_issue():
    out = subprocess.check_output(
        ['gh', 'issue', 'list', '--state', 'open', '--label', LABEL, '--limit', '100', '--json', 'number,title'],
        text=True,
    )
    issues = sorted(json.loads(out), key=lambda item: item['number'])
    return next((item['number'] for item in issues if item.get('title') == TITLE), None)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('reports', type=Path)
    parser.add_argument('--outcome', choices=('success', 'failure'), required=True)
    parser.add_argument('--run-url', required=True)
    parser.add_argument('--dry-run', action='store_true')
    args = parser.parse_args(argv)
    tests = failed_tests(args.reports)
    clean = args.outcome == 'success' and not tests
    close_comment = f'All nightly ASan/UBSan tests passed ([run]({args.run_url})). Closing.\n'
    if args.dry_run:
        if clean:
            print(f'DRY-RUN clean -> close open "{TITLE}":\n{close_comment}', end='')
        else:
            print(f'DRY-RUN failure -> open or comment on "{TITLE}":\n{failure_body(tests, args.run_url)}', end='')
        return 0
    number = find_open_issue()
    if clean:
        if number is not None:
            subprocess.run(['gh', 'issue', 'close', str(number), '--reason', 'completed', '--comment', close_comment],
                           check=True)
        return 0
    body = failure_body(tests, args.run_url)
    if number is not None:
        subprocess.run(['gh', 'issue', 'comment', str(number), '--body-file', '-'], input=body, text=True, check=True)
    else:
        subprocess.run(['gh', 'issue', 'create', '--title', TITLE, '--label', LABEL, '--body-file', '-'],
                       input=body, text=True, check=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
