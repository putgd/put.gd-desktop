"""Prepare a disposable checkout of the map's pin with this desktop's inputs.

The pin must stay pristine for the isolated registry reader. The working copy
needs a real HEAD for git archive and the gate's classifier provenance tests.
"""
import argparse
import io
import os
from pathlib import Path
import subprocess
import sys
import tarfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from tools.maintenance import harness  # noqa: E402
from tools.ci import catalog_policy  # noqa: E402

MAP = 'tools/lab/surface_map'
MAP_INPUTS = (MAP, 'packaging/linux/putgd.svg', 'tools/maintenance/harness.py', 'tools/ci/redraw.py')
# Only the recorded-results suite carries additional desktop privacy checks.
# The release and front-page tests run unchanged from the verified pin.
MAP_TESTS = ('tests/desktop/test_surface_recorded_results.py',)
FRONT_PAGE = (
    'build.py', 'page.js', 'page.css', 'page.html', 'preview.png',
    'fonts/IBMPlexMono-Regular.woff2', 'fonts/IBMPlexSans-Medium.woff2',
    'fonts/IBMPlexSans-Regular.woff2', 'fonts/IBMPlexSans-SemiBold.woff2', 'fonts/SOURCE.md',
)
CONTRACT_INPUTS = (
    *MAP_TESTS, 'tests/maintenance', 'tools/maintenance', 'conftest.py', 'pytest.ini',
    'tests/__init__.py', 'tests/performance/text/score.py', 'tools/mcp/uv.lock',
    'packaging/appimage/host-libraries.json',
    'tests/fixtures/tray/lane-menu.txt', 'config/development.example.json',
    'src/*.cpp', 'src/strings/en/*.toml', 'tools/diagnostics/check_socket_paths.py',
    'tools/ci/images/provision.sh', '.github/workflows/map-redraw.yml',
    '.github/workflows/nightly.yml', 'flake.nix', 'tools/lab/nixos66/nightly-image.nix',
    'tools/lab/putgd-map-round.service',
)


def stage_front_page(pinned, desktop):
    # Bare desktop archives must still draw the same page without a checkout.
    # Only move these files from the disposable pin, never a whole directory.
    for name in FRONT_PAGE:
        source, target = pinned / name, desktop / name
        for path in (source, target):
            if not path.is_file() or path.resolve() != path or path.stat().st_mode & 0o111:
                raise ValueError('Expected a regular front-page file: ' + name)
        if source.read_bytes() != target.read_bytes():
            raise ValueError('Desktop and harness front pages differ: ' + name)
    for name in FRONT_PAGE:
        (pinned / name).replace(desktop / name)


def prepare(pin, tree, *, contracts=False):
    harness.verify(pin)
    harness.checkout(tree, pin)
    tree = tree.resolve()
    # A deleted rule, coverage file or signature must not reappear from the
    # older snapshot. Move only the disposable checkout's copy out of the way.
    unused = (tree / MAP).rename(tree / '.git/unused-map')
    inputs = MAP_INPUTS + (CONTRACT_INPUTS if contracts else ())
    # Only tracked files from the selected desktop commit. Never copy its Git
    # configuration, caches, build output or whole lab and test directories.
    git = ['git', '--no-replace-objects']
    commit = subprocess.check_output([*git, 'rev-parse', '--verify', 'HEAD'], cwd=ROOT, text=True).strip()
    data = subprocess.check_output([*git, 'archive', commit, '--', *inputs], cwd=ROOT)
    with tarfile.open(fileobj=io.BytesIO(data)) as archive:
        if any(not (member.isfile() or member.isdir()) for member in archive):
            raise ValueError('Expected regular desktop inputs')
        archive.extractall(tree, filter='data')
    stage_front_page(unused / 'towers', tree / MAP / 'towers')

    # A guest or physical receipt names a file of the desktop rules commit.
    # Carry just its identity, never the old driver, into the newer harness.
    versions = subprocess.check_output([*git, 'ls-tree', '-r', '--format=%(path)@%(objectname)',
                                        commit, '--', 'tools/lab'], cwd=ROOT)
    (tree / MAP / 'desktop-blobs.txt').write_bytes(versions)
    (tree / '.git/desktop-commit').write_text(commit)


def check_catalog(pin, tree, catalog):
    commit = catalog_policy.verify(ROOT, pin)
    if (tree / '.git/desktop-commit').read_text() != commit:
        raise ValueError('Catalog and map require the same desktop commit')
    env = {'PATH': os.environ['PATH'], 'PUTGD_MAP_HARNESS': str(pin)}
    subprocess.run([sys.executable, '-I', '-B', '-S', tree / MAP / 'surface_map.py',
                    'check', '--catalog', catalog], env=env, check=True)
    # Only the verified pin on the isolated interpreter's import path. The
    # gate reads the app's Git objects directly without importing app code.
    harness.verify(pin)
    subprocess.run([sys.executable, '-I', '-B', '-S', '-c',
                    'import os, sys; sys.path.insert(0, os.getcwd()); '
                    'from tools.lab.surface_driver import gate; sys.exit(gate.main())',
                    'check-build-catalog', catalog, '--repository', ROOT, '--build', commit],
                   cwd=pin, env=env, check=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('pin', type=Path)
    parser.add_argument('tree', type=Path)
    parser.add_argument('--contracts', action='store_true')
    parser.add_argument('--catalog', type=Path)
    args = parser.parse_args()
    pin, tree = args.pin.absolute(), args.tree.absolute()
    prepare(pin, tree, contracts=args.contracts)
    if args.catalog:
        check_catalog(pin, tree, args.catalog.absolute())
