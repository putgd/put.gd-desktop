"""Hosted workflow boundaries. actionlint in the contracts job parses the syntax."""
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
WORKFLOWS = ROOT / '.github/workflows'


def workflow(name):
    return (WORKFLOWS / name).read_text()


def job(text, name):
    """Return one top-level job's block, from its key to the next job key."""
    match = re.search(r'^  ' + re.escape(name) + r':\n(.*?)(?=^  [A-Za-z0-9_-]+:\n|\Z)', text, re.S | re.M)
    if not match:
        raise AssertionError('missing job ' + name)
    return match[1]


class Workflows(unittest.TestCase):
    def test_known_workflows_and_no_tag_or_cross_workflow_triggers(self):
        self.assertEqual(sorted(path.name for path in WORKFLOWS.glob('*.yml')),
                         ['ci-images.yml', 'ci.yml', 'map-redraw.yml', 'nightly-publish.yml', 'nightly.yml', 'nix.yml', 'package.yml',
                          'release.yml', 'renovate.yml', 'sanitizer-build.yml', 'ui-catalog.yml'])
        for path in WORKFLOWS.glob('*.yml'):
            text = path.read_text()
            with self.subTest(workflow=path.name):
                self.assertNotIn('tags:', text)
                # Workflows never start each other; the only dispatch goes to the site repository.
                self.assertNotIn('/dispatches', text.replace('repos/putgd/put.gd-site/dispatches', ''))
                self.assertNotIn('gh workflow run', text)

    def test_redraw_uses_the_workflow_checkout_for_both_publication_decisions(self):
        redraw = workflow('map-redraw.yml')
        for command in ('plan $ONLY_NEW', 'clear "$TAG"'):
            self.assertIn(f'run: python3 -I -B -S tools/ci/redraw.py {command} --output "$GITHUB_OUTPUT"', redraw)
        self.assertNotIn('surface_map/redraw.py', redraw)
        for name, count in (('ci.yml', 1), ('nightly.yml', 1), ('ui-catalog.yml', 1)):
            self.assertEqual(workflow(name).count('tools/maintenance/harness.py "$RUNNER_TEMP/test-harness"'), count)
            self.assertNotIn('surface_map/harness.py', workflow(name))

    def test_redraw_bootstraps_the_selected_rules_and_stops_on_an_incomplete_pin(self):
        step = workflow('map-redraw.yml').split('- name: Draw the map with the recorded results', 1)[1]
        self.assertIn('working-directory: nightly', step.split('run: |', 1)[0])
        script = textwrap.dedent(step.split('run: |', 1)[1].split('- name: Retain the rendered map', 1)[0])
        folder = 'tools/lab/surface_map'
        old, new, stage = folder + '/harness.py', 'tools/maintenance/harness.py', 'tools/ci/harness_tree.py'
        for paths, success in (((), True), ((old,), True), ((old, stage), True), ((new, stage), True),
                               ((stage,), False), ((new,), False), ((old, new, stage), False)):
            with self.subTest(paths=paths), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                target = root / 'map-tree' / folder if stage in paths else root / folder
                target.mkdir(parents=True)
                for path in paths:
                    helper = root / path
                    helper.parent.mkdir(parents=True, exist_ok=True)
                    # A rejected new pin must never retry the old checkout.
                    reject = path == new and old in paths
                    helper.write_text(f'print({path!r})\nraise SystemExit({int(reject)})\n')
                (target / 'evidence_results.py').write_text('import os\nprint(os.getenv("PUTGD_MAP_HARNESS", "offline"))\n')
                (target / 'surface_map.py').write_text('print("draw")\n')
                result = subprocess.run(['bash', '-eo', 'pipefail', '-c', script], cwd=root,
                                        env=dict(PATH=os.environ['PATH'], RUNNER_TEMP=tmp, GITHUB_STEP_SUMMARY=os.devnull,
                                                 PUTGD_MAP_HARNESS='wrong'), capture_output=True, text=True)
                self.assertEqual(result.returncode == 0, success, result.stderr)
                if success:
                    pin = str(root / 'test-harness') if paths else 'offline'
                    self.assertEqual(result.stdout.splitlines(), [*paths, pin, 'draw'])
                else:
                    self.assertNotIn('draw', result.stdout)
                    self.assertNotIn(old, result.stdout)

    def test_push_nix_build_is_independent_of_nightly_reuse(self):
        push = workflow('nix.yml')
        self.assertIn('push:\n    branches: [nightly]', push)
        self.assertIn('uses: ./.github/actions/nix-build', push)
        self.assertNotIn('eval_only', push)
        self.assertNotIn('secrets.', push)
        # Pull requests leave the compile to this run, so its failure must not pass unseen.
        report = push[push.index('- name: Report a failed build in its tracking issue'):]
        self.assertIn('        if: failure()\n', report)
        self.assertIn('gh issue create', report)
        self.assertIn('      issues: write', push)
        for name in ('ci.yml', 'nightly.yml'):
            self.assertNotIn('workflows/nix.yml', workflow(name))
        self.assertIn("github.base_ref == 'nightly' && needs.changes.outputs.nix_eval_only == 'true'",
                      job(workflow('ci.yml'), 'nix'))

    def test_nix_cache_writes_only_after_publication(self):
        action = (ROOT / '.github/actions/nix-build/action.yml').read_text()
        self.assertIn('--no-link --print-out-paths nixpkgs#cachix)', action)
        self.assertIn('echo "CACHIX_BIN=$client/bin/cachix" >> "$GITHUB_ENV"', action)
        self.assertNotIn('CACHIX_AUTH_TOKEN', workflow('ci.yml'))
        self.assertNotIn('nix', job(workflow('ci.yml'), 'ci').split('steps:', 1)[0])
        for name in ('nightly.yml', 'release.yml'):
            text = workflow(name)
            cache = job(text, 'nix-cache')
            self.assertEqual(text.count('secrets.CACHIX_AUTH_TOKEN'), 1)
            self.assertIn('secrets.CACHIX_AUTH_TOKEN', cache)
            self.assertLess(cache.index('uses: ./.github/actions/nix-build'), cache.index('secrets.CACHIX_AUTH_TOKEN'))
            push = cache.split('- name: Cache the published ', 1)[1]
            self.assertIn('run: bash .github/actions/nix-build/push.sh putgd', push)
            self.assertIn("github.repository == 'putgd/put.gd-desktop'", push)
            if name == 'nightly.yml':
                self.assertIn("needs.publish.result == 'success'", cache)
                self.assertIn("github.ref == 'refs/heads/nightly'", push)
                self.assertIn("endsWith(needs.plan.outputs.tag, '-nightly')", push)
            else:
                self.assertIn("github.event_name == 'release'", push)
                self.assertIn("github.event.action == 'published'", push)
                self.assertIn('!github.event.release.prerelease', push)
                self.assertIn("startsWith(github.ref, 'refs/tags/v')", push)
                self.assertIn("github.event_name != 'release'", job(text, 'tag'))

    def test_cachix_push_distinguishes_denied_writes_from_other_failures(self):
        with tempfile.TemporaryDirectory() as tmp:
            client = Path(tmp) / 'cachix'
            (Path(tmp) / 'putgd-nix').mkdir()
            client.write_text("""#!/bin/sh
test "$1 $2 $3" = "push putgd $RUNNER_TEMP/putgd-nix" || exit 99
echo "$MESSAGE" >&2
exit "$STATUS"
""")
            client.chmod(0o700)
            for message, status, denied in [
                ('OK', 0, False), ('HTTP 401', 1, True), ('HTTP/2 403', 1, True),
                ('statusCode = 403', 1, True), ('no permissions to push', 1, True),
                ('network error', 2, False), ('/nix/store/pkg-1.401.0 403.2 KiB\nHTTP 503', 1, False),
            ]:
                with self.subTest(message=message):
                    result = subprocess.run(
                        ['bash', ROOT / '.github/actions/nix-build/push.sh', 'putgd'],
                        env=dict(PATH=os.environ['PATH'], RUNNER_TEMP=tmp, CACHIX_BIN=str(client),
                                 MESSAGE=message, STATUS=str(status)), text=True, capture_output=True)
                    self.assertEqual(result.returncode, status)
                    log = result.stdout + result.stderr
                    self.assertEqual('CACHIX_AUTH_TOKEN can write to putgd' in log, denied)
                    self.assertIn(message, result.stderr if status else result.stdout)

    def test_every_action_is_pinned_to_a_full_commit(self):
        for path in [*WORKFLOWS.glob('*.yml'), *(ROOT / '.github/actions').rglob('action.yml')]:
            for line in path.read_text().splitlines():
                use = re.match(r'\s+(?:- )?uses: (\S+)', line)
                if use and not use[1].startswith('./'):
                    with self.subTest(workflow=path.name, action=use[1]):
                        self.assertRegex(use[1], r'^[A-Za-z0-9_.-]+/[A-Za-z0-9_./-]+@[0-9a-f]{40}$')

    def test_ci_summary_accepts_only_the_selected_successes(self):
        summary = job(workflow('ci.yml'), 'ci')
        script = textwrap.dedent(summary.split("python3 - <<'PY'\n", 1)[1].rsplit('          PY', 1)[0])
        # A push to nightly builds its packages beside the summary: `packages` must be skipped there.
        for build, sanitizers, packages, pipewire, beside, full, catalog in (
                (False, False, False, False, False, False, False), (True, False, False, False, False, False, False),
                (True, True, False, False, False, False, False), (False, False, False, True, False, False, False),
                (True, True, True, True, False, False, False), (True, True, True, True, True, False, False),
                (False, True, False, False, False, True, False), (False, False, False, False, False, False, True)):
            expected = {'changes': 'success', 'contracts': 'success',
                        'contracts-secrets': 'success',
                        'sanitizer-report': 'success' if full else 'skipped',
                        'linux': 'success' if build else 'skipped',
                        'sanitizers': 'success' if sanitizers else 'skipped',
                        'packages': 'success' if packages and not beside else 'skipped',
                        'pipewire': 'success' if pipewire and not packages else 'skipped',
                        'map-catalog': 'success' if catalog else 'skipped'}
            self.assertCountEqual(re.search(r'\n    needs: \[(.+)\]\n', summary)[1].split(', '), expected)
            needs = {name: {'result': result} for name, result in expected.items()}
            needs['changes']['outputs'] = {name: str(value).lower() for name, value in
                                           (('build', build), ('sanitizers', sanitizers), ('packages', packages),
                                            ('pipewire', pipewire), ('catalog', catalog))}

            def run():
                return subprocess.run([sys.executable, '-c', script], capture_output=True, text=True,
                                      env=dict(os.environ, NEEDS=json.dumps(needs),
                                               FULL_SANITIZERS=str(full).lower(), PACKAGES_BESIDE=str(beside).lower()))

            result = run()
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            for name, want in expected.items():
                for result in ('failure', 'cancelled', 'skipped', 'success'):
                    if result == want:
                        continue
                    with self.subTest(build=build, sanitizers=sanitizers, packages=packages,
                                      pipewire=pipewire, beside=beside, catalog=catalog,
                                      job=name, result=result):
                        needs[name]['result'] = result
                        self.assertNotEqual(run().returncode, 0)
                needs[name]['result'] = want

    def test_the_cache_report_neither_delays_nor_fails_a_run(self):
        ci = workflow('ci.yml')
        summary, report = job(ci, 'ci'), job(ci, 'cache-report')
        self.assertEqual(ci.count('cache-report'), 1, 'a job waits for the report')
        self.assertNotIn('uses:', summary)
        self.assertIn('    permissions: {}\n', summary)
        # It reads the jobs that `CI` needs, once they have finished.
        self.assertEqual(*(re.search(r'\n    needs: (\[.+\])\n', block)[1] for block in (summary, report)))
        head, *steps = re.split(r'\n      - ', report)
        self.assertIn('\n    continue-on-error: true\n', head)
        self.assertEqual(len(steps), 2)
        for step in steps:
            self.assertIn('\n        continue-on-error: true\n', step)
        # A push to nightly waits for a cancelled run to end, so that run starts no report. A job that
        # ran out of time counts as cancelled too.
        self.assertIn("\n    if: ${{ !cancelled() && !contains(needs.*.result, 'cancelled') && ", head)
        self.assertIn('python3 tools/ci/cache_report.py --repo', steps[1])

    def test_nightly_publishes_push_ci_packages_only_from_a_verified_nightly_push(self):
        plan = job(workflow('nightly-publish.yml'), 'plan')
        self.assertIn('python3 tools/ci/reuse_ci.py packages --commit "$SOURCE_SHA" --wait-for-completion', plan)
        self.assertIn('timeout-minutes: 240', plan)
        self.assertIn('actions: read', plan)
        self.assertIn("if: steps.reuse.outputs.run_id != ''", plan.split('name: source-ci-provenance', 1)[0])
        # Push CI on nightly, and manual runs as a test, build under the planned nightly name; callers with a
        # release tag and pull requests never do.
        ci = workflow('ci.yml')
        push = "github.event_name == 'push' && github.ref == 'refs/heads/nightly'"
        self.assertIn("planned_nightly: ${{ !inputs.release_tag && github.event_name == 'workflow_dispatch' && "
                      "inputs.planned_nightly == true }}", job(ci, 'packages'))
        self.assertIn(f"if: needs.changes.outputs.packages == 'true' && !({push})\n", job(ci, 'packages'))
        # reuse_ci.py finds the push's package jobs by the name `packages / ...`.
        beside = job(ci, 'nightly-packages')
        self.assertIn(f"    name: packages\n    needs: [changes, images]\n    if: {push} && "
                      "needs.changes.outputs.packages == 'true'\n", beside)
        self.assertIn('uses: ./.github/workflows/package.yml', beside)
        self.assertIn('planned_nightly: true', beside)
        self.assertNotIn('defer', beside)
        self.assertNotIn('nightly-packages', job(ci, 'ci').split('steps:', 1)[0].split('needs:', 1)[1])
        self.assertIn('PACKAGES_BESIDE: ${{ %s }}\n' % push, job(ci, 'ci'))
        self.assertIn("if: needs.changes.outputs.pipewire == 'true' && needs.changes.outputs.packages != 'true'\n",
                      job(ci, 'pipewire'))
        # The push prunes old caches before its jobs save new ones, and again after its packages.
        first, last = job(ci, 'stale-caches'), job(ci, 'caches')
        self.assertIn(f'    if: {push}\n', first)
        self.assertNotIn('needs:', first)
        self.assertIn('needs: [linux, sanitizers, nightly-packages]', last)
        for block in (first, last):
            self.assertIn('python3 tools/ci/cache_prune.py', block)
        self.assertIn('checks: read', last)
        self.assertIn('python3 tools/ci/cache_report.py', last)
        packages = workflow('package.yml')
        for name in ('native', 'source-build', 'appimage', 'sbom'):
            self.assertIn('if: inputs.planned_nightly\n        run: python3 tools/releases/nightly.py stamp\n',
                          job(packages, name))
        self.assertIn('python tools/releases/nightly.py stamp', job(packages, 'arch'))
        # Stamping never reaches GitHub: the package jobs hold a read-only token and push nothing.
        self.assertIn('permissions:\n  contents: read\nenv:', packages)
        self.assertNotIn('git push', packages)
        self.assertNotIn('contents: write', packages)

    def test_only_nightly_callers_opt_into_exact_source_ci_reuse(self):
        self.assertIn('reuse_source_ci: true', job(workflow('nightly-publish.yml'), 'ci'))
        self.assertNotIn('reuse_source_ci: true', job(workflow('release.yml'), 'ci'))
        changes = job(workflow('ci.yml'), 'changes')
        self.assertIn('--reuse-source-ci', changes)
        self.assertIn('actions: read', changes)
        self.assertIn('name: source-ci-provenance', changes)

    def test_contracts_scan_every_ref_for_leaked_secrets(self):
        # A fork receives every public ref, so the scan reads all of them, with
        # the pinned gitleaks release and the repository's narrow allowlist.
        contracts = job(workflow('ci.yml'), 'contracts-secrets')
        self.assertIn('\n          fetch-depth: 0\n', contracts.split('- name:', 1)[0])
        self.assertNotIn('filter:', contracts)
        scan = contracts.split('- name: Scan every branch and tag for leaked secrets', 1)[1].split('- name:', 1)[0]
        self.assertIn('if: ${{ !cancelled() }}', scan)
        self.assertRegex(scan, r'gitleaks/releases/download/v8\.\d+\.\d+/gitleaks_8\.\d+\.\d+_linux_x64\.tar\.gz')
        self.assertRegex(scan, r'echo "[0-9a-f]{64}  \$archive" \| sha256sum --check --strict')
        for text in ('--config .gitleaks.toml', '--log-opts=--all', '--redact', '--exit-code 1',
                     '--report-path "$report_dir/raw.sarif"', '|| status=$?',
                     'python3 tools/ci/sanitize_gitleaks_sarif.py "$report_dir/raw.sarif" build/contracts/gitleaks.sarif',
                     'exit "$status"'):
            self.assertIn(text, scan)
        config = (ROOT / '.gitleaks.toml').read_text()
        self.assertIn('useDefault = true', config)
        self.assertNotIn('regexTarget = "line"', config)

    def test_a_stalled_checkout_gives_up_and_tries_again(self):
        # One checkout hung for 50 minutes and held its whole run. Only actions/checkout tries again,
        # so no other git command may get these limits.
        # git gives up on a connection that never completes after five minutes. A limit of five
        # minutes ended the step just before that, so the second try never came.
        limits = ('\n        timeout-minutes: 12\n'
                  '        env: {GIT_HTTP_LOW_SPEED_LIMIT: 1000, GIT_HTTP_LOW_SPEED_TIME: 30}\n')
        for name in ('ci.yml', 'package.yml', 'ci-images.yml', 'ui-catalog.yml', 'nightly.yml', 'nightly-publish.yml',
                     'nix.yml', 'sanitizer-build.yml'):
            text = workflow(name)
            if name == 'ci.yml':  # The next push doesn't wait 12 minutes for a report nothing needs.
                text, short = re.subn(r'timeout-minutes: 1  #.*', 'timeout-minutes: 12', text)
                self.assertEqual(short, 1)
            with self.subTest(workflow=name):
                checkouts = re.findall(r'\n      - uses: actions/checkout@[^\n]*' + re.escape(limits), text)
                self.assertTrue(checkouts)
                self.assertEqual(len(checkouts), text.count('actions/checkout@'))
                self.assertEqual(len(checkouts), text.count('env: {GIT_HTTP_LOW_SPEED_LIMIT'))

    def test_a_hanging_checkout_is_stopped_once_and_a_slow_one_may_finish(self):
        steps = []
        for name, jobs in {
                'ci.yml': ('changes', 'contracts', 'contracts-secrets', 'linux', 'sanitizers', 'pipewire', 'nix'),
                'package.yml': ('native', 'source-build', 'arch', 'arch-install', 'appimage', 'appimage-sources',
                                'appimage-pipewire', 'sbom', 'collect'),
                'ci-images.yml': ('plan', 'build'),
                'nightly.yml': ('plan', 'sanitizers'),
                'nightly-publish.yml': ('plan', 'publish')}.items():
            text = workflow(name)
            for wanted in jobs:
                with self.subTest(workflow=name, job=wanted):
                    before = job(text, wanted).split('- uses: actions/checkout@', 1)[0]
                    self.assertRegex(before, r'\n      - [&*]quick-fetch\n')
            steps.append(textwrap.dedent(re.search(
                r'      - &quick-fetch\n.*?        run: \|\n(.*?)(?=^      \S)', text, re.S | re.M)[1]))
        self.assertEqual(len(set(steps)), 1, 'the copies of the step differ')
        with tempfile.TemporaryDirectory() as temp:
            temp = Path(temp)
            tools = temp / 'tools'
            tools.mkdir()
            # The first download hangs with a child of its own; the next is slow, but works. A third is quick.
            # The limits run 45 times faster here.
            scripts = {
                'git': ['case " $* " in *" fetch "*|*" checkout "*) ;; *) echo "git $*"; exit ;; esac',
                        f'if [ ! -e {temp}/tried ]; then : > {temp}/tried; sleep 600; fi',
                        f'[ -e {temp}/quick ] || sleep 3', 'echo "git $*"'],
                'timeout': ['limit=$1; shift', 'echo "limit $limit"',
                            f'exec {shutil.which("timeout")} "$((limit / 45))" "$@"']}
            for name, lines in scripts.items():
                (tools / name).write_text('\n'.join(['#!/bin/sh', *lines, '']))
                (tools / name).chmod(0o755)
            env = {'PATH': f'{tools}:/usr/bin:/bin', 'RUNNER_TEMP': str(temp), 'GITHUB_PATH': str(temp / 'path')}
            subprocess.run(['sh', '-e', '-c', steps[0]], env=env, check=True)
            # As on the runner, the new git comes first. It must still start the real one, not itself.
            env['PATH'] = (temp / 'path').read_text().strip() + ':' + env['PATH']

            def run(*arguments, **extra):
                done = subprocess.run(['git', *arguments], env=env | extra, capture_output=True, text=True, timeout=60)
                return done.returncode, done.stdout

            step = {'GIT_HTTP_LOW_SPEED_TIME': '30'}
            self.assertEqual(run('version', **step), (0, 'git version\n'))
            # `git checkout` downloads the files where the fetch left them out.
            for command in ('-c protocol.version=2 fetch origin', 'checkout --progress --force refs/remotes/pull/1/merge'):
                with self.subTest(command=command):
                    works = f'git {command}\n'
                    # A slow download outside a checkout has no limit.
                    (temp / 'tried').touch()
                    self.assertEqual(run(*command.split()), (0, works))
                    (temp / 'tried').unlink()
                    # The second try is slower than the limit too, and not cut off.
                    self.assertEqual(run(*command.split(), **step), (0, 'limit 45\n' + works))
                    # One that works the first time isn't done twice.
                    (temp / 'quick').touch()
                    self.assertEqual(run(*command.split(), **step), (0, 'limit 45\n' + works))
                    (temp / 'quick').unlink()

    def test_a_push_to_nightly_never_cancels_the_one_before_it(self):
        # Seven merges in a row cancelled each other's runs, so none saved a compiler cache.
        ci = workflow('ci.yml').split('\njobs:\n', 1)[0] + '\n'
        self.assertIn("\n  cancel-in-progress: ${{ github.ref != 'refs/heads/nightly' && !inputs.release_tag }}\n", ci)
        self.assertIn("format('ci-{0}-{1}', github.event_name, "
                      "inputs.release_tag || github.event.pull_request.number || github.ref) }}\n", ci)
        self.assertIn('\n  group: nix-nightly\n  cancel-in-progress: false\n', workflow('nix.yml'))

    def test_a_cancelled_run_stops_at_once(self):
        # GitHub waits five minutes for a step that runs after a cancellation, and so does the next push.
        for name in ('contracts', 'contracts-secrets'):
            self.assertNotRegex(job(workflow('ci.yml'), name), r'if: .*always\(\)')

    def test_packages_build_every_format_and_collect_only_tagged_runs(self):
        packages = workflow('package.yml')
        self.assertIn('  workflow_call:\n', packages)
        for text in ('["ubuntu24.04","ubuntu26.04","debian13","fedora44","fedora45"]',
                     'python3 tools/releases/native.py', 'bash tools/releases/build-appimage.sh',
                     'python3 tools/releases/check_source_build.py', "if: matrix.name == 'ubuntu24.04'",
                     'check_source_build.py --inputs-of build/release'):
            self.assertIn(text, packages)
        for name in ('native', 'source-build', 'appimage'):
            self.assertIn("if: inputs.release_tag != '' || inputs.planned_nightly\n"
                          '        run: python3 tools/releases/verify_tag.py', job(packages, name))
            self.assertIn('bash tools/ci/download-sdk-source.sh', job(packages, name))
        self.assertIn('bash tools/releases/build-arch.sh', job(packages, 'arch'))
        install = job(packages, 'arch-install')
        self.assertIn('needs: arch', install)
        self.assertIn('name: release-native-archlinux', install)
        self.assertIn('bash tools/releases/smoke-arch.sh', install)
        # A pull request into nightly may leave these to its push; no other run can.
        for name, check in (('appimage-sources', 'sources'), ('sbom', 'sbom'), ('appimage-pipewire', 'pipewire')):
            self.assertIn("if: inputs.package_target == '' && (github.event_name != 'pull_request' || github.base_ref != 'nightly' || "
                          f"!contains(inputs.defer, '{check}') || inputs.release_tag != '' || inputs.planned_nightly)\n",
                          job(packages, name).split('steps:', 1)[0])
        collect = job(packages, 'collect')
        self.assertIn("if: inputs.release_tag != ''", collect)
        self.assertIn('needs: [native, source-build, arch, arch-install, appimage, appimage-sources, sbom]', collect)
        self.assertIn("pattern: 'release-{native-*,source-build,appimage,sbom}'", collect)
        # Every run but a pull request into nightly compiles the exported source.
        self.assertIn("    if: inputs.package_target == '' && (github.event_name != 'pull_request' || github.base_ref == 'main')\n",
                      job(packages, 'source-build'))
        self.assertIn('python3 tools/releases/check_source_build.py --receipt', job(packages, 'source-build'))
        self.assertIn('python3 tools/releases/collect.py', collect)
        self.assertIn('name: release-assets', collect)
        # Every push and release makes the SBOMs and their vulnerability report (#420).
        sbom = job(packages, 'sbom')
        self.assertIn('needs: [native, arch, arch-install, appimage]', sbom)
        for text in ('sbom.py tools', 'sbom.py database', 'sbom.py generate', 'sbom.py scan', '--release-tag "$RELEASE_TAG"',
                     'name: release-sbom', 'name: vulnerability-report'):
            self.assertIn(text, sbom)

    def test_package_only_dispatch_has_its_own_check_and_cannot_publish_or_save_caches(self):
        ci = workflow('ci.yml')
        self.assertIn("format('ci-packages-{0}', github.run_id)", ci)
        gate = job(ci, 'ci')
        self.assertIn("inputs.package_only == 'off'", gate)
        self.assertIn("'Full CI (not selected)' || 'CI'", gate)
        for name in ('branch-images', 'branch-packages', 'branch-catalog'):
            block = job(ci, name)
            self.assertNotRegex(block, r'(?m)^ +(?:contents|packages): write$')
            self.assertNotIn('secrets:', block)
        builds = workflow('package.yml')
        for name in ('native', 'arch', 'appimage'):
            lines = job(builds, name).splitlines()
            for index, line in enumerate(lines):
                if 'actions/cache/save@' in line:
                    guard = lines[index + 1] if lines[index + 1].strip().startswith('if:') else lines[index - 1]
                    self.assertIn("if: inputs.package_target == '' &&", guard)
        self.assertIn("if: inputs.release_tag != ''", job(builds, 'collect'))
        catalog = workflow('ui-catalog.yml')
        self.assertNotIn('actions/cache/save', catalog)
        self.assertNotRegex(catalog, r'(?m)^ +(?:contents|packages): write$')

    def test_nightly_is_scheduled_skips_unchanged_source_and_gates_publication_on_ci(self):
        nightly = workflow('nightly.yml')
        self.assertIn("schedule:\n    - cron: '23 10 * * *'", nightly)
        self.assertIn('  workflow_dispatch:\n', nightly)
        self.assertNotIn('  push:', nightly)
        self.assertNotIn('\nconcurrency:', nightly)
        self.assertEqual(nightly.count('group: nightly-publication'), 1)
        plan = job(nightly, 'plan')
        self.assertIn('python3 tools/releases/nightly.py preview', plan)
        self.assertIn('ref: ${{ github.sha }}', plan)
        self.assertIn('persist-credentials: false', plan)
        self.assertNotIn(': write', plan)
        call = job(nightly, 'publish')
        self.assertIn("needs: plan\n    if: needs.plan.outputs.skip == 'false'", call)
        self.assertIn('concurrency:\n      group: nightly-publication\n      cancel-in-progress: false', call)
        self.assertIn('uses: ./.github/workflows/nightly-publish.yml', call)
        self.assertNotIn('secrets: inherit', call)
        self.assertIn('SITE_DISPATCH_TOKEN: ${{ secrets.SITE_DISPATCH_TOKEN }}', call)
        locked = workflow('nightly-publish.yml')
        self.assertEqual(re.findall(r'^  ([\w-]+):$', locked.split('\npermissions:', 1)[0], re.M), ['workflow_call'])
        self.assertIn('python3 tools/releases/nightly.py plan', job(locked, 'plan'))
        self.assertIn('ref: ${{ github.sha }}', job(locked, 'plan'))
        self.assertIn('value: ${{ jobs.publish.outputs.published_tag }}', locked)
        ci = job(locked, 'ci')
        self.assertIn("if: needs.plan.outputs.skip == 'false' && needs.plan.outputs.reused_run == ''", ci)
        self.assertIn('uses: ./.github/workflows/ci.yml', ci)
        publish = job(locked, 'publish')
        self.assertIn('needs: [plan, ci]', publish)
        # Publication follows a successful `ci` here, or a reused push-CI run with `ci` skipped; never a failure.
        self.assertIn("!cancelled() && needs.plan.result == 'success' && needs.plan.outputs.skip == 'false' &&\n"
                      "      (needs.ci.result == 'success' || (needs.ci.result == 'skipped' && needs.plan.outputs.reused_run != ''))",
                      publish)
        self.assertIn('publish.py --tag "$TAG" --directory build/publish --nightly', publish)
        self.assertIn('collect.py --tag "$TAG" --inputs build/downloaded --output build/publish --installers-only', publish)
        self.assertEqual(publish.count('run-id: ${{ env.REUSED_RUN }}'), 1)
        # Exactly the artifacts `plan` checked, never the newest of a name.
        self.assertIn('artifact-ids: ${{ needs.plan.outputs.sources_artifact_id }},${{ needs.plan.outputs.package_artifact_ids }}\n', publish)
        self.assertNotIn('merge-multiple: true', publish)
        self.assertNotIn('pattern:', publish.split('Download the push-CI run', 1)[1])
        self.assertIn('published_tag: ${{ steps.summary.outputs.published_tag }}', publish)
        self.assertLess(publish.index('publish.py --tag'), publish.index('echo "published_tag=$TAG" >> "$GITHUB_OUTPUT"'))
        for name in ('surface-map', 'nix-cache'):
            gate = job(nightly, name).split('runs-on:', 1)[0]
            self.assertIn("!cancelled() && needs.publish.result == 'success'", gate)
            self.assertIn("needs.plan.outputs.skip == 'false' && needs.publish.outputs.published_tag == needs.plan.outputs.tag", gate)
            self.assertNotIn('cleanup', gate)
        # A failed clean-up leaves `publish` green, so those two run (#4539). Only a job that nothing needs turns red.
        steps = publish.split('      - name: ')
        self.assertEqual([step.splitlines()[0] for step in steps if 'continue-on-error' in step],
                         ['Prune older nightly releases and unreferenced paired sources'])
        self.assertIn('        id: cleanup\n        continue-on-error: true\n', publish)
        self.assertIn('cleanup: ${{ steps.cleanup.outcome }}', publish)
        self.assertIn('value: ${{ jobs.publish.outputs.cleanup }}', locked)
        failed = job(nightly, 'cleanup-failed')
        # Without a published tag the inner `publish` was skipped, and a missing clean-up is no failure.
        self.assertIn("    if: >-\n      !cancelled() && needs.publish.result == 'success' &&\n"
                      "      needs.publish.outputs.published_tag != '' && needs.publish.outputs.cleanup != 'success'\n", failed)
        self.assertIn('exit 1', failed)
        self.assertEqual(nightly.count('cleanup-failed'), 1)
        self.assertIn("needs.ui-catalog.result == 'success'", job(nightly, 'surface-map'))
        self.assertIn("if: needs.plan.outputs.skip == 'false'", job(nightly, 'ui-catalog'))
        for name in ('ui-catalog', 'images', 'sanitizers', 'sanitizer-report'):
            ref = 'needs.plan.outputs.source_sha' + (' || github.sha' if name == 'sanitizer-report' else '')
            self.assertIn('ref: ${{ ' + ref + ' }}', job(nightly, name))
            self.assertNotIn('publish', job(nightly, name).split('needs: ', 1)[1].splitlines()[0])
        self.assertNotIn('ui-catalog', publish.split('runs-on:', 1)[0])
        notify = publish.split('- name: Notify put.gd-site\n', 1)[1].split('      - name:', 1)[0]
        self.assertIn('SITE_DISPATCH_TOKEN: ${{ secrets.SITE_DISPATCH_TOKEN }}', notify)
        self.assertIn('if [ -z "$SITE_DISPATCH_TOKEN" ]', notify)
        self.assertIn('gh api repos/putgd/put.gd-site/dispatches', notify)
        self.assertIn('-f event_type=release-published', notify)
        self.assertIn('-f "client_payload[tag]=$TAG"', notify)
        self.assertIn('-F "client_payload[prerelease]=true"', notify)
        self.assertNotIn('/dispatches', workflow('release.yml'))
        self.assertIn('contents: write', job(locked, 'plan'))
        self.assertIn('contents: read', ci)

    def test_only_the_downloaded_source_pair_can_be_collected_beside_the_appimage(self):
        publish = job(workflow('nightly-publish.yml'), 'publish')
        step = publish.split('- name: Verify and collect exact release assets', 1)[1]
        script = textwrap.dedent(step.split('run: |\n', 1)[1].split('          python3 tools/releases/collect.py', 1)[0])
        tag = 'v26.1229.12-nightly'
        names = ('appimage-complete-source.json', f'putgd-{tag[1:]}-appimage-complete-source.tar.gz')
        for missing in (None, *names):
            with self.subTest(missing=missing), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp) / 'build/downloaded'
                sources, image = root / 'appimage-sources', root / 'release-appimage'
                sources.mkdir(parents=True)
                image.mkdir()
                for name in names:
                    if name != missing:
                        (sources / name).write_text(name)
                (sources / 'appimage-build.json').write_text('not the build receipt')
                def stage():
                    return subprocess.run(['bash', '-ec', script], cwd=tmp, env=dict(os.environ, TAG=tag),
                                          capture_output=True).returncode
                self.assertEqual(stage() == 0, missing is None)
                self.assertFalse((image / 'appimage-build.json').exists())
                if not missing:
                    for name in names:
                        self.assertEqual((image / name).read_text(), name)
                    self.assertNotEqual(stage(), 0)

    def test_a_late_catalog_cannot_overwrite_a_newer_nightly_map(self):
        surface = job(workflow('nightly.yml'), 'surface-map')
        self.assertIn('group: nightly-surface-map\n      cancel-in-progress: false', surface)
        check = 'python3 -I -B -S tools/ci/redraw.py current "$TAG" --output "$GITHUB_OUTPUT"'
        self.assertIn("if: vars.MAP_PUBLISH_ROLE_ARN != ''", surface.split(check)[0])
        self.assertEqual(surface.split(check)[1].count("if: steps.current.outputs.clear == 'true'"), 2)
        spec = importlib.util.spec_from_file_location('redraw', ROOT / 'tools/ci/redraw.py')
        redraw = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(redraw)
        tag = 'v26.1229.12-nightly'
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / 'output'
            for latest, expected in ((tag, 'true'), ('v26.1229.13-nightly', 'false'), (None, 'false')):
                output.write_text('')
                with patch.object(redraw, 'newest', return_value=latest):
                    redraw.main(['current', tag, '--output', str(output)])
                self.assertEqual(output.read_text(), f'clear={expected}\n')

    def test_scroll_tracker_groups_all_run_in_dev_and_sanitizer_ci(self):
        source = (ROOT / 'tests/unit/test_scroll_tracker.cpp').read_text()
        table = source.split('constexpr Group groups[] = {', 1)[1].split('};', 1)[0]
        groups = re.findall(r'\{\s*"([^"]+)"', table)
        cmake = (ROOT / 'cmake/TestsScroll.cmake').read_text()
        registered = re.search(r'foreach\(group ([^)]+)\)', cmake)[1].split()
        self.assertTrue(groups)
        self.assertCountEqual(groups, registered)
        presets = json.loads((ROOT / 'CMakePresets.json').read_text())['testPresets']
        pattern = next(p for p in presets if p['name'] == 'clang-asan')['filter']['include']['name']
        for group in groups:
            self.assertRegex('scroll_tracker_contract_' + group, pattern)

    def test_sanitizer_shards_partition_the_contract_preset(self):
        ci = job(workflow('ci.yml'), 'sanitizers')
        self.assertIn('fail-fast: false', ci)
        self.assertIn('part: ${{ matrix.part }}', ci)
        full, narrowed, split, regular = re.search(
            r"fromJSON\(inputs.full_sanitizers && '([^']+)' \|\|\s+"
            r"\(inputs.planned_nightly \|\| github.event_name == 'pull_request' \|\| "
            r"\(github.event_name == 'push' && github.ref == 'refs/heads/nightly'\)\)"
            r" &&\s+\(github.event_name == 'pull_request' && needs.changes.outputs.scroll == 'false' && '([^']+)' \|\|"
            r"\s+'([^']+)'\) \|\|\s+'([^']+)'\)", ci).groups()
        self.assertEqual(json.loads(narrowed), ['core', 'resident'])
        self.assertEqual(json.loads(full), ['all-build', *(f'all-{i}' for i in range(1, 6))])
        parts = json.loads(regular)
        self.assertCountEqual(parts, ['core', 'scroll-1'])
        self.assertCountEqual(json.loads(split), [*parts, 'resident'])
        cmake = (ROOT / 'cmake/TestsScroll.cmake').read_text()
        self.assertIn('LABELS "asan-scroll-1"', cmake)
        action = (ROOT / '.github/actions/sanitizers/action.yml').read_text()
        self.assertIn('scroll-1) selection=(-L "^asan-$PART$")', action)
        excluded = re.search(r"core\|resident\)\s+selection=\(-LE '([^']+)'\)", action)[1]
        core = re.search(r"core\) filter=\(-LE '([^']+)'\)", action)[1]
        resident = re.search(r"resident\) filter=\(-L '([^']+)'\)", action)[1]
        for part in parts:
            self.assertEqual(bool(re.fullmatch(excluded, 'asan-' + part)), part != 'core')
            self.assertEqual(bool(re.fullmatch(core, 'asan-' + part)), part != 'core')
            self.assertIsNone(re.fullmatch(resident, 'asan-' + part))
        self.assertIsNone(re.fullmatch(excluded, 'asan-resident'))
        self.assertRegex('asan-resident', core)
        self.assertRegex('asan-resident', resident)
        contracts = (ROOT / 'cmake/TestsContracts.cmake').read_text()
        self.assertIn('TEST storage_locations_integration APPEND PROPERTY LABELS asan-resident', contracts)
        self.assertIn('--preset "$PUTGD_SANITIZER_PRESET" --parallel 4 --no-tests=error "${selection[@]}"', action)
        # A main push calls CI from release.yml. It has no other SDK or Qt cache writer.
        writer = ("(inputs.part == 'all-build' || (inputs.part == 'core' && "
                  "!(github.event_name == 'push' && github.ref == 'refs/heads/nightly')))")
        for step in ('Save verified dependency prefix', 'Save instrumented QtCore'):
            save = action.split('- name: ' + step, 1)[1].split('- name:', 1)[0]
            self.assertIn(writer, ' '.join(save.split()))
        self.assertIn('targets=(--target test_scroll_tracker)', action)
        self.assertIn('if [[ "${PUTGD_SPLIT_CONTRACTS:-false}" == true ]]; then', action)
        self.assertIn('if [[ "$PUTGD_SPLIT_CONTRACTS" == true ]]; then', action)
        self.assertIn('--shard 1/1 --only-test-programs', action)
        self.assertIn('--preset "$PUTGD_SANITIZER_PRESET" "${filter[@]}"', action)
        self.assertIn('tests=(--tests build/clang-asan/shard/tests.txt)', action)

    def test_push_and_pr_select_both_halves_of_the_same_contract_list(self):
        action = (ROOT / '.github/actions/sanitizers/action.yml').read_text()
        select = textwrap.dedent(action.split('      run: |\n', 1)[1].split('\n    - name:', 1)[0])
        self.assertIn('PUTGD_PLANNED_NIGHTLY: ${{ inputs.planned_nightly == true }}', job(workflow('ci.yml'), 'sanitizers'))
        self.assertIn('if [[ "$PART" != core || "${PUTGD_PLANNED_NIGHTLY:-false}" != true ]]; then', action)
        for event, ref, planned, split in (('push', 'nightly', False, True), ('pull_request', 'topic', False, True),
                                           ('push', 'main', False, False), ('workflow_dispatch', 'nightly', False, False),
                                           ('workflow_dispatch', 'topic', True, True)):
            for part in ('core', 'resident'):
                with self.subTest(event=event, ref=ref, part=part, planned=planned), tempfile.TemporaryDirectory() as tmp:
                    output = Path(tmp) / 'env'
                    env = dict(os.environ, SCOPE='contracts', PART=part, PUTGD_PLANNED_NIGHTLY=str(planned).lower(),
                               GITHUB_ENV=str(output), GITHUB_EVENT_NAME=event, GITHUB_REF='refs/heads/' + ref)
                    result = subprocess.run(['bash', '-ec', select], capture_output=True, env=env)
                    if not split and part == 'resident':
                        self.assertNotEqual(result.returncode, 0)
                    else:
                        self.assertEqual(result.returncode, 0)
                        self.assertIn('PUTGD_SPLIT_CONTRACTS=' + str(split).lower(), output.read_text().splitlines())

    def test_only_the_independent_full_push_build_saves_the_sanitizer_cache(self):
        push = workflow('sanitizer-build.yml')
        self.assertIn('push:\n    branches: [nightly]', push)
        self.assertIn('group: sanitizer-build-nightly\n  cancel-in-progress: false', push)
        self.assertIn('uses: ./.github/workflows/ci-images.yml', job(push, 'images'))
        build = job(push, 'build')
        self.assertIn('uses: ./.github/actions/sanitizers', build)
        self.assertIn('scope: all\n          part: all-build', build)
        self.assertNotIn('continue-on-error', build)
        report = job(push, 'report')
        self.assertIn('needs: [images, build]', report)
        self.assertIn("needs.images.result != 'success' || needs.build.result != 'success'", report)
        self.assertIn('issues: write', report)
        self.assertIn('gh issue create', report)
        self.assertIn('gh issue comment', report)
        self.assertIn('tools/ci/cache_report.py --repo', report)
        for name in ('ci.yml', 'nightly.yml', 'nightly-publish.yml'):
            self.assertNotIn('uses: ./.github/workflows/sanitizer-build.yml', workflow(name))
        action = (ROOT / '.github/actions/sanitizers/action.yml').read_text()
        save = action.split('- name: Save compiler cache', 1)[1].split('- name:', 1)[0]
        self.assertIn("if: inputs.part == 'all-build' && github.event_name == 'push' && github.ref == 'refs/heads/nightly'", save)
        self.assertIn('restore-keys: ccache-clang-asan-26.04-', action)
        self.assertIn('key: ccache-clang-asan-26.04-${{ github.run_id }}-${{ github.run_attempt }}', save)

    def test_nightly_runs_every_test_under_the_sanitizers_without_gating_publication(self):
        # #2065: once a day, the whole set under ASan/UBSan; the pull-request job keeps the core contracts.
        nightly = workflow('nightly.yml')
        sanitizers = job(nightly, 'sanitizers')
        self.assertIn('needs: [plan, images]', sanitizers)
        self.assertIn("if: needs.plan.outputs.skip == 'false'", sanitizers)
        self.assertIn('ref: ${{ needs.plan.outputs.source_sha }}', sanitizers)
        self.assertIn('uses: ./.github/actions/sanitizers', sanitizers)
        self.assertIn("scope: all\n          part: ${{ matrix.part }}", sanitizers)
        self.assertIn("part: [all-build, all-1, all-2, all-3, all-4, all-5]", sanitizers)
        self.assertIn('fail-fast: false', sanitizers)
        self.assertNotIn('continue-on-error', sanitizers)
        for name in ('publish', 'surface-map'):
            self.assertNotIn('sanitizers', job(nightly, name).split('runs-on:', 1)[0])
        self.assertIn('uses: ./.github/workflows/ci-images.yml', job(nightly, 'images'))
        ci = job(workflow('ci.yml'), 'sanitizers')
        self.assertIn('name: sanitizers (clang ASan/UBSan, ${{ matrix.part }})', ci)
        self.assertIn("scope: ${{ inputs.full_sanitizers && 'all' || 'contracts' }}", ci)
        action = (ROOT / '.github/actions/sanitizers/action.yml').read_text()
        self.assertIn('all) echo "PUTGD_SANITIZER_PRESET=clang-asan-all"', action)
        self.assertIn('contracts) echo "PUTGD_SANITIZER_PRESET=clang-asan"', action)
        self.assertIn('ctest_shard.py --build build/clang-asan', action)
        self.assertIn('--output build/clang-asan/shard -- --preset "$PUTGD_SANITIZER_PRESET"', action)
        self.assertIn('tests=(--tests build/clang-asan/shard/tests.txt)', action)
        self.assertIn('ctest --preset "$PUTGD_SANITIZER_PRESET" --show-only=json-v1', action)
        for workflow_name in ('ci.yml', 'nightly.yml'):
            report = job(workflow(workflow_name), 'sanitizer-report')
            self.assertIn('!cancelled()', report)
            self.assertIn('uses: ./.github/actions/sanitizers/report', report)
            self.assertIn('suite-result: ${{ needs.sanitizers.result }}', report)
            self.assertNotIn('continue-on-error', report)
        self.assertIn('inputs.full_sanitizers', job(workflow('ci.yml'), 'sanitizer-report'))
        self.assertIn("(!inputs.package_only || inputs.package_only == 'off')", job(workflow('ci.yml'), 'sanitizer-report'))
        self.assertIn("if: ${{ !cancelled() && needs.plan.outputs.skip != 'true' }}", job(nightly, 'sanitizer-report'))
        nightly_report = job(nightly, 'sanitizer-report')
        self.assertIn('issues: write', nightly_report)
        self.assertIn('persist-credentials: false', nightly_report)
        self.assertIn('group: nightly-sanitizer-issue\n      cancel-in-progress: false', nightly_report)
        self.assertIn("report-issue: ${{ github.ref == 'refs/heads/nightly' && 'true' || 'false' }}", nightly_report)
        self.assertNotIn('issues: write', job(nightly, 'sanitizers'))
        self.assertNotIn('issues: write', job(workflow('ci.yml'), 'sanitizer-report'))
        self.assertIn('sanitizer-report', job(workflow('ci.yml'), 'ci').split('runs-on:', 1)[0])
        report_action = (ROOT / '.github/actions/sanitizers/report/action.yml').read_text()
        self.assertIn("if: inputs.suite-result != 'skipped'\n      uses: actions/download-artifact@", report_action)
        self.assertIn('SUITE_RESULT: ${{ inputs.suite-result }}', report_action)
        self.assertIn('tools/ci/sanitizer_report.py build/reports', report_action)
        # clang-asan-all is the whole set but the two uninstrumented binaries; clang-asan keeps its subset.
        presets = {preset['name']: preset for preset in json.loads((ROOT / 'CMakePresets.json').read_text())['testPresets']}
        self.assertEqual(presets['clang-asan-all'].get('filter'),
                         {'exclude': {'name': '^(ocr_confinement_integration|desktop_icon_assets)$'}})
        self.assertEqual(presets['clang-asan-all']['inherits'], 'clang-asan-reports-fatal')
        self.assertIn('include', presets['clang-asan']['filter'])
        self.assertIn('lsan.supp', presets['clang-asan-reports-fatal']['environment']['LSAN_OPTIONS'])

    def test_main_pushes_tag_and_stage_the_stable_release(self):
        # #373: no candidate channel; every push to main tags HEAD's calendar version.
        release = workflow('release.yml')
        self.assertIn('  push:\n    branches: [main]\n  workflow_dispatch:\npermissions:', release)
        self.assertNotIn('candidate', release)
        self.assertIn("group: ${{ github.event_name == 'release' && format('nix-cache-{0}', github.ref_name) "
                      "|| 'release-main' }}\n  cancel-in-progress: false", release)
        self.assertIn('python3 tools/releases/release_tag.py --output "$RUNNER_TEMP/release-tag.json"', job(release, 'tag'))
        self.assertIn('needs: [tag, ci]', job(release, 'draft'))
        self.assertIn('publish.py --tag "$TAG" --directory build/publish\n', job(release, 'draft'))
        self.assertIn('promote.py --finalize $TAG --open', job(release, 'draft'))

    def test_no_workflow_publishes_a_stable_or_candidate_release(self):
        # Comments and step-summary text may describe the manual command; nothing may run it.
        for path in WORKFLOWS.glob('*.yml'):
            commands = [line for line in path.read_text().splitlines()
                        if not line.lstrip().startswith(('#', 'echo '))]
            with self.subTest(workflow=path.name):
                self.assertFalse([line for line in commands if '--publish' in line or '--draft=false' in line])

    def test_builtin_gdrive_oauth_secrets_are_scoped_to_package_configure_only(self):
        secret_names = ('PUTGD_GDRIVE_OAUTH_CLIENT_ID', 'PUTGD_GDRIVE_OAUTH_CLIENT_SECRET', 'PUTGD_DROPBOX_APP_KEY')
        packages = workflow('package.yml')
        ci = workflow('ci.yml')
        nightly = workflow('nightly.yml')
        locked = workflow('nightly-publish.yml')
        release = workflow('release.yml')

        # Reusable workflows declare all built-in OAuth secrets as optional so fork PRs build cleanly without them.
        for wf_name, wf_text in (('package.yml', packages), ('ci.yml', ci), ('nightly-publish.yml', locked)):
            header = wf_text.split('\npermissions:\n', 1)[0]
            with self.subTest(workflow=wf_name):
                for name in secret_names:
                    self.assertRegex(header, rf'{name}:\n\s+description: .+\n\s+required: false')

        # Workflow-level env in package.yml must never carry the OAuth secrets.
        pkg_top_env = packages.split('\nenv:\n', 1)[1].split('\njobs:\n', 1)[0]
        for name in secret_names:
            self.assertNotIn(name, pkg_top_env)

        # Callers forward all OAuth secrets explicitly into ci.yml -> package.yml, and nowhere else.
        for caller, block in (('ci.yml:packages', job(ci, 'packages')),
                              ('ci.yml:nightly-packages', job(ci, 'nightly-packages')),
                              ('nightly.yml:publish', job(nightly, 'publish')),
                              ('nightly-publish.yml:ci', job(locked, 'ci')),
                              ('release.yml:ci', job(release, 'ci'))):
            with self.subTest(caller=caller):
                for name in secret_names:
                    self.assertIn(f'{name}: ${{{{ secrets.{name} }}}}', block)
        for non_package_job in ('changes', 'images', 'contracts', 'contracts-secrets', 'linux', 'sanitizers', 'sanitizer-report', 'stale-caches', 'caches', 'pipewire', 'map-catalog', 'ci', 'cache-report',
                                'branch-images', 'branch-packages', 'branch-catalog'):
            block = job(ci, non_package_job)
            for name in secret_names:
                self.assertNotIn(name, block)

        for name in secret_names:
            self.assertNotIn(name, workflow('ui-catalog.yml'))

        # Only native, arch and appimage build steps receive the secrets; sources/sbom/collect never do.
        for pkg_job in ('native', 'arch', 'appimage'):
            block = job(packages, pkg_job)
            for name in secret_names:
                self.assertIn(f'{name}: ${{{{ secrets.{name} }}}}', block)
        for no_secret_job in ('source-build', 'arch-install', 'appimage-sources', 'appimage-pipewire', 'sbom', 'collect'):
            block = job(packages, no_secret_job)
            for name in secret_names:
                self.assertNotIn(name, block)

        # Native workflow step and helper packaging scripts scrub all vars right after CMake configure.
        self.assertIn('unset PUTGD_GDRIVE_OAUTH_CLIENT_ID PUTGD_GDRIVE_OAUTH_CLIENT_SECRET PUTGD_DROPBOX_APP_KEY', job(packages, 'native'))
        build_arch = (ROOT / 'tools/releases/build-arch.sh').read_text()
        for cmd in ('download-sdk-source.sh', 'provision-sdk.sh', 'provision_runtime.py'):
            self.assertRegex(build_arch, rf'env -u PUTGD_GDRIVE_OAUTH_CLIENT_ID -u PUTGD_GDRIVE_OAUTH_CLIENT_SECRET -u PUTGD_DROPBOX_APP_KEY [^\n]*{re.escape(cmd)}')
        self.assertIn('unset PUTGD_GDRIVE_OAUTH_CLIENT_ID PUTGD_GDRIVE_OAUTH_CLIENT_SECRET PUTGD_DROPBOX_APP_KEY', build_arch)
        self.assertIn('unset PUTGD_GDRIVE_OAUTH_CLIENT_ID PUTGD_GDRIVE_OAUTH_CLIENT_SECRET PUTGD_DROPBOX_APP_KEY',
                      (ROOT / 'tools/releases/build-appimage.sh').read_text())
        arch_py = (ROOT / 'tools/releases/arch.py').read_text()
        self.assertIn("'PUTGD_GDRIVE_OAUTH_CLIENT_SECRET'", arch_py)
        self.assertIn("'PUTGD_DROPBOX_APP_KEY'", arch_py)

        # CMakeLists.txt, cmake/GDrive.cmake and cmake/Dropbox.cmake never cache or pass secrets via -D flags;
        # they write 0600 private worker headers and disable compiler caching for credential-bearing worker targets.
        root_cmake = (ROOT / 'CMakeLists.txt').read_text()
        self.assertIn('unset(${_putgd_oauth_cache_var} CACHE)', root_cmake)
        self.assertIn('PUTGD_DROPBOX_APP_KEY', root_cmake)
        gdrive_cmake = (ROOT / 'cmake/GDrive.cmake').read_text()
        self.assertNotIn('CACHE STRING', gdrive_cmake)
        self.assertNotIn('target_compile_definitions(putgd-gdrive-worker', gdrive_cmake)
        self.assertIn('$ENV{PUTGD_GDRIVE_OAUTH_CLIENT_ID}', gdrive_cmake)
        self.assertIn('$ENV{PUTGD_GDRIVE_OAUTH_CLIENT_SECRET}', gdrive_cmake)
        self.assertIn('GDriveBuiltInOAuth.h', gdrive_cmake)
        self.assertIn('PERMISSIONS OWNER_READ OWNER_WRITE', gdrive_cmake)
        self.assertIn('set_target_properties(putgd-gdrive-worker PROPERTIES CXX_COMPILER_LAUNCHER "")', gdrive_cmake)
        dropbox_cmake = (ROOT / 'cmake/Dropbox.cmake').read_text()
        self.assertNotIn('CACHE STRING', dropbox_cmake)
        self.assertNotIn('target_compile_definitions(putgd-dropbox-worker', dropbox_cmake)
        self.assertIn('$ENV{PUTGD_DROPBOX_APP_KEY}', dropbox_cmake)
        self.assertIn('DropboxBuiltInOAuth.h', dropbox_cmake)
        self.assertIn('PERMISSIONS OWNER_READ OWNER_WRITE', dropbox_cmake)
        self.assertIn('set_target_properties(putgd-dropbox-worker PROPERTIES CXX_COMPILER_LAUNCHER "")', dropbox_cmake)

if __name__ == '__main__':
    unittest.main()
