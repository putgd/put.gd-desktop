#!/usr/bin/env python3
"""Verify the nightly full-suite sanitizer reports and keep one tracking issue current.

Reads the all-build preset test list and each shard's CTest JUnit report. Every expected
test must appear once and pass. On nightly runs (`--report-issue`), opens one tracking
issue on failure (or comments on the open one) with failed test names, the first report
lines and the run link, and closes it when the next complete run is clean.
"""
import argparse
import json
import os
from pathlib import Path
import re
import sys
from urllib.parse import quote
from xml.etree import ElementTree

ROOT = Path(__file__).resolve().parents[2]
TITLE = 'Tests fail under ASan/UBSan in the nightly run of every test'
LABEL = 'area: tests'
ISSUE_INTRO = (
    'The nightly run of every test under clang ASan/UBSan failed. '
    'Each failed run adds a comment here until the next complete clean run closes this issue.\n\n'
    'Fix the code, not the sanitizer: suppress only a report from inside a third-party library '
    '(Qt, GStreamer, the AWS SDK), with the reason beside the suppression.'
)

MAX_LINES_PER_TEST = 24
MAX_LINE_CHARS = 260
MAX_TESTS_WITH_OUTPUT = 20
MAX_BODY_CHARS = 30000

ANSI_ESCAPE = re.compile(r'\x1b\[[0-9;?]*[ -/]*[@-~]')
CONTROL_CHARS = re.compile(r'[\x00-\x08\x0b-\x1f\x7f]')
MENTION = re.compile(r'@(?=[A-Za-z0-9])')
REPORT_MARKERS = (
    'ERROR: AddressSanitizer',
    'ERROR: LeakSanitizer',
    'ERROR: UndefinedBehaviorSanitizer',
    'ERROR: ThreadSanitizer',
    'ERROR: MemorySanitizer',
    'runtime error:',
    'SUMMARY: AddressSanitizer',
    'SUMMARY: LeakSanitizer',
    'SUMMARY: UndefinedBehaviorSanitizer',
    'FAIL!  :',
    'FATAL! :',
    'QFATAL :',
)
SUMMARY_MARKERS = (
    'SUMMARY: AddressSanitizer:',
    'SUMMARY: LeakSanitizer:',
    'SUMMARY: UndefinedBehaviorSanitizer:',
    'SUMMARY: ThreadSanitizer:',
    'SUMMARY: MemorySanitizer:',
)


def sanitize_text(text, max_chars=MAX_LINE_CHARS):
    text = ANSI_ESCAPE.sub('', text or '')
    text = CONTROL_CHARS.sub('', text).replace('\r', '')
    text = MENTION.sub('@ ', text)
    if len(text) > max_chars:
        text = text[:max_chars - 1] + '…'
    return text


def sanitize_name(name):
    return sanitize_text(' '.join((name or '').split()).replace('`', "'"), max_chars=160)


def code_block(lines):
    content = '\n'.join(lines)
    longest = max((len(run) for run in re.findall(r'`+', content)), default=0)
    fence = '`' * max(3, longest + 1)
    return f'{fence}text\n{content}\n{fence}'


def extract_report_lines(system_out, failure_message=''):
    raw_lines = [sanitize_text(line.rstrip()) for line in (system_out or '').splitlines()]
    start = next((idx for idx, line in enumerate(raw_lines)
                  if any(marker in line for marker in REPORT_MARKERS)), None)
    if start is not None:
        selected = raw_lines[start:start + MAX_LINES_PER_TEST]
        summary = next((line for line in raw_lines[start + MAX_LINES_PER_TEST:]
                        if any(marker in line for marker in SUMMARY_MARKERS)), None)
        if summary and summary not in selected:
            selected = (selected[:MAX_LINES_PER_TEST - 1] if len(selected) >= MAX_LINES_PER_TEST else selected) + [summary]
    else:
        interesting = [line for line in raw_lines
                       if line and not line.startswith(('PASS   :', '*********', 'Config:'))]
        selected = (interesting or [line for line in raw_lines if line])[:MAX_LINES_PER_TEST]
    while selected and not selected[0]:
        selected.pop(0)
    while selected and not selected[-1]:
        selected.pop()
    if not selected and failure_message and failure_message.lower() != 'failed':
        selected = [sanitize_text(failure_message)]
    return selected


def collect_failures(root, shards, suite_result):
    """Return (failures, expected_count, complete) from downloaded shard artifacts."""
    if suite_result == 'skipped':
        return [(None, 'The sanitizer suite did not run (a prerequisite job failed or was skipped).', [])], 0, False
    failures = []
    expected = None
    preset_path = root / 'ctest-clang-asan-all-build/clang-asan/preset.json'
    try:
        preset = json.loads(preset_path.read_text(encoding='utf-8', errors='replace'))
        names = [test['name'] for test in preset['tests']]
        if not names:
            raise ValueError('empty test list')
        expected = names
    except (OSError, ValueError, KeyError, TypeError):
        failures.append((None, 'Missing or unreadable preset test list (all-build).', []))

    seen = set()
    duplicates = set()
    for index in range(1, shards + 1):
        report_path = root / f'ctest-clang-asan-all-{index}/clang-asan/ctest-results.xml'
        try:
            cases = ElementTree.parse(report_path).findall('.//testcase')
            if not cases:
                raise ValueError('no testcase elements')
        except (OSError, ElementTree.ParseError, ValueError):
            failures.append((None, f'Shard {index} has no readable JUnit report.', []))
            continue
        for case in cases:
            name = case.attrib.get('name', '').strip()
            if not name:
                failures.append((None, f'Shard {index} reported an unnamed test.', []))
                continue
            if name in seen:
                duplicates.add(name)
            seen.add(name)
            failure_el = case.find('failure')
            error_el = case.find('error')
            status = case.attrib.get('status', '')
            if failure_el is not None or error_el is not None or (status and status not in ('run', 'passed')):
                reason = (failure_el.attrib.get('message', '') if failure_el is not None else
                          error_el.attrib.get('message', '') if error_el is not None else status) or 'failed'
                output = '\n'.join(part for part in (case.findtext('system-out'), case.findtext('system-err')) if part)
                failures.append((name, sanitize_text(reason) or 'failed', extract_report_lines(output, reason)))

    for name in sorted(duplicates):
        failures.append((name, 'reported by more than one shard', []))
    if expected is not None:
        missing = sorted(set(expected) - seen)
        extra = sorted(seen - set(expected))
        if missing:
            listed = ', '.join(sanitize_name(name) for name in missing[:20])
            suffix = f' (+{len(missing) - 20} more)' if len(missing) > 20 else ''
            failures.append((None, f'{len(missing)} expected test(s) missing from shard reports: {listed}{suffix}', []))
        if extra:
            listed = ', '.join(sanitize_name(name) for name in extra[:20])
            suffix = f' (+{len(extra) - 20} more)' if len(extra) > 20 else ''
            failures.append((None, f'{len(extra)} unexpected test(s) in shard reports: {listed}{suffix}', []))
        if len(expected) != len(seen) and not missing and not extra and not duplicates:
            failures.append((None, f'Expected {len(expected)} tests, got {len(seen)}.', []))
    if suite_result != 'success' and not failures:
        failures.append((None, f'The sanitizer suite finished with status {suite_result!r}, with no test failure in the JUnit reports.', []))

    complete = suite_result == 'success' and not failures and expected is not None and len(expected) > 0
    return failures, (len(expected) if expected is not None else 0), complete


def format_failure_report(failures, run_url, commit=''):
    short_sha = sanitize_name(commit[:12]) if commit else ''
    commit_part = f' for `{short_sha}`' if short_sha else ''
    run_part = f' ([run]({run_url}))' if run_url else ''
    header = f'{len(failures)} failure(s) in the nightly ASan/UBSan run{commit_part}{run_part}.'
    footer = 'Check the workflow run for full logs (`ctest-clang-asan-all-*` artifacts, `LastTest.log`).'
    blocks = [header, '']
    total_len = len(header) + len(footer) + 4
    shown_outputs = 0
    omitted = 0
    for idx, (name, reason, lines) in enumerate(failures):
        bullet = f'- `{sanitize_name(name)}`: {sanitize_text(reason)}' if name else f'- {sanitize_text(reason)}'
        snippet = ''
        if lines and shown_outputs < MAX_TESTS_WITH_OUTPUT:
            candidate = '\n' + code_block(lines)
            if total_len + len(bullet) + len(candidate) + 2 <= MAX_BODY_CHARS:
                snippet = candidate
                shown_outputs += 1
        entry = bullet + snippet
        if total_len + len(entry) + 2 > MAX_BODY_CHARS:
            omitted = len(failures) - idx
            break
        blocks.append(entry)
        total_len += len(entry) + 2
    if omitted:
        blocks.append(f'- … {omitted} more failure(s) omitted; see the workflow run artifacts.')
    blocks += ['', footer]
    return '\n'.join(blocks) + '\n'


def format_clean_comment(total_expected, run_url, commit=''):
    short_sha = sanitize_name(commit[:12]) if commit else ''
    commit_part = f' for `{short_sha}`' if short_sha else ''
    run_part = f' ([run]({run_url}))' if run_url else ''
    return f'All {total_expected} tests in the nightly ASan/UBSan run passed{commit_part}{run_part}. Closing.\n'


def list_open_test_issues(api):
    pages = api.json('issues?state=open&labels=' + quote(LABEL, safe='') + '&per_page=100', paginate=True)
    return [issue for page in pages for issue in page if 'pull_request' not in issue]


def plan_issue(failures, total_expected, complete, run_url, commit, open_issues):
    """Decide whether to create, comment on, close or skip the sanitizer tracking issue."""
    ordered = sorted(open_issues, key=lambda issue: issue['number'])
    existing = next((issue for issue in ordered if issue.get('title') == TITLE), None)
    if failures or not complete:
        report = format_failure_report(failures, run_url, commit)
        if existing:
            return {'action': 'comment', 'title': TITLE, 'labels': [LABEL],
                    'number': existing['number'], 'failures': len(failures),
                    'reason': f'Comment on #{existing["number"]} ({len(failures)} failure(s)).',
                    'body': None, 'comment': report}
        return {'action': 'create', 'title': TITLE, 'labels': [LABEL],
                'number': None, 'failures': len(failures),
                'reason': f'Open tracking issue ({len(failures)} failure(s)).',
                'body': ISSUE_INTRO + '\n\n' + report, 'comment': None}
    if existing:
        comment = format_clean_comment(total_expected, run_url, commit)
        return {'action': 'close', 'title': TITLE, 'labels': [LABEL],
                'number': existing['number'], 'failures': 0,
                'reason': f'Close #{existing["number"]}: all {total_expected} tests passed.',
                'body': None, 'comment': comment}
    return {'action': 'noop', 'title': TITLE, 'labels': [LABEL],
            'number': None, 'failures': 0,
            'reason': f'All {total_expected} tests passed; no open tracking issue.',
            'body': None, 'comment': None}


def _github(repository):
    releases_dir = str(ROOT / 'tools/releases')
    if releases_dir not in sys.path:
        sys.path.insert(0, releases_dir)
    from github_api import GitHub
    return GitHub(repository)


def sync_issue(api, failures, total_expected, complete, run_url, commit, *, dry_run=False, open_issues=None):
    issues = list_open_test_issues(api) if open_issues is None else open_issues
    plan = plan_issue(failures, total_expected, complete, run_url, commit, issues)
    if not dry_run:
        if plan['action'] == 'create':
            created = api.json('issues', method='POST',
                               data={'title': plan['title'], 'body': plan['body'], 'labels': plan['labels']})
            plan['number'] = created['number']
            plan['url'] = created.get('html_url')
        elif plan['action'] == 'comment':
            api.json(f'issues/{plan["number"]}/comments', method='POST', data={'body': plan['comment']})
        elif plan['action'] == 'close':
            api.json(f'issues/{plan["number"]}/comments', method='POST', data={'body': plan['comment']})
            api.json(f'issues/{plan["number"]}', method='PATCH',
                     data={'state': 'closed', 'state_reason': 'completed'})
    return plan


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('reports', type=Path, help='Directory containing ctest-clang-asan-all-* artifacts')
    parser.add_argument('--shards', type=int, default=5)
    parser.add_argument('--suite-result', choices=('success', 'failure', 'cancelled', 'skipped'), required=True)
    parser.add_argument('--run-url', default='')
    parser.add_argument('--commit', default='')
    parser.add_argument('--summary', type=Path, help='Append markdown summary to this file')
    parser.add_argument('--report-issue', action='store_true', help='Create, comment on, or close the tracking issue')
    parser.add_argument('--repository', default=os.environ.get('GITHUB_REPOSITORY', ''))
    parser.add_argument('--dry-run', action='store_true', help='Print the planned issue action without writing to GitHub')
    parser.add_argument('--open-issue', type=int, default=None,
                        help='Dry-run only: simulate an open tracking issue number (0 for none) without querying GitHub')
    args = parser.parse_args(argv)
    if args.open_issue is not None and not args.dry_run:
        parser.error('--open-issue can only be used with --dry-run')
    if args.open_issue is not None and args.open_issue < 0:
        parser.error('--open-issue must be 0 or a positive issue number')

    failures, total_expected, complete = collect_failures(args.reports, args.shards, args.suite_result)
    if args.summary:
        section = (format_failure_report(failures, args.run_url, args.commit) if failures
                   else f'All {total_expected} tests passed under ASan/UBSan.\n')
        with open(args.summary, 'a', encoding='utf-8') as stream:
            stream.write(f'### {TITLE}\n\n{section}\n')

    if failures:
        summary_names = ', '.join(sanitize_name(name) if name else sanitize_text(why) for name, why, _ in failures)
        print(f'::error title={TITLE}::{len(failures)} failure(s) under ASan/UBSan: {summary_names}', flush=True)
    else:
        print(f'All {total_expected} sanitizer tests passed.', flush=True)

    if args.report_issue or args.dry_run:
        if args.open_issue is not None:
            open_issues = [{'number': args.open_issue, 'title': TITLE}] if args.open_issue > 0 else []
            api = None
        else:
            if not args.repository:
                parser.error('--repository or GITHUB_REPOSITORY is required')
            open_issues = None
            api = _github(args.repository)
        plan = sync_issue(api, failures, total_expected, complete, args.run_url, args.commit,
                          dry_run=args.dry_run, open_issues=open_issues)
        if args.summary:
            with open(args.summary, 'a', encoding='utf-8') as stream:
                stream.write(plan['reason'] + '\n')
        if args.dry_run:
            print(json.dumps({**plan, 'suiteClean': complete, 'expectedTests': total_expected}, indent=2))
            return 0
        output = {key: value for key, value in plan.items() if key not in ('body', 'comment')}
        print(json.dumps(output, indent=2))

    return 0 if complete else 1


if __name__ == '__main__':
    sys.exit(main())
