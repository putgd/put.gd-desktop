"""Path selection must never skip a job that a changed input can affect."""
import importlib.util
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests/releases'))
import quiet_git  # noqa: E402,F401  (disables git background maintenance, #99)
spec = importlib.util.spec_from_file_location('ci_changes', ROOT / 'tools/ci/changes.py')
changes = importlib.util.module_from_spec(spec)
spec.loader.exec_module(changes)


class Selection(unittest.TestCase):
    def assertSelects(self, paths, build, packages):
        result = changes.select(paths)
        self.assertEqual((result['build'], result['packages']), (build, packages), paths)

    def test_documentation_runs_contracts_only(self):
        self.assertSelects(['docs/ci.md', 'README.md', 'AGENTS.md', 'CLAUDE.md', 'CHANGELOG.md',
                            'docs/evidence/live-s3-memory/source114/manifest.json'], False, False)

    def test_python_lab_and_release_tests_run_contracts_only(self):
        self.assertSelects(['tools/lab/lab.py', 'tests/desktop/test_lab.py', 'tests/desktop/kde.yaml',
                            'tests/releases/test_publish.py', 'tests/ci/test_changes.py',
                            'tests/performance/observe_cold_family.py',
                            '.github/renovate.json', '.github/dependabot.yml', 'tools/maintenance/refresh_pins.py',
                            '.gitleaks.toml', 'tools/git-hooks/hooklib.py',
                            'tools/lab/surface_driver/secret-states.json', 'tools/lab/surface_driver/redact.py',
                            'tools/lab/surface_driver/gate.py', 'tools/lab/surface_driver/context.py'],
                           False, False)

    def test_the_mcp_helper_builds_the_app_its_tests_need(self):
        self.assertSelects(['tools/mcp/share_mcp/server.py'], True, False)
        self.assertSelects(['tools/mcp/uv.lock', 'docs/automation/mcp.md'], True, False)
        self.assertSelects(['tests/integration/test_mcp.py'], True, False)
        # No other job reads it, so it adds nothing to them.
        helper = 'tools/mcp/share_mcp/server.py'
        alone = changes.select_pr([helper], 'nightly')
        self.assertEqual((alone['sanitizers'], alone['pipewire'], alone['scroll']), (False, False, False))
        self.assertTrue(changes.nix_eval_only([helper]))
        plugin = 'src/filemanager/kio-plugin.cpp'
        self.assertEqual(changes.select_pr([helper, plugin], 'nightly')['defer'],
                         changes.select_pr([plugin], 'nightly')['defer'])
        self.assertIn('sources', changes.select_pr([plugin], 'nightly')['defer'])

    def test_published_nixos_modules_select_the_flake_build(self):
        for name in ('appimage.nix', 'appimage-run.nix', 'autostart.nix'):
            path = 'packaging/nix/' + name
            with self.subTest(path=path):
                self.assertTrue((ROOT / path).is_file())
                self.assertSelects([path], True, True)
                self.assertFalse(changes.nix_eval_only([path]))

    def test_compiled_or_ctest_inputs_build(self):
        for path in ('src/core/Settings.cpp', 'tests/unit/test_settings.cpp', 'tests/native/x11/test_x11.cpp',
                     'tests/native/x11/test_x11_selector_accessibility.cpp', 'tests/native/test_gnome_ownership.mjs',
                     'tests/performance/bench_capture.cpp',
                     'schemas/config.schema.json', 'tools/diagnostics/check_socket_paths.py',
                     'some/new/directory/file.txt'):
            with self.subTest(path=path):
                self.assertSelects([path], True, False)

    def test_packaging_inputs_build_and_package(self):
        for path in ('packaging/linux/CMakeLists.txt', 'tools/releases/collect.py', 'tools/proton/runtime-lock.json',
                     'cmake/Proton.cmake', 'CMakeLists.txt', 'CMakePresets.json', 'LICENSE',
                     'THIRD_PARTY_NOTICES.md', 'integrations/gnome/extension.js', '.github/workflows/ci.yml',
                     'tools/ci/sdk_cache.py', 'tools/verify_dependencies.py', 'docs/release/build.md',
                     'docs/user/proton-drive.md', '.gitignore', '.github/actions/sanitizers/action.yml'):
            with self.subTest(path=path):
                self.assertSelects([path], True, True)

    def test_only_ordinary_source_and_tests_can_defer_nix_build(self):
        ordinary = ['src/core/Settings.cpp', 'src/ui/Ui.h', 'src/strings/en/app.toml',
                    'tests/gui/test_history_view.cpp', 'cmake/TestsScroll.cmake', 'docs/release/ci.md',
                    'cmake/TestParts.cmake', 'cmake/TestSupport.cmake', 'cmake/TestPolicy.cmake', 'cmake/Fuzz.cmake',
                    'tools/releases/changelog.py', 'tests/releases/test_changelog.py']
        self.assertTrue(changes.nix_eval_only(ordinary))
        self.assertFalse(changes.nix_eval_only(None))
        for path in ('flake.nix', 'flake.lock', 'packaging/nix/package.nix', 'packaging/nix/appimage.nix',
                     'src/filemanager/plugin.cpp', 'cmake/Recording.cmake', 'cmake/Ocr.cmake',
                     'tools/releases/native_metadata.py', 'tools/proton/runtime-lock.json',
                     'tools/verify_dependencies.py', '.github/actions/nix-build/action.yml', 'unknown/input'):
            with self.subTest(path=path):
                self.assertFalse(changes.nix_eval_only(ordinary + [path]))

    def test_the_flake_reads_no_ci_file(self):
        for path in ('.github/workflows/package.yml', 'tools/ci/images/provision.sh', '.github/actions/sanitizers/action.yml'):
            self.assertTrue(changes.nix_eval_only([path]))
        files = [ROOT / 'flake.nix', ROOT / 'CMakeLists.txt', ROOT / 'CMakePresets.json', ROOT / 'tools/verify_dependencies.py']
        files += [ROOT / 'tools/strings/generate.py', ROOT / 'tools/releases/native_metadata.py', ROOT / 'tools/releases/debug_symbols.py']
        for folder in ('cmake', 'packaging/nix', 'packaging/linux', 'tools/proton'):
            files += [path for path in (ROOT / folder).rglob('*') if path.suffix in ('.cmake', '.txt', '.nix', '.py', '.sh', '.in')]
        for path in files:
            name = path.relative_to(ROOT).as_posix()
            # The test definitions run CTest helpers; the flake builds with BUILD_TESTING off.
            if name in changes.PR_TEST_CMAKE or name == 'cmake/TestPolicy.cmake':
                continue
            text = '\n'.join(line for line in path.read_text().splitlines() if not line.lstrip().startswith('#'))
            with self.subTest(path=name):
                for prefix in changes.NIX_UNREAD_PREFIXES:
                    self.assertNotIn(prefix, text)

    def test_core_app_and_their_tests_select_the_sanitizer_job(self):
        for path in ('src/core/Settings.cpp', 'src/app/OperationService.cpp', 'src/ipc/UiControl.cpp', 'tests/unit/test_settings.cpp',
                     'tests/integration/test_storage_locations.cpp', 'tests/fixtures/U2Fixtures.h', 'tests/fuzz/corpus/s3wire/upload',
                     'CMakeLists.txt', 'CMakePresets.json', 'cmake/Proton.cmake', '.github/workflows/ci.yml',
                     'tools/ci/sdk_cache.py', '.github/actions/sanitizers/action.yml', 'tests/sanitizer/lsan.supp'):
            with self.subTest(path=path):
                self.assertTrue(changes.select([path])['sanitizers'])
        for path in ('src/ui/SettingsWindow.cpp', 'src/storage/s3/S3Driver.cpp', 'tests/gui/test_settings_appearance.cpp',
                     'tests/unit/test_portable_appimage.py', 'packaging/appimage/AppRun',
                     '.github/workflows/package.yml', 'docs/ci.md'):
            with self.subTest(path=path):
                self.assertFalse(changes.select([path])['sanitizers'])

    def test_every_included_cmake_file_selects_what_the_root_file_does(self):
        def jobs(path):
            return {job: changes.select([path])[job] for job in ('build', 'packages', 'sanitizers', 'pipewire')}
        included = sorted((ROOT / 'cmake').glob('*.cmake'))
        self.assertIn(ROOT / 'cmake/TestsS3.cmake', included)
        self.assertEqual(jobs('CMakeLists.txt'), {'build': True, 'packages': True, 'sanitizers': True, 'pipewire': True})
        for path in included:
            with self.subTest(path=path.name):
                self.assertEqual(jobs(path.relative_to(ROOT).as_posix()), jobs('CMakeLists.txt'))

    def test_recorder_sources_and_the_pipewire_check_select_the_pipewire_job(self):
        for path in ('src/record/WaylandAcquisition.cpp', 'src/record/RecordingPipeline.cpp'):
            with self.subTest(path=path):
                self.assertTrue(changes.select([path])['pipewire'])
                self.assertSelects([path], True, False)
        # The check's own scripts are read by that job alone.
        for path in ('tests/native/pipewire/run_buffers.sh', 'tests/native/pipewire/ci_check.sh',
                     'tests/native/pipewire/recorder_properties.cpp', 'tests/native/pipewire/private-pipewire.conf',
                     'tests/native/pipewire/screencast_like_src.c'):
            with self.subTest(path=path):
                self.assertTrue(changes.select([path])['pipewire'])
                self.assertSelects([path], False, False)
        # Packaging builds a new AppImage, which the job checks.
        for path in ('packaging/appimage/media.json', 'tools/releases/build-appimage.sh', '.github/workflows/ci.yml'):
            with self.subTest(path=path):
                self.assertTrue(changes.select([path])['pipewire'])
        for path in ('src/core/Settings.cpp', 'src/ui/SettingsWindow.cpp', 'tests/native/x11/test_x11.cpp',
                     'docs/ci.md', 'tools/lab/lab.py'):
            with self.subTest(path=path):
                self.assertFalse(changes.select([path])['pipewire'])

    def selected(self, paths, target='nightly'):
        result = changes.select_pr(paths, target)
        return {job for job in ('build', 'packages', 'sanitizers', 'pipewire') if result[job]}

    def test_nightly_pr_narrows_files_that_packages_never_read(self):
        everything = {'build', 'packages', 'sanitizers', 'pipewire'}
        for path in changes.PR_CONTRACT_FILES:
            with self.subTest(path=path):
                self.assertTrue((ROOT / path).is_file())
                self.assertEqual(self.selected([path]), set())
        for path in changes.PR_TEST_FILES | changes.PR_TEST_CMAKE:
            with self.subTest(path=path):
                self.assertTrue((ROOT / path).is_file())
                self.assertEqual(self.selected([path]), {'build', 'sanitizers'})
                self.assertTrue(changes.nix_eval_only([path]))
        scroll = 'cmake/TestsScroll.cmake'
        self.assertEqual(self.selected([scroll, 'src/record/ScrollCapture.cpp']), {'build', 'sanitizers', 'pipewire'})
        for path in changes.PR_NARROWED - {'docs/release/build.md', 'docs/user/proton-drive.md'}:
            with self.subTest(path=path):
                self.assertIn('packages', self.selected([path], 'main'))
                self.assertEqual(self.selected([path, 'cmake/Recording.cmake']), everything)
        for path in ('.github/workflows/ci.yml', '.github/workflows/package.yml', 'tools/ci/sdk_cache.py',
                     'tools/ci/images/provision.sh', 'tools/ci/new_tool.py', 'cmake/TestPolicy.cmake'):
            with self.subTest(path=path):
                self.assertLessEqual({'build', 'packages', 'pipewire'}, self.selected([path]))

    def test_no_skipped_job_reads_a_narrowed_file(self):
        def code(*names):
            lines = '\n'.join((ROOT / name).read_text() for name in names).splitlines()
            return '\n'.join(line for line in lines if not line.lstrip().startswith('#'))
        # publish.py runs in the nightly and release workflows only.
        releases = [path.relative_to(ROOT) for path in (ROOT / 'tools/releases').iterdir()
                    if path.suffix in ('.py', '.sh') and path.name != 'publish.py']
        packages = code('.github/workflows/package.yml', '.github/workflows/ci-images.yml', 'tools/ci/ci_images.py',
                        'tools/ci/images/profiles.json', 'tools/ci/images/provision.sh', 'packaging/linux/CMakeLists.txt',
                        'tests/native/pipewire/ci_check.sh', *releases)
        ci = (ROOT / '.github/workflows/ci.yml').read_text()
        linux = ci[ci.index('\n  linux:\n'):ci.index('\n  sanitizers:\n')].split('\n      - ')
        # The catalog steps run for a stable release only.
        linux = [step for step in linux if "inputs.release_tag != '' && !inputs.reuse_source_ci" not in step]
        linux = '\n'.join(line for line in '\n'.join(linux).splitlines() if not line.lstrip().startswith('#'))
        tests = linux + code('.github/actions/sanitizers/action.yml', 'CMakeLists.txt',
                             *(path.relative_to(ROOT) for path in (ROOT / 'cmake').glob('*.cmake')))
        self.assertIn('tools/releases/build-appimage.sh', packages)
        self.assertIn('tools/ci/ctest_retry.py', tests)
        for path in changes.PR_NARROWED:
            if path.startswith('tools/'):
                with self.subTest(path=path):
                    self.assertNotIn(path, packages)
                    if path in changes.PR_CONTRACT_FILES:
                        self.assertNotIn(path, tests)

    def test_narrowed_cmake_files_do_nothing_with_testing_off(self):
        root = (ROOT / 'CMakeLists.txt').read_text()
        guarded = root.split('\nif(BUILD_TESTING)\n', 1)[1].split('\nendif()', 1)[0]
        for path in changes.PR_TEST_CMAKE:
            if f'include({path})' in guarded:
                continue
            depth = 0
            with self.subTest(path=path):
                self.assertIn(f'include({path})', root)
                for line in map(str.strip, (ROOT / path).read_text().splitlines()):
                    if not line or line.startswith('#'):
                        continue
                    if depth == 0:
                        self.assertRegex(line, r'^if\((BUILD_TESTING( AND .+)?|NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")\)$')
                        self.assertNotIn(' OR ', line)
                    elif depth == 1:
                        self.assertNotRegex(line, r'^else(if)?\s*\(')
                    depth += bool(re.match(r'if\s*\(', line)) - bool(re.match(r'endif\s*\(', line))
                self.assertEqual(depth, 0)

    def test_defer_only_known_source_neutral_package_prs(self):
        paths = ['cmake/Recording.cmake', 'src/record/ScrollCapture.cpp', 'tests/unit/test_scroll_tracker.cpp']
        self.assertIn('sources', changes.select_pr(paths, 'nightly')['defer'])
        self.assertFalse(changes.select_pr(paths, 'main').get('defer'))
        for path in ('packaging/appimage/media.json', 'tools/releases/provision-ort.py', 'tools/ci/images/profiles.json',
                     'cmake/dependency-lock.json', 'tools/proton/runtime-lock.json', '.github/workflows/package.yml',
                     'cmake/Unknown.cmake', 'new/path'):
            with self.subTest(path=path):
                self.assertNotIn('sources', changes.select_pr(paths + [path], 'nightly')['defer'])

    def test_a_package_pr_defers_only_checks_its_files_cannot_change(self):
        for paths, expected in (
                (['src/filemanager/plugin.cpp', 'src/ui/Ui.h'], ['sources', 'sbom', 'pipewire']),
                (['src/filemanager/plugin.cpp', 'src/record/WaylandAcquisition.cpp'], ['sources', 'sbom']),
                (['src/filemanager/plugin.cpp', 'src/core/Log.cpp'], ['sources', 'sbom']),
                (['integrations/gnome/extension.js', 'integrations/gnome/metadata.json',
                  'tests/desktop/test_gnome_ownership.mjs'], ['sources', 'sbom', 'pipewire']),
                (['integrations/gnome/new.js'], ['sbom', 'pipewire']),
                (['integrations/gnome/extension.js', 'src/core/SourceAdapter.h',
                  'tests/fixtures/tray/lane-menu.txt'], ['sources', 'sbom']),
                (['integrations/gnome/extension.js', 'tests/native/pipewire/run_buffers.sh'], ['sources', 'sbom']),
                (['integrations/gnome/extension.js', 'tests/cmake/version_contract.cmake'], []),
                (['integrations/gnome/extension.js', 'tests/performance/allocator_sequence/CMakeLists.txt'], []),
                (['integrations/gnome/extension.js', 'packaging/appimage/media.json'], []),
                (['cmake/Recording.cmake'], ['sources']),
                (['cmake/Core.cmake', 'src/ui/Ui.h'], []), (['src/filemanager/CMakeLists.txt'], []),
                (['src/filemanager/plugin.cpp', 'src/ocr/ppocrv6-tiny/LICENSE'], []),
                (['packaging/linux/CMakeLists.txt'], ['pipewire']),
                (['tools/proton/runtime.ts'], ['pipewire']),
                (['cmake/dependency-lock.json'], []), (['packaging/sbom/policy.json'], []),
                (['packaging/appimage/AppRun'], []), (['tools/releases/sbom.py'], []),
                (['.github/workflows/package.yml'], []), (['.github/workflows/ci.yml'], []),
                (['tools/ci/images/provision.sh'], []), (['CMakeLists.txt'], []), (['new/path', 'cmake/Ui.cmake'], [])):
            with self.subTest(paths=paths):
                self.assertEqual(changes.select_pr(paths, 'nightly')['defer'], expected)
        self.assertEqual(changes.select_pr(['src/ui/Ui.h'], 'nightly')['defer'], [])

    def test_the_map_pin_runs_contracts_only(self):
        self.assertSelects(['tools/maintenance/harness.py', 'tests/desktop/test_surface_harness.py'],
                           False, False)

    def test_only_the_maps_rows_and_pin_render_the_catalog(self):
        for path in changes.CATALOG_FILES:
            with self.subTest(path=path):
                self.assertTrue((ROOT / path).is_file())
                self.assertTrue(changes.select_pr([path], 'nightly')['catalog'])
                self.assertEqual(self.selected([path]), set())
        for path in ('src/ui/EditorWindow.cpp', 'tools/lab/surface_map/map.js', '.github/workflows/ci.yml', 'docs/x.md'):
            with self.subTest(path=path):
                self.assertFalse(changes.select_pr([path], 'nightly')['catalog'])
        # A push, a manual run and a release leave it to the nightly's own job.
        self.assertNotIn('catalog', changes.select(None))

    def test_mixed_change_takes_the_union(self):
        self.assertSelects(['docs/ci.md', 'src/main.cpp'], True, False)
        self.assertSelects(['docs/ci.md', 'packaging/appimage/AppRun'], True, True)
        self.assertSelects([], False, False)


def scroll_test_inputs(root=ROOT):
    """Every file test_scroll_tracker is built from, worked out from CMake and the sources themselves.

    It fails on anything it can't follow, so that an input it doesn't understand is never left out."""
    cmake = '\n'.join(re.sub(r'(?m)^\s*#.*', '', path.read_text())
                      for path in [root / 'CMakeLists.txt', *sorted((root / 'cmake').glob('*.cmake'))])

    def arguments(commands, target):
        for call in re.finditer(rf'\b(?:{commands})\s*\(\s*{target}\s', cmake):
            depth, end = 1, call.end()
            while depth:
                depth += {'(': 1, ')': -1}.get(cmake[end], 0)
                end += 1
            if '#' in cmake[call.end():end]:
                raise AssertionError(f'CMake has a comment inside a list of {target}')
            yield from cmake[call.end():end - 1].replace('"', ' ').split()

    keywords = {'PRIVATE', 'PUBLIC', 'INTERFACE', 'STATIC', 'OBJECT', 'EXCLUDE_FROM_ALL'}
    found, targets, sources = set(), ['test_scroll_tracker'], []
    for target in targets:
        files = list(arguments('add_executable|add_library|target_sources|target_precompile_headers', target))
        if not files:
            raise AssertionError(f'CMake does not define {target} by name')
        for name in files:
            # The string catalog's own output, generated from src/strings/en.
            if name in keywords or name.startswith('${putgd_strings_'):
                continue
            if not (root / name).is_file():
                raise AssertionError(f'{target} is built from {name}, which is not a file here')
            sources.append(name)
        for name in arguments('target_link_libraries', target):
            if name.startswith('putgd_'):
                if name not in targets:
                    targets.append(name)
            elif name not in keywords and not re.fullmatch(r'\w+::\w+', name):
                raise AssertionError(f'{target} links {name}, which this test cannot follow')
    while sources:
        name = sources.pop()
        if name in found:
            continue
        found.add(name)
        text = (root / name).read_text()
        for mark, include in re.findall(r'(?m)^\s*#\s*(?:include|embed)\s*([<"])([^>"]+)', text):
            folders = [root / name / '..', root / 'src', root / 'tests']
            file = next((folder / include for folder in folders if (folder / include).resolve().is_file()), None)
            area = re.fullmatch(r'putgd/strings/(\w+)\.h', include)
            if file:
                sources.append(file.resolve().relative_to(root.resolve()).as_posix())
            elif area:
                found.add(f'src/strings/en/{area[1]}.toml')
            elif mark == '"' or include.startswith('putgd/'):
                raise AssertionError(f'{name} includes {include}, which this test cannot find')
        if re.search(r'(?m)^\s*#\s*(?:include|embed)\s*[^<"\s]', text):
            raise AssertionError(f'{name} includes a file through a macro')
        if name.startswith('tests/'):
            for line in text.splitlines():
                if line.lstrip().startswith(('#', '//')):
                    continue
                if re.search(r'\b(QFile|QDir|QImage|QImageReader|QSaveFile|[io]?fstream|fopen)\b|"[^"]*fixtures/', line):
                    data = re.search(r'fixtures/([\w.-]+)"', line)
                    if not data or not (root / 'tests/fixtures' / data[1]).is_file():
                        raise AssertionError(f'{name} opens a file this test cannot name: {line.strip()}')
                    found.add('tests/fixtures/' + data[1])
    return found


class ScrollSelection(unittest.TestCase):
    """The sanitized scroll job may skip a pull request only when its test can't notice it (#4249)."""
    def scroll(self, *paths):
        result = changes.select_pr(['src/app/OperationService.cpp', *paths], 'nightly')
        self.assertTrue(result['sanitizers'])
        return result['scroll']

    def test_everything_the_scroll_test_is_built_from_selects_its_jobs(self):
        inputs = scroll_test_inputs()
        self.assertLessEqual({'tests/unit/test_scroll_tracker.cpp', 'src/core/ScrollTracker.cpp',
                              'src/core/ScrollTracker.h', 'src/record/ScrollSession.cpp', 'src/core/Strings.cpp',
                              'src/strings/en/record.toml', 'tests/fixtures/scroll-chat-first-step.qz',
                              'tests/fixtures/scroll-video-step.qz'}, inputs)
        missing = sorted(path for path in inputs if not self.scroll(path))
        self.assertEqual(missing, [], 'Add these to SCROLL_FILES in tools/ci/changes.py')
        self.assertEqual(sorted(changes.SCROLL_FILES - inputs), [],
                         'test_scroll_tracker no longer uses these. Remove them from SCROLL_FILES in tools/ci/changes.py')
        for path in inputs:
            if not path.endswith('.toml'):
                with self.subTest(path=path):
                    self.assertTrue(changes.select([path])['sanitizers'])

    def test_a_new_input_is_found(self):
        with tempfile.TemporaryDirectory(prefix='pgscroll-') as directory:
            root = Path(directory)
            for name, text in {
                    'CMakeLists.txt': '', 'src/core/New.cpp': '#include "core/New.h"\n', 'src/core/New.h': '',
                    'src/core/Lib.cpp': '', 'tests/fixtures/new.qz': '',
                    'cmake/T.cmake': 'add_executable(test_scroll_tracker tests/unit/t.cpp)\n'
                                     'target_sources(test_scroll_tracker PRIVATE src/core/New.cpp)\n'
                                     'target_link_libraries(test_scroll_tracker PRIVATE putgd_new Qt6::Core)\n'
                                     'add_library(putgd_new STATIC\n  src/core/Lib.cpp)\n',
                    'tests/unit/t.cpp': '#include <vector>\nQFile file(dir + "/../fixtures/new.qz");\n'}.items():
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text(text)
            self.assertEqual(scroll_test_inputs(root), {
                'tests/unit/t.cpp', 'tests/fixtures/new.qz', 'src/core/New.cpp', 'src/core/New.h', 'src/core/Lib.cpp'})
            for name, text in (('tests/unit/t.cpp', '#include "gone.h"\n'), ('tests/unit/t.cpp', '#include NAME\n'),
                               ('tests/unit/t.cpp', 'QFile file(path);\n'), ('tests/unit/t.cpp', 'QFile file;\n'),
                               ('tests/unit/t.cpp', 'read("../fixtures/gone.qz");\n'),
                               ('cmake/T.cmake', 'add_executable(test_scroll_tracker tests/unit/t.cpp # why)\n  gone.cpp)\n'),
                               ('cmake/T.cmake', 'add_executable(test_scroll_tracker ${files})\n'),
                               ('cmake/T.cmake', 'add_executable(${name} tests/unit/t.cpp)\n')):
                with self.subTest(text=text):
                    before = (root / name).read_text()
                    (root / name).write_text(text)
                    self.assertRaises(AssertionError, scroll_test_inputs, root)
                    (root / name).write_text(before)

    def test_build_and_unknown_files_select_the_scroll_jobs(self):
        for path in ('cmake/BuildOptions.cmake', 'cmake/Strings.cmake', 'cmake/TestsScroll.cmake', 'cmake/TestPolicy.cmake',
                     'cmake/Ui.cmake', 'cmake/New.cmake', 'CMakeLists.txt', 'CMakePresets.json', 'tools/strings/generate.py',
                     '.github/workflows/ci.yml', '.github/workflows/ci-images.yml', '.github/actions/sanitizers/action.yml',
                     'tools/ci/images/profiles.json', 'tools/ci/images/provision.sh', 'tools/ci/provision-qt-asan.sh',
                     'tools/ci/ctest_retry.py', 'tools/ci/new_tool.py', 'tests/sanitizer/lsan.supp',
                     'src/core/ScrollNew.cpp', 'src/core/data.bin', 'new/path'):
            with self.subTest(path=path):
                self.assertTrue(self.scroll(path))

    def test_files_of_other_parts_leave_the_scroll_jobs_to_the_push(self):
        self.assertFalse(self.scroll('src/storage/gdrive/GDriveUpload.cpp', 'src/core/Settings.cpp', 'src/ui/Ui.h',
                                     'src/strings/en/settings.toml', 'tests/unit/test_editor.cpp', 'tools/ci/changes.py',
                                     'tests/fixtures/ScrollRuler.h', 'tools/lab/lab.py', 'docs/release/ci.md'))
        # Pushes, manual runs, releases and pull requests into main don't ask.
        self.assertNotIn('scroll', changes.select(None))
        self.assertNotIn('scroll', changes.select_pr(['src/core/Settings.cpp'], 'main'))


class FullAndSanitizerSelection(unittest.TestCase):
    def test_unknown_base_keeps_full_selection(self):
        result = changes.select(None)
        self.assertEqual(changes.select_pr(None, 'nightly'), result)
        self.assertIsNone(result['paths'])
        for group in ('build', 'packages', 'sanitizers', 'pipewire'):
            self.assertTrue(result[group], group)

    def test_a_manual_run_of_every_sanitizer_test_selects_nothing_else(self):
        # ci.yml's full_sanitizers input (#2065): contracts and sanitizers only.
        with tempfile.TemporaryDirectory(prefix='pgchanges-') as directory:
            output = Path(directory) / 'output'
            environment = {key: value for key, value in os.environ.items() if key != 'GITHUB_STEP_SUMMARY'}
            subprocess.run([sys.executable, str(ROOT / 'tools/ci/changes.py'), '--event', 'workflow_dispatch',
                            '--sanitizers-only'], check=True, capture_output=True,
                           env=dict(environment, GITHUB_OUTPUT=str(output)))
            self.assertEqual(output.read_text(), 'build=false\npackages=false\nsanitizers=true\npipewire=false\n')


class GitDiff(unittest.TestCase):
    def test_deleted_and_renamed_paths_are_both_reported(self):
        with tempfile.TemporaryDirectory(prefix='pgchanges-') as directory:
            root = Path(directory)
            def git(*args):
                return subprocess.check_output(['git', '-C', str(root), *args], text=True,
                    env=dict(os.environ, GIT_AUTHOR_NAME='Fixture', GIT_AUTHOR_EMAIL='fixture@example.invalid',
                             GIT_COMMITTER_NAME='Fixture', GIT_COMMITTER_EMAIL='fixture@example.invalid'))
            git('init', '-q')
            (root / 'docs').mkdir()
            (root / 'docs/a.md').write_text('same content\n' * 20)
            git('add', '.')
            git('commit', '-qm', 'base')
            (root / 'src').mkdir()
            git('mv', 'docs/a.md', 'src/a.md')
            git('commit', '-qm', 'move')
            paths = changes.changed_paths(root, 'HEAD^1', 'HEAD')
            self.assertEqual(sorted(paths), ['docs/a.md', 'src/a.md'])
            self.assertTrue(changes.select(paths)['build'])


if __name__ == '__main__':
    unittest.main()
