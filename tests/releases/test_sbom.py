"""SBOM policy classification, scoped CVE acceptances, expiry dates and tool lock (#420)."""
import copy
import datetime
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/releases'))
import sbom


class Policy(unittest.TestCase):
    def finding(self, **values):
        return {'id': 'CVE-2026-1', 'severity': 'High', 'aliases': [], 'component': 'libpng', 'version': '1.6.47',
                'origin': 'bundled', 'fixState': 'fixed', 'fixedIn': ['1.6.56'], 'package': 'appimage', **values}

    def policy(self, ignore=()):
        return {'schemaVersion': 1, 'severities': ['Critical', 'High'], 'requireFix': True,
                'block': {'development': False, 'nightly': False, 'stable': True}, 'ignore': list(ignore)}

    def test_only_fixable_serious_bundled_findings_flag_and_stable_blocks(self):
        today = datetime.date(2026, 10, 23)
        items = [self.finding(), self.finding(id='CVE-2026-2', fixState='not-fixed', fixedIn=[]),
                 self.finding(id='CVE-2026-3', severity='Medium'), self.finding(id='CVE-2026-4', origin='distro'),
                 self.finding(id='CVE-2026-5', origin='bundled-distro')]
        self.assertFalse(sbom.classify(items, self.policy(), 'nightly', today))
        self.assertEqual([item['status'] for item in items], ['flagged', 'reported', 'reported', 'reported', 'flagged'])
        self.assertTrue(sbom.classify(items, self.policy(), 'stable', today))
        self.assertEqual(items[0]['status'], 'blocking')

    def test_accepted_findings_until_expiry_by_id_or_alias(self):
        rule = {'id': 'CVE-2026-1', 'component': 'libpng', 'reason': 'decoder not built', 'expires': '2026-11-01'}
        items = [self.finding(), self.finding(id='GHSA-xxxx', aliases=['CVE-2026-1']), self.finding(component='sqlite')]
        sbom.classify(items, self.policy([rule]), 'stable', datetime.date(2026, 10, 23))
        self.assertEqual([item['status'] for item in items], ['accepted until 2026-11-01', 'accepted until 2026-11-01', 'blocking'])
        sbom.classify(items, self.policy([rule]), 'stable', datetime.date(2026, 11, 2))
        self.assertEqual(items[0]['status'], 'blocking (acceptance expired 2026-11-01)')

    def test_policy_requires_reason_and_expiry(self):
        with tempfile.TemporaryDirectory() as work:
            path = Path(work) / 'policy.json'
            for rule in ({'id': 'CVE-1', 'component': 'x', 'expires': '2026-11-01'},
                         {'id': 'CVE-1', 'component': 'x', 'reason': ' ', 'expires': '2026-11-01'},
                         {'id': 'CVE-1', 'component': 'x', 'reason': 'r', 'expires': 'soon'}):
                path.write_text(json.dumps(self.policy([rule])))
                with self.assertRaises(ValueError):
                    sbom.load_policy(path)

    def test_policy_requires_complete_upstream_advisory_acceptances(self):
        complete = {'id': 'GHSA-1', 'component': 'bun', 'version': '1.4.4', 'helperSha256': 'a' * 64, 'reason': 'r',
                    'expires': '2027-01-15', 'issue': 1, 'evidence': 'packaging/sbom/dispositions/1.json'}
        with tempfile.TemporaryDirectory() as work:
            path = Path(work) / 'policy.json'
            for rule in ([{k: v for k, v in complete.items() if k != key} for key in complete]
                         + [{**complete, 'reason': ' '}, {**complete, 'expires': 'soon'}, {**complete, 'scope': 'any'},
                            {**complete, 'helperSha256': 'A' * 64}, {**complete, 'issue': '1'},
                            {**complete, 'evidence': '../secret.json'}]):
                path.write_text(json.dumps({**self.policy([]), 'upstreamAdvisories': [rule]}))
                with self.subTest(rule=rule), self.assertRaises(ValueError):
                    sbom.load_policy(path)
            path.write_text(json.dumps({**self.policy([]), 'upstreamAdvisories': [complete]}))
            self.assertEqual(sbom.load_policy(path)['upstreamAdvisories'], [complete])

    def scoped_policy(self):
        policy = self.policy([{'id': 'CVE-2026-1', 'component': 'libpng', 'reason': 'synthetic audited build',
                               'expires': '2027-01-21', 'scope': 'audited'}])
        policy['schemaVersion'] = 2
        policy['scopes'] = {'audited': {'package': 'appimage', 'component': 'libpng', 'version': '1.6.47',
                                       'properties': {'putgd:commit': 'a' * 40, 'putgd:filesSha256': 'b' * 64,
                                                      'putgd:toolsAbsent': 'true'}}}
        return policy

    def test_scoped_acceptance_is_bound_to_package_version_commit_and_actual_build(self):
        policy = self.scoped_policy()
        props = policy['scopes']['audited']['properties']
        original = self.finding(properties=props.copy())
        cases = [self.finding(properties=props.copy(), package='debian13'),
                 self.finding(properties=props.copy(), version='1.6.48'), self.finding(),
                 self.finding(properties=props.copy(), id='CVE-2026-NEW')]
        for key, value in [('putgd:commit', 'c' * 40), ('putgd:filesSha256', 'd' * 64), ('putgd:toolsAbsent', 'false')]:
            cases.append(self.finding(properties={**props, key: value}))
        sbom.classify([original, *cases], policy, 'stable', datetime.date(2026, 10, 24))
        self.assertEqual(original['status'], 'accepted until 2027-01-21')
        self.assertEqual(original['acceptance']['scope'], 'audited')
        self.assertTrue(all(item['status'].startswith('blocking') for item in cases))
        sbom.classify([original], policy, 'stable', datetime.date(2027, 1, 22))
        self.assertEqual(original['status'], 'blocking (acceptance expired 2027-01-21)')
        self.assertNotIn('acceptance', original)

    def test_scoped_policy_rejects_incomplete_or_mismatched_guards(self):
        with tempfile.TemporaryDirectory() as work:
            path = Path(work) / 'policy.json'
            mutations = [lambda p: p['ignore'][0].update(scope='unknown'),
                         lambda p: p.update(schemaVersion=1),
                         lambda p: p['ignore'][0].pop('scope'),
                         lambda p: p['scopes']['audited'].pop('version'),
                         lambda p: p['scopes']['audited'].update(component='ffmpeg'),
                         lambda p: p['scopes']['audited']['properties'].pop('putgd:filesSha256'),
                         lambda p: p['scopes']['audited']['properties'].update({'putgd:commit': 'not-a-commit'})]
            for mutate in mutations:
                policy = copy.deepcopy(self.scoped_policy())
                mutate(policy)
                path.write_text(json.dumps(policy))
                with self.subTest(policy=policy), self.assertRaises(ValueError):
                    sbom.load_policy(path)

    def test_findings_take_scope_evidence_from_sbom_not_scanner_claims(self):
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            bom, scan = root / 'bom.json', root / 'scan.json'
            props = self.scoped_policy()['scopes']['audited']['properties']
            bom.write_text(json.dumps({'metadata': {'component': {'properties': [{'name': 'putgd:label', 'value': 'appimage'}]}},
                                       'components': [sbom.component('libpng', '1.6.47', 'pkg:generic/libpng@1.6.47', 'bundled',
                                                                      properties=list(props.items()))]}))
            scan.write_text(json.dumps({'matches': [{'artifact': {'name': 'libpng', 'version': '1.6.47',
                                                                  'properties': {'putgd:filesSha256': 'forged'}},
                                                     'vulnerability': {'id': 'CVE-2026-1', 'severity': 'High'}}]}))
            self.assertEqual(sbom.findings(bom, scan)[0]['properties']['putgd:filesSha256'], props['putgd:filesSha256'])

    def test_repository_policy_and_tool_lock_are_valid(self):
        policy = sbom.load_policy()
        self.assertEqual(policy['schemaVersion'], 2)
        self.assertTrue(policy['block']['stable'])
        self.assertTrue(policy['requireFix'])
        self.assertEqual(policy['severities'], ['Critical', 'High'])
        self.assertFalse(policy['block']['nightly'])
        evidence = json.loads((sbom.ROOT / 'packaging/sbom/dispositions/511.json').read_text())
        self.assertEqual(evidence['scopeFingerprints'], policy['scopes'])
        inputs = json.loads((sbom.ROOT / 'packaging/appimage/tools.lock.json').read_text())['buildInputs']
        for scope in policy['scopes'].values():
            if scope['component'] in ('harfbuzz', 'sqlite'):
                # Embedded in the official Qt binaries: bound to the locked Qt and its qtbase commit.
                item = next(item for item in inputs['qtLicenseSources'] if item['repository'].endswith('/qtbase.git'))
                self.assertEqual(evidence[scope['component']]['qt'], inputs['qt'], 'Qt changes require embedded disposition reassessment')
                self.assertEqual(item['release'], inputs['qt'])
                self.assertEqual(scope['version'], evidence[scope['component']]['version'])
                self.assertEqual(scope['properties']['putgd:commit'], evidence[scope['component']]['qtSource']['commit'])
            else:
                item = inputs[scope['component']]
                self.assertEqual(scope['version'], item['release'])
            self.assertEqual(scope['properties']['putgd:commit'], item['commit'])
        if any(scope['component'] == 'ffmpeg' for scope in policy['scopes'].values()):
            configure = json.loads((sbom.ROOT / 'packaging/appimage/media.json').read_text())['ffmpeg']['configure']
            self.assertEqual(evidence['ffmpeg']['configuredComponents'], configure,
                             'FFmpeg configure changes require disposition reassessment')
        for entry in policy['ignore']:
            self.assertIn(entry['scope'], policy['scopes'])
            self.assertEqual(entry['evidence'], 'packaging/sbom/dispositions/511.json')
        bun = json.loads((sbom.ROOT / 'tools/proton/runtime-lock.json').read_text())['bunVersion']
        for entry in policy.get('upstreamAdvisories', []):
            # An acceptance names one embedded Bun; a Bun change must remove or reassess it.
            self.assertEqual((entry['component'], entry['version']), ('bun', bun))
            helper = json.loads((sbom.ROOT / 'tools/proton/notices/SOURCES.json').read_text())['helperSha256']
            self.assertEqual(entry['helperSha256'], helper, 'A helper change requires advisory reassessment')
            evidence = json.loads((sbom.ROOT / entry['evidence']).read_text())
            self.assertEqual((evidence['id'], evidence['version'], evidence['method']['helperSha256']),
                             (entry['id'], entry['version'], entry['helperSha256']))
        lock = json.loads(sbom.TOOLS_LOCK.read_text())
        self.assertEqual({tool['name'] for tool in lock['tools']}, {'syft', 'grype'})
        for tool in lock['tools']:
            self.assertRegex(tool['sha256'], r'^[0-9a-f]{64}$')
            self.assertTrue(tool['url'].startswith('https://github.com/' + tool['repository'] + '/releases/download/' + tool['release'] + '/'))

    def test_tracking_issue_updates_closes_and_deduplicates_against_stable(self):
        tag, url = 'v27.102.13430-nightly', 'https://github.com/putgd/put.gd-desktop/actions/runs/53285866520'
        flagged = self.finding(id='CVE-2026-159452', component='sqlite', version='3.54.1', fixedIn=['3.55.0'], status='flagged')
        reported = self.finding(id='CVE-2026-151019', component='ffmpeg', version='9.1', fixState='not-fixed', fixedIn=[], status='reported')
        summary = ('| ID | Severity | Component | Version | Fixed in | Origin | Packages | Status |\n'
                   '| --- | --- | --- | --- | --- | --- | --- | --- |\n'
                   '| CVE-2026-159452 | High | sqlite | 3.54.1 | 3.55.0 | bundled | appimage | flagged |\n'
                   '| CVE-2026-151019 | High | ffmpeg | 9.1 |  | bundled | appimage | reported |\n')
        report = {'releaseTag': tag, 'findings': [flagged, reported]}
        created = sbom.plan_issue('nightly', tag, report, summary, url, [])
        self.assertEqual((created['action'], created['title'], created['labels']),
                         ('create', 'Nightly: bundled components with fixed critical or high CVEs', ['area: packaging']))
        for token in ('CVE-2026-159452', 'sqlite', '3.54.1', '3.55.0', 'appimage'):
            self.assertIn(token, created['body'])
        open_nightly = [{'number': 5000, 'title': created['title'], 'body': created['body']}]
        self.assertEqual(sbom.plan_issue('nightly', tag, report, summary, url, open_nightly)['action'], 'update')
        # A reported-only row in a stable issue never suppresses a flagged nightly finding; a flagged one does.
        stable_reported = [{'number': 4759, 'title': 'Stable v27.101.13331: bundled components with fixed critical or high CVEs',
                            'body': summary.replace('| flagged |', '| reported |')}]
        self.assertEqual(sbom.plan_issue('nightly', tag, report, summary, url, stable_reported)['action'], 'create')
        stable_flagged = [{'number': 4759, 'title': 'Stable v27.101.13331: bundled components with fixed critical or high CVEs',
                           'body': summary}]
        self.assertEqual(sbom.plan_issue('nightly', tag, report, summary, url, stable_flagged)['action'], 'noop')
        self.assertEqual(sbom.plan_issue('nightly', tag, report, summary, url, open_nightly + stable_flagged)['action'], 'close')
        clean = {'releaseTag': 'v27.103.13440-nightly', 'findings': [reported]}
        self.assertEqual(sbom.plan_issue('nightly', 'v27.103.13440-nightly', clean, '', url, open_nightly)['action'], 'close')
        self.assertEqual(sbom.plan_issue('stable', 'v27.101.13331', {'releaseTag': 'v27.101.13331', 'findings': [flagged]},
                                         summary, url, [])['labels'], ['area: packaging', 'needs-patrick'])
        self.assertEqual(sbom.plan_issue('stable', 'v27.101.13331', {'releaseTag': 'v27.101.13331', 'findings': []},
                                         '', url, stable_flagged)['action'], 'update')
        with self.assertRaises(ValueError):
            sbom.plan_issue('nightly', 'v27.102.99999-nightly', report, summary, url, [])


if __name__ == '__main__':
    unittest.main()
