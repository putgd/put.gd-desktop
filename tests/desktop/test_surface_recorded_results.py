"""Public-map privacy, credential and script-injection guards for recorded results."""
import json
from pathlib import Path
import subprocess
from types import SimpleNamespace

import pytest

from tests.desktop.offline import setUpModule, tearDownModule  # noqa: F401
from tools.lab.surface_map import automated, evidence_results, surface_map

MODEL = surface_map.load_model()
ROW = {'key': 'scroll.sticky', 'interactions': ['scrollbar.auto-scroll'], 'desktop': 'mint-cinnamon-x11', 'package': 'deb',
       'placement': 'guest', 'result': 'passed', 'build': 'v26.1222.9030-nightly', 'commit': '0a1b2c3',
       'at': '2026-12-21T20:00:00Z', 'sentence': 'It works.'}
COULDNT = {**ROW, 'result': 'couldnt-run'}      # which needs no proof


def results(*rows, **more):
    return json.dumps({'schemaVersion': 2, 'campaign': 'test', 'checks': rows or [ROW], **more})


def build(output, *more):
    # With a picture, as the nightly draws it.
    capture = next(filter(None, (c for s in MODEL['surfaces'] for c in surface_map.surface_captures(s, []))))
    catalog = output.parent / 'catalog'
    catalog.mkdir(exist_ok=True)
    (catalog / (capture + '.png')).write_bytes(b'picture')
    assert surface_map.main(['build', '--catalog', str(catalog), '--output', str(output), '--index', *more]) == 0
    return json.loads((output / 'map.json').read_text(encoding='utf-8'))


@pytest.mark.parametrize('recipe,outcome', [
    ('scroll_pane.chrome', 'passed'), ('scroll_dolphin.varied_sizes', 'failed'),
    ('about_website.website_page', 'couldnt-run'), ('appimage_update.whole', 'unexplained'),
])
def test_private_results_rejected_before_warnings_or_publication(tmp_path, monkeypatch, recipe, outcome):
    failed = dict(ROW, recipe='ordinary.sibling', result='failed')
    trial = dict(ROW, recipe=recipe, result=outcome)
    text = (results(failed, unexplained=[evidence_results.proven.fact(trial)]) if outcome == 'unexplained'
            else results(failed, trial))
    path = tmp_path / 'mixed.json'
    path.write_text(text)
    for read in (lambda: evidence_results.parse(path.read_bytes()), lambda: surface_map.load_runs([path], MODEL),
                 lambda: evidence_results.proven.read([path])):
        with pytest.raises(automated.ResultError, match='private trial'):
            read()

    # A separate file with an ordinary failure still reaches the warning list.
    public = tmp_path / 'public.json'
    public.write_text(results(dict(failed, recipe='about_website.website')))
    (tmp_path / 'source.json').write_text(json.dumps(dict(commit='d' * 40, files=[path.name, public.name])))
    warnings = []
    monkeypatch.setattr(evidence_results, 'warn', warnings.append)
    rows, source, failures = evidence_results.load(tmp_path, MODEL)
    assert source['skipped'] == [path.name]
    assert [r['recipe'] for r in failures] == ['about_website.website']
    assert all(name not in str((rows, warnings)) for name in (recipe, failed['recipe']))

    monkeypatch.setenv('PUTGD_MAP_KEPT', str(tmp_path / 'kept'))
    monkeypatch.setattr(evidence_results.proven, 'hold', lambda *_: pytest.fail('derived a held result'))
    with pytest.raises(automated.ResultError, match='private trial'):
        evidence_results.publish([public, path], dry_run=True)


def test_private_controller_checked_before_copying_a_record(tmp_path, monkeypatch):
    path = tmp_path / 'results.json'
    path.write_text(results(dict(ROW, recipe='events.update_links', result='failed')))
    folder = tmp_path / 'trial'
    folder.mkdir()
    (folder / 'private-plan.json').touch()
    alias = folder / path.name
    alias.symlink_to(path)
    monkeypatch.setenv('PUTGD_MAP_KEPT', str(tmp_path / 'kept'))
    published = []

    def record(command):
        assert '--dry-run' in command
        published.append(json.loads((Path(command[3]) / path.name).read_bytes()))
        return subprocess.CompletedProcess(command, 0)

    monkeypatch.setattr(evidence_results, 'subprocess', SimpleNamespace(run=record))
    with pytest.raises(automated.ResultError, match='private controller'):
        evidence_results.publish([alias], dry_run=True)
    assert not published
    assert evidence_results.publish([path], dry_run=True) == 0
    document, = published
    assert not document['checks']
    assert document['unexplained'] == [evidence_results.proven.fact(dict(ROW, recipe='events.update_links'))]


def test_text_of_a_result_cannot_end_the_data_or_start_a_script(tmp_path):
    folder = tmp_path / 'fetched'
    folder.mkdir()
    text = '<!--<script></script><img src=x onerror=alert(1)>'
    (folder / 'a.json').write_text(results({**COULDNT, 'sentence': text}), encoding='utf-8')
    (folder / 'source.json').write_text(json.dumps({'commit': 'a' * 40, 'files': ['a.json']}), encoding='utf-8')
    drawn = build(tmp_path / 'map', '--results', str(folder), '--rules', 'b' * 40)['automation']
    assert drawn['results'][0]['sentence'] == text and drawn['source']['rules'] == 'b' * 40
    page = (tmp_path / 'map/index.html').read_text(encoding='utf-8')
    assert 'onerror=alert' in page and '<img src=x' not in page and '<!--<script' not in page


def test_only_our_own_whole_names_may_hold_the_word_credential():
    named = [(name, iid) for iid, names in automated.recipes()[0].items() for name in names if 'credential' in name + iid]
    assert {name for name, _ in named} == {'destinations_effects.typed_keys', 'history_links.unlock_for_a_link', *('destinations.' + n for n in (
        'add_credentials', 'cli_credentials_refused', 'credential_mode', 'unlock_credentials'))}
    for name, iid in named:
        assert evidence_results.parse(results({**ROW, 'recipe': name, 'interactions': [iid]}).encode())
    name, iid = named[0]
    refused = [{'sentence': 'It read %s.' % name}, {'sentence': name}, {'sentence': 'It shows the credential.'}, {'key': name}, {'key': iid},
               {'recipe': iid}, {'interactions': [name]}, {'recipe': 'destinations.lost_credentials'}, {'interactions': ['destinations.lost-credentials']},
               {'recipe': name + '.x'}, {'recipe': 'x' + name}, {'interactions': [iid + ' ']}, {'interactions': [iid, iid + '2']},
               {'recipe': name.upper()}]
    for change in refused:
        with pytest.raises(automated.ResultError, match='private text'):
            evidence_results.parse(results({**ROW, **change}).encode())
    with pytest.raises(automated.ResultError, match='private text'):
        evidence_results.parse(results(campaign='credential run').encode())


def test_every_other_private_text_is_still_refused_in_our_own_names(monkeypatch):
    for text in ('on.k72', 'at.192.0.2.7', 'x@y.z'):
        names = {'key': set(), 'recipe': {text}, 'interactions': {text}}
        monkeypatch.setattr(automated, 'public_names', lambda: names)
        assert automated.private_text({**ROW, 'recipe': text}) and automated.private_text({**ROW, 'interactions': [text]})


@pytest.mark.parametrize('private', ['on k72', '/home/someone/x', '192.0.2.7', 'credential'])
def test_a_field_of_the_wrong_type_hides_nothing(private):
    for field in ('interactions', 'key', 'recipe'):
        for value in (private, {'x': private}, {private: 1}, [private], [[private]], [{'x': private}], [None, 1, private]):
            assert automated.private_text({**ROW, field: value}), (field, value)
        for value in (None, 7, [], {}, [None, 1]):
            assert not automated.private_text({**ROW, field: value})
