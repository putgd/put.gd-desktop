#!/usr/bin/env python3
"""Select CI jobs from a pull request's changed paths.

The contracts job always runs. `build` selects the Linux test matrix; `packages` selects the native/AppImage package builds;
`sanitizers` selects the clang ASan/UBSan contract jobs, and `scroll` keeps the job that
only tests the scroll tracker; `pipewire` selects
the AppImage pipewiresrc check against a PipeWire 1.6 daemon; `catalog` renders the UI catalog and
checks the map against it, as each nightly does.
Any path not explicitly known to be build-neutral selects `build`, so a new
directory is tested by default. Push, schedule, dispatch and called runs
select everything unless a nightly explicitly reuses successful source CI for the exact commit.
A manual run with --sanitizers-only (ci.yml's full_sanitizers input) selects only
`sanitizers`, the contracts job aside.
"""
import argparse
import json
import os
from pathlib import PurePosixPath
import subprocess

# Prose read by people and agents only. Packaged or exported docs are listed in
# PACKAGING_FILES below because they reach the curated source archive.
DOCUMENTATION_PREFIXES = ('docs/',)
DOCUMENTATION_FILES = frozenset({'README.md', 'AGENTS.md', 'CLAUDE.md', 'CHANGELOG.md'})

# Python and lab inputs that no compiled target, CTest registration or package
# reads. Contracts always check the map pin and the desktop-specific suites.
# Keep the pin reader here. The staging code under tools/ci/ retains full CI.
CONTRACT_PREFIXES = ('tools/lab/', 'tools/maintenance/', 'tools/mcp/', 'tools/git-hooks/',
                     'tests/ci/', 'tests/releases/', 'tests/maintenance/')
CONTRACT_SUFFIXES = {'tests/desktop': ('.py', '.yaml'), 'tests/performance': ('.py',)}
# The MCP helper needs no compiling, but its tests run against the built app in the linux job.
# It stays in CONTRACT_PREFIXES too: the sanitizer, scroll, package and Nix jobs don't read it.
MCP_PREFIX = 'tools/mcp/'
# Dependency-bot settings and the contracts job's secret-scan allowlist.
CONTRACT_FILES = frozenset({'.github/renovate.json', '.github/dependabot.yml', '.gitleaks.toml'})

# On pull requests into nightly these select less than their folder does; every push runs everything.
# No linux, sanitizer or package job reads the first group: only contracts, the workflows that never
# run on a pull request, and CI's own bookkeeping do. test_changes.py checks that.
PR_CONTRACT_FILES = frozenset({
    '.github/workflows/map-redraw.yml', '.github/workflows/nightly.yml', '.github/workflows/nix.yml',
    '.github/workflows/release.yml', '.github/workflows/ui-catalog.yml', 'tools/ci/branch_package_images.py',
    'tools/ci/cache_prune.py', 'tools/ci/cache_report.py', 'tools/ci/catalog-policy.json',
    'tools/ci/catalog_policy.py', 'tools/ci/changes.py', 'tools/ci/check_catalog_inventory.py',
    'tools/ci/check_catalog_render.py', 'tools/ci/check_docs.py', 'tools/ci/check_layers.py',
    'tools/ci/check_test_waits.py', 'tools/ci/contracts.py', 'tools/ci/harness_tree.py', 'tools/ci/redraw.py',
    'tools/ci/reuse_ci.py', 'tools/ci/sanitize_gitleaks_sarif.py', 'tools/ci/stress_suite.py',
    'tools/ci/test-waits-allowlist.json',
    # Prose that the source archive also carries.
    'docs/release/build.md', 'docs/user/proton-drive.md'})
# How the test jobs run CTest and build their own SDK.
PR_TEST_FILES = frozenset({
    'tools/ci/ctest-resources.json', 'tools/ci/ctest_cpu_profile.py', 'tools/ci/ctest_preflight.py',
    'tools/ci/ctest_retry.py', 'tools/ci/flake_ledger.py', 'tools/ci/provision-linux-sdk.sh',
    'tools/ci/provision-qt-asan.sh'})
# These do nothing on Linux unless BUILD_TESTING is on, and the packages and the flake turn it off.
PR_TEST_CMAKE = frozenset('cmake/' + name + '.cmake' for name in (
    'TestsPlatform', 'TestsHelpers', 'TestsGui', 'TestsUpdate', 'TestsNativeSession', 'TestsS3',
    'TestsContracts', 'TestsGnome', 'TestsRecordingService', 'TestsDiagnostics', 'TestsScroll',
    'TestsHistoryUploads', 'B2Tests', 'HttpTests', 'DavTests', 'SftpTests', 'GcsTests', 'GDriveTests',
    'DropboxTests', 'UguuTests', 'CatboxTests', 'ImgurTests'))
PR_NARROWED = PR_CONTRACT_FILES | PR_TEST_FILES | PR_TEST_CMAKE

# Inputs to the package builders, the curated source archive or CI itself.
# The file-manager plugins are checked only in the package builds (#1105).
PACKAGING_PREFIXES = ('packaging/', 'tools/releases/', 'tools/proton/', 'tools/ci/',
                      'cmake/', 'integrations/', '.github/workflows/', '.github/actions/', 'src/filemanager/')
PACKAGING_FILES = frozenset({'CMakeLists.txt', 'CMakePresets.json', 'LICENSE',
                             'THIRD_PARTY_NOTICES.md', '.gitignore',
                             'tools/verify_dependencies.py',
                             'docs/release/build.md', 'docs/user/proton-drive.md'})


# The core and application libraries, their C++ tests and the build definitions
# that compile them. The clang ASan/UBSan job runs only for these.
SANITIZER_PREFIXES = ('src/core/', 'src/app/', 'src/ipc/', 'tests/unit/', 'tests/integration/',
                      'tests/fixtures/', 'tests/fuzz/', 'tests/sanitizer/', 'cmake/', 'tools/ci/',
                      '.github/actions/sanitizers/')
SANITIZER_FILES = frozenset({'CMakeLists.txt', 'CMakePresets.json', '.github/workflows/ci.yml'})

# What test_scroll_tracker is built from: its sources, everything they include, its recorded data and
# the string library it links. Its sanitizer job, scroll-1, runs nothing else.
# test_changes.py works this out again from CMake and the sources, and fails when a file is missing.
SCROLL_PREFIXES = ('src/core/Scroll',)
SCROLL_FILES = frozenset({
    'src/core/MovingScreen.cpp', 'src/core/MovingScreen.h', 'src/core/SideStep.cpp', 'src/core/SideStep.h',
    'src/core/UnevenLines.cpp', 'src/core/UnevenLines.h', 'src/record/ScrollPointerHistory.h',
    'src/record/ScrollSession.cpp', 'src/record/ScrollSession.h', 'tests/unit/test_scroll_tracker.cpp',
    'tests/fixtures/scroll-chat-first-step.qz', 'tests/fixtures/scroll-video-step.qz',
    # The string library and the log it writes to.
    'src/core/ByteSize.cpp', 'src/core/ByteSize.h', 'src/core/CrashRecord.cpp', 'src/core/CrashRecord.h',
    'src/core/Error.h', 'src/core/ImageTypes.cpp', 'src/core/ImageTypes.h', 'src/core/Log.cpp', 'src/core/Log.h',
    'src/core/Recovery.cpp', 'src/core/Recovery.h', 'src/core/RunMarker.cpp', 'src/core/RunMarker.h',
    'src/core/SaveFile.h', 'src/core/Strings.cpp', 'src/core/Strings.h', 'src/core/StringsList.cpp',
    'src/core/StringsList.h', 'src/strings/en/core.toml', 'src/strings/en/record.toml'})

# The pipewire job links the AppImage's pipewiresrc, with the recorder's
# properties from src/record, to compositor-like screen casts (#144). Any
# packaging change selects it too, with that run's own AppImage. Its scripts
# are read by that job alone, so they don't select `build`.
PIPEWIRE_CHECK_PREFIXES = ('tests/native/pipewire/',)
PIPEWIRE_PREFIXES = PIPEWIRE_CHECK_PREFIXES + ('src/record/',)

# The map's rows name controls that must be in the UI catalog's pictures, and the pin brings the
# checks behind them. Only a rendered catalog can tell, and a miss stops the next nightly's map.
CATALOG_FILES = frozenset({'tools/lab/surface_map/model.json', 'tools/maintenance/harness.py'})


def _documentation(path):
    return path in DOCUMENTATION_FILES or path.startswith(DOCUMENTATION_PREFIXES)


def _contract_only(path):
    if path in CONTRACT_FILES or path.startswith(CONTRACT_PREFIXES):
        return True
    parent = str(PurePosixPath(path).parent)
    return path.endswith(CONTRACT_SUFFIXES.get(parent, ()))


def _source_file(path):
    # No package, source archive or SBOM holds anything from tests/. Its CMake files stay out, to be safe.
    if path.startswith('tests/'):
        return not path.endswith(('.cmake', 'CMakeLists.txt'))
    return path.startswith('src/') and path.endswith(('.cpp', '.h', '.hpp', '.toml', '.py'))


# put.gd's own files in the AppImage. appimage-sources collects only the other components' sources.
GNOME_EXTENSION = frozenset({'integrations/gnome/extension.js', 'integrations/gnome/metadata.json'})


# Only these known build inputs can select packages without changing the
# AppImage component recipes. Unclassified paths keep exact source collection.
def _source_neutral(path):
    if path == 'cmake/Recording.cmake' or path in PR_NARROWED or path in GNOME_EXTENSION:
        return True
    if path.startswith(('src/', 'tests/')):
        return _source_file(path)
    return not _packaging(path) and (_documentation(path) or _contract_only(path))


def deferred(paths):
    """The package checks that a pull request into nightly leaves to its push, which runs every one of
    them before a nightly can be published. An unlisted path defers nothing."""
    known = [path for path in paths if path not in PR_NARROWED
             and not _documentation(path) and not _contract_only(path)]
    # A CMake file can link another library, which the AppImage then bundles and its SBOM lists.
    sbom = all(_source_file(path) or path.startswith('integrations/') for path in known)
    # appimage-pipewire checks the image's GStreamer plugin with src/record's own properties, and
    # compiles that part of the recorder with a few files of src/core.
    pipewire = all((_source_file(path) or path.startswith(
                        ('integrations/', 'packaging/linux/', 'packaging/nix/', 'tools/proton/')))
                   and not path.startswith((*PIPEWIRE_PREFIXES, 'src/core/')) for path in known)
    skip = []
    if all(_source_neutral(path) for path in paths):
        skip.append('sources')
    if sbom:
        skip.append('sbom')
    if pipewire:
        skip.append('pipewire')
    return skip


def _packaging(path):
    return path in PACKAGING_FILES or path.startswith(PACKAGING_PREFIXES)


def _sanitized(path):
    if path in SANITIZER_FILES or path in SCROLL_FILES and not path.endswith('.toml'):
        return True
    # Python suites under tests/unit run in the contracts job, not CTest.
    return path.startswith(SANITIZER_PREFIXES) and not (path.startswith('tests/') and path.endswith('.py'))


def _scroll(path):
    """Whether a changed file can change what the sanitized scroll jobs do. Only a file known to belong
    to something else can't: any CMake file, CI helper, image input or unknown file can."""
    if path in SCROLL_FILES or path.startswith(SCROLL_PREFIXES + ('tests/sanitizer/',)):
        return True
    return not (path in PR_CONTRACT_FILES or _source_file(path) or _documentation(path) or _contract_only(path))


# The flake build reads neither CI's own files nor any workflow. test_changes.py checks that.
NIX_UNREAD_PREFIXES = ('tools/ci/', '.github/workflows/', '.github/actions/sanitizers/')


def nix_eval_only(paths):
    """Whether a pull request into nightly only evaluates the flake and leaves the compile to the push."""
    if not paths:
        return False
    for path in paths:
        # The flake sets BUILD_TESTING=OFF and only smoke-tests the installed package.
        if path in PR_NARROWED or path.startswith(NIX_UNREAD_PREFIXES):
            continue
        if path in ('cmake/TestParts.cmake', 'cmake/TestPolicy.cmake', 'cmake/TestSupport.cmake', 'cmake/Fuzz.cmake'):
            continue
        # NativeMetadata.cmake installs the package notices even in the Nix build.
        if path.startswith('tools/releases/') and path != 'tools/releases/native_metadata.py':
            continue
        if _packaging(path):
            return False
        if _documentation(path) or _contract_only(path) or path.startswith('tests/'):
            continue
        if path.startswith('src/') and path.endswith(('.cpp', '.h', '.hpp', '.toml')):
            continue
        return False
    return True


def select(paths):
    # Full runs (or callers without a known diff base) retain complete coverage.
    if paths is None:
        return {'build': True, 'packages': True, 'sanitizers': True,
                'pipewire': True, 'paths': None}
    paths = sorted(set(paths))
    packages = any(_packaging(path) for path in paths)
    build = packages or any(path.startswith(MCP_PREFIX) or not _documentation(path) and not _contract_only(path)
                            and not path.startswith(PIPEWIRE_CHECK_PREFIXES) for path in paths)
    sanitizers = any(_sanitized(path) for path in paths)
    pipewire = packages or any(path.startswith(PIPEWIRE_PREFIXES) for path in paths)
    return {'build': build, 'packages': packages, 'sanitizers': sanitizers, 'pipewire': pipewire,
            'paths': paths}


def select_pr(paths, target):
    if target != 'nightly' or paths is None:
        return select(paths)
    # Keep the full diff for reporting.
    paths = sorted(set(paths))
    result = select([p for p in paths if p not in PR_NARROWED])
    result['paths'] = paths
    if any(p in PR_TEST_FILES | PR_TEST_CMAKE for p in paths):
        result.update(build=True, sanitizers=True)
    result['catalog'] = any(p in CATALOG_FILES for p in paths)
    # Every push runs all three sanitizer jobs, whatever changed.
    result['scroll'] = any(map(_scroll, paths))
    result['defer'] = deferred(paths) if result['packages'] else []
    return result


def changed_paths(root, base, head):
    output = subprocess.check_output(['git', '-C', str(root), 'diff', '--name-only', '--no-renames',
                                      base, head], text=True)
    return [line for line in output.splitlines() if line]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', default='.')
    parser.add_argument('--event', default=os.environ.get('GITHUB_EVENT_NAME', ''))
    parser.add_argument('--base', default='HEAD^1', help='Pull request base (the merge commit\'s first parent)')
    parser.add_argument('--head', default='HEAD')
    parser.add_argument('--reuse-source-ci', action='store_true')
    parser.add_argument('--sanitizers-only', action='store_true',
                        help='a manual run of every test under ASan/UBSan: select nothing else')
    args = parser.parse_args()
    if args.event == 'pull_request':
        result = select_pr(changed_paths(args.root, args.base, args.head), os.environ.get('GITHUB_BASE_REF'))
    else:
        result = select(None)
    if args.reuse_source_ci and args.event != 'pull_request':
        from reuse_ci import reuse
        if reuse(args.root):
            result.update(build=False, sanitizers=False)
    if args.sanitizers_only:
        result.update(build=False, packages=False, sanitizers=True, pipewire=False)
    result['event'] = args.event
    if os.environ.get('GITHUB_OUTPUT'):
        with open(os.environ['GITHUB_OUTPUT'], 'a') as stream:
            if result.get('defer'):
                stream.write(f"defer={' '.join(result['defer'])}\n")
            stream.write(f"build={str(result['build']).lower()}\n")
            stream.write(f"packages={str(result['packages']).lower()}\n")
            stream.write(f"sanitizers={str(result['sanitizers']).lower()}\n")
            stream.write(f"pipewire={str(result['pipewire']).lower()}\n")
            if args.event == 'pull_request':
                stream.write(f"nix_eval_only={str(nix_eval_only(result['paths'])).lower()}\n")
                stream.write(f"scroll={str(result.get('scroll', True)).lower()}\n")
                stream.write(f"catalog={str(result.get('catalog', False)).lower()}\n")
    if os.environ.get('GITHUB_STEP_SUMMARY'):
        with open(os.environ['GITHUB_STEP_SUMMARY'], 'a') as stream:
            stream.write('| Job group | Selected |\n| --- | --- |\n| contracts | yes |\n')
            stream.write(f"| linux | {'yes' if result['build'] else 'no'} |\n")
            stream.write(f"| packages | {'yes' if result['packages'] else 'no'} |\n")
            stream.write(f"| sanitizers | {'yes' if result['sanitizers'] else 'no'} |\n")
            stream.write(f"| pipewire | {'yes' if result['pipewire'] else 'no'} |\n")
            stream.write(f"| map-catalog | {'yes' if result.get('catalog') else 'no'} |\n")
    print(json.dumps(result, indent=2))


if __name__ == '__main__':
    main()
