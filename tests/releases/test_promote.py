"""Promotion pull requests carry nightly's CHANGELOG.md section as [Unreleased] (#217, #373).

The stable version, the merge commit's UTC date and count, exists only after the
merge; --finalize names the section once that release is published.
"""
import datetime
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools/releases'))
import quiet_git  # noqa: F401  (disables git background maintenance, #99)
import promote

# Every fixture commit is made 2026-10-20 12:00 UTC, so versions are 26.1020.N.
ENV = dict(os.environ, GIT_AUTHOR_NAME='Fixture', GIT_AUTHOR_EMAIL='fixture@example.invalid',
           GIT_COMMITTER_NAME='Fixture', GIT_COMMITTER_EMAIL='fixture@example.invalid',
           GIT_AUTHOR_DATE='2026-10-20T12:00:00Z', GIT_COMMITTER_DATE='2026-10-20T12:00:00Z')
REPO = 'fixture/putgd'
TODAY = datetime.date(2026, 10, 21)
METADATA = {3: {'labels': [], 'closes': [11]}, 4: {'labels': ['bug'], 'closes': [12]},
            5: {'labels': [], 'closes': []}, 6: {'labels': [], 'closes': []}}


class Promotion(unittest.TestCase):
    def setUp(self):
        # promote.py commits the changelog with the operator's own git identity.
        identity = patch.dict(os.environ, {key: ENV[key] for key in ENV if key.startswith('GIT_')})
        identity.start()
        self.addCleanup(identity.stop)
        self.temporary = tempfile.TemporaryDirectory(prefix='pgpromote-')
        self.addCleanup(self.temporary.cleanup)
        top = Path(self.temporary.name)
        self.origin, self.root = top / 'origin.git', top / 'work'
        subprocess.run(['git', 'init', '-q', '--bare', str(self.origin)], check=True)
        subprocess.run(['git', 'clone', '-q', str(self.origin), str(self.root)], check=True,
                       capture_output=True)
        self.commit('project(putgd LANGUAGES CXX)\n', 'base')
        self.git('branch', '-M', 'main')
        self.git('push', '-q', 'origin', 'main', 'main:nightly')

    def git(self, *args):
        return subprocess.check_output(['git', '-C', str(self.root), *args], text=True, env=ENV).strip()

    def commit(self, cmake, message):
        (self.root / 'CMakeLists.txt').write_text(cmake)
        self.git('add', '.')
        self.git('commit', '-qm', message)

    def pull(self, number, title):
        branch = f'claude/change-{number}'
        self.git('checkout', '-q', '-b', branch)
        with (self.root / 'history.txt').open('a') as stream:
            stream.write(title + '\n')
        self.git('add', 'history.txt')
        self.git('commit', '-qm', title)
        self.git('checkout', '-q', 'nightly')
        self.git('merge', '-q', '--no-ff', branch, '-m', f'Merge pull request #{number} from fixture/{branch}',
                 '-m', title)

    def nightly(self):
        self.git('checkout', '-q', '-b', 'nightly', 'origin/nightly')
        self.pull(3, 'feat: reorder destinations in Settings (#11)')
        self.pull(4, 'History: keep the selection (#12)')
        self.pull(5, 'Recording: keep the bar on its screen')
        self.pull(6, 'docs: explain the release flow')
        self.git('push', '-q', 'origin', 'nightly')

    def plan(self, metadata=METADATA, released=None):
        return promote.plan(self.root, repository=REPO, released=released,
                            lookup=lambda repository, numbers: {n: metadata[n] for n in numbers if n in metadata})


    def test_nothing_to_promote_is_refused(self):
        with self.assertRaisesRegex(ValueError, 'nothing to promote'):
            self.plan()

    def release(self):
        """Promote nightly into main and tag the merge commit's stable version, as release.yml does."""
        self.git('checkout', '-q', 'main')
        self.git('merge', '-q', '--no-ff', 'nightly', '-m', 'Merge pull request #7 from fixture/nightly',
                 '-m', 'release: promote nightly')
        tag = 'v' + promote.nightly_version(self.root, 'HEAD')
        self.git('tag', tag)
        self.git('push', '-q', 'origin', 'main', tag)
        self.git('checkout', '-q', 'nightly')
        return tag

    def test_stable_notes_fit_a_github_release_and_prefer_the_curated_changelog(self):
        def stable(text, message):
            (self.root / 'CHANGELOG.md').write_text(text)
            self.commit(message, message)
            tag = 'v' + promote.nightly_version(self.root, 'HEAD')
            self.git('tag', tag)
            return tag, promote.changelog.section(self.root, tag, REPO, lookup=None)

        pulls = [(number, 'A synthetic change ' + 'x' * 80) for number in range(1000, 2100)]
        with patch.object(promote.changelog, 'merged_pulls', return_value=pulls):
            _, notes = stable('# Changelog\n', 'first')
            self.assertLess(len(notes), 120000)  # GitHub refuses 125,000; publish.py adds the installer notes
            self.assertIn('too long for a release page', notes)
            self.assertIn('## Downloads and sources', notes)
            curated = ('# Changelog\n\n## [Unreleased]\n\n### Added\n\n- Curated [entry](docs/a.md)\n\n'
                       '## [26.1]\n\n- Old\n')
            tag, notes = stable(curated, 'second')
            self.assertIn(f'### Added\n\n- Curated [entry](https://github.com/{REPO}/blob/{tag}/docs/a.md)\n\n'
                          '## Downloads and sources\n\nFull comparison:', notes)
            self.assertNotIn('synthetic change', notes)
            self.assertNotIn('Old', notes)
            # A hotfix still carries the section of the release before it.
            self.assertNotIn('Curated', stable(curated, 'hotfix')[1])

    def finalize(self, tag, released=None):
        return promote.finalize(self.root, tag, repository=REPO, today=TODAY, released=released or (lambda r: {tag}),
                                lookup=lambda repository, numbers: {n: METADATA[n] for n in numbers if n in METADATA})


    def test_finalize_needs_a_published_calendar_stable_release(self):
        self.nightly()
        tag = self.release()
        with self.assertRaisesRegex(ValueError, 'is not published'):
            self.finalize(tag, released=lambda repository: set())
        for other in ('v26.1020.10-nightly', 'v0.1.1'):
            with self.subTest(tag=other), self.assertRaisesRegex(ValueError, 'not a calendar stable release'):
                self.finalize(other)


if __name__ == '__main__':
    unittest.main()
