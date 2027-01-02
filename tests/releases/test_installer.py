#!/usr/bin/env python3
"""Offline installer contracts. Fakes are download/package tools, never desktop proof."""
import fcntl
import json
import os
from pathlib import Path
import pty
import shutil
import subprocess
import sys
import tempfile
import termios
import unittest

SOURCE = Path(__file__).resolve().parents[2] / 'packaging/install.sh'
PAYLOAD = b'checked package fixture\n'


class Installer(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.bin = self.root / 'bin'
        self.bin.mkdir()
        self.home = self.root / 'home with spaces'
        self.home.mkdir()
        self.os_release = self.root / 'os-release'
        self.os_release.write_text('ID=ubuntu\nVERSION_ID=24.04\n')
        self.script = self.root / 'install.sh'
        self.script.write_text(SOURCE.read_text().replace('/etc/os-release', str(self.os_release))
                               .replace('/run/ostree-booted', str(self.root / 'ostree-booted'))
                               .replace('/usr/bin/putgd-cli', str(self.root / 'installed/putgd-cli'))
                               .replace('/etc/pacman', str(self.root / 'pacman')))
        self.log = self.root / 'calls.jsonl'
        self.env = dict(os.environ, HOME=str(self.home), TMPDIR=str(self.root),
                        PATH=str(self.bin), CALLS=str(self.log), ARCH='x86_64', STABLE='302',
                        NIGHTLY='302', CHECKSUM_MODE='ok', SUFFIX='-ubuntu24.04-x86_64.deb',
                        CODEC='openh264,gstreamer1-plugin-openh264')
        for name in ('cat', 'mktemp', 'rm', 'awk', 'sha256sum', 'cp', 'chmod', 'mv', 'mkdir', 'sh', 'find', 'rmdir', 'grep'):
            (self.bin / name).symlink_to(shutil.which(name))
        self.tool('uname', "import os; print(os.environ['ARCH'])")
        self.tool('getconf', "import os; print(os.environ.get('GLIBC', 'glibc 2.39'))")
        for name in ('apt', 'dnf', 'sudo', 'rpm', 'pacman', 'pacman-key'):
            self.tool(name, "import json, os, sys\nwith open(os.environ['CALLS'], 'a') as f: "
                      "f.write(json.dumps(sys.argv) + '\\n')")
        with (self.bin / 'sudo').open('a') as f:
            f.write("import subprocess\nsys.exit(subprocess.call(sys.argv[1:]))\n")
        (self.root / 'installed').mkdir()
        self.tool('../installed/putgd-cli', "print('putgd-cli 26.1031.1')")
        with (self.bin / 'rpm').open('a') as f:
            f.write("sys.exit(0 if all(p in os.environ['CODEC'].split(',') for p in sys.argv[2:]) else 1)\n")
        self.tool('curl', '''import hashlib, json, os, pathlib, sys
args = sys.argv[1:]
with open(os.environ['CALLS'], 'a') as f: f.write(json.dumps(['curl'] + args) + '\\n')
url = args[-1]
assert url.startswith(('https://app.put.gd/dl/', 'https://pkg.put.gd/keys/')), url
assert args[args.index('--proto') + 1] == '=https'
if '--write-out' in args:
    channel, package = url.split('/')[-2:]
    print(os.environ[channel.upper()], end='')
    sys.exit(0)
assert args[args.index('--proto-redir') + 1] == '=https'
out = pathlib.Path(args[args.index('--output') + 1])
payload = b'checked package fixture\\n'
if url.endswith('/checksums'):
    name = 'putgd-26.1031.1' + os.environ['SUFFIX']
    digest = hashlib.sha256(payload).hexdigest()
    mode = os.environ['CHECKSUM_MODE']
    if mode == 'bad': digest = '0' * 64
    if mode == 'path': name = '../' + name
    if mode == 'missing': name = 'unrelated.deb'
    line = digest + '  ' + name + '\\n'
    out.write_text(line * (2 if mode == 'duplicate' else 1))
else:
    if os.environ['CHECKSUM_MODE'] == 'download-failure': sys.exit(22)
    out.write_bytes(payload)
''')

    def tool(self, name, body):
        path = self.bin / name
        path.write_text('#!' + sys.executable + '\n' + body + '\n')
        path.chmod(0o755)

    def run_script(self, *args, ok=True):
        master, slave = pty.openpty()
        def terminal():
            os.setsid()
            fcntl.ioctl(slave, termios.TIOCSCTTY, 0)
        try:
            result = subprocess.run(['/bin/sh', str(self.script), *args], env=self.env,
                                    input='', stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                    pass_fds=(slave,), preexec_fn=terminal, text=True, timeout=15)
        finally:
            os.close(slave)
            os.close(master)
        if ok:
            self.assertEqual(result.returncode, 0, result.stdout)
        else:
            self.assertNotEqual(result.returncode, 0, result.stdout)
        return result.stdout

    def calls(self):
        return [json.loads(line) for line in self.log.read_text().splitlines()] if self.log.exists() else []

    def dnf_installs(self):
        return [call[1:] for call in self.calls()
                if Path(call[0]).name == 'dnf' and call[1] == 'install']

    def test_native_uses_only_one_sudo_step(self):
        for distro, version, package, manager, extension in (
                ('ubuntu', '24.04', 'ubuntu24.04', 'apt', 'deb'),
                ('ubuntu', '26.10', 'ubuntu26.04', 'apt', 'deb'),
                ('kubuntu', '26.10', 'ubuntu26.04', 'apt', 'deb'),
                ('debian', '13', 'debian13', 'apt', 'deb'),
                ('fedora', '44', 'fedora44', 'dnf', 'rpm')):
            with self.subTest(distro=distro):
                self.log.unlink(missing_ok=True)
                self.os_release.write_text(f'ID={distro}\nVERSION_ID={version}\n')
                self.env['SUFFIX'] = f'-{package}-x86_64.{extension}'
                self.run_script()
                sudo = [call for call in self.calls() if Path(call[0]).name == 'sudo']
                self.assertEqual(len(sudo), 1)
                if manager == 'apt':
                    self.assertEqual(sudo[0][1:], ['apt', 'install', './putgd-26.1031.1' + self.env['SUFFIX']])
                else:
                    self.assertEqual(sudo[0][1:3], ['sh', '-c'])
                    self.assertEqual(sudo[0][4:6], ['sh', './putgd-26.1031.1' + self.env['SUFFIX']])
                    self.assertEqual(len(sudo[0]), 8)
                    self.assertEqual(self.dnf_installs(), [['install', './putgd-26.1031.1' + self.env['SUFFIX']]])

    def test_arch_installer_sets_signed_repo_and_preserves_channel(self):
        self.os_release.write_text('ID=endeavouros\nID_LIKE="arch"\n')
        self.env['SUFFIX'] = '-archlinux-x86_64.pkg.tar.zst'
        self.tool('gpg', 'print("fpr:::::::::4032E28D893BAF66F4AC23D9A11D38D55536B371:")')
        (self.root / 'pacman.d').mkdir(exist_ok=True)
        (self.root / 'pacman.conf').write_text('[options]\n')
        self.run_script('--channel', 'nightly')
        config = self.root / 'pacman.d/putgd.conf'
        self.assertIn('PackageRequired DatabaseRequired', config.read_text())
        self.assertIn('/pacman/x86_64/nightly', config.read_text())
        self.assertEqual(config.stat().st_mode & 0o777, 0o644)
        before = config.read_text()
        config.chmod(0o600)
        self.run_script('--channel', 'nightly')
        self.assertEqual(config.stat().st_mode & 0o777, 0o644)
        self.assertEqual(config.read_text(), before)
        self.assertEqual((self.root / 'pacman.conf').read_text().count('Include = '), 1)

    def test_arch_key_mismatch_stops_before_trusting_key(self):
        self.os_release.write_text('ID=arch\n')
        self.env['SUFFIX'] = '-archlinux-x86_64.pkg.tar.zst'
        self.tool('gpg', 'print("fpr:::::::::BAD:")')
        self.run_script('--channel', 'nightly', ok=False)
        self.assertFalse((self.root / 'pacman.d/putgd.conf').exists())
        self.assertFalse(any(Path(call[0]).name == 'pacman-key' for call in self.calls()))

    def test_unknown_distro_uses_appimage_without_sudo_and_refuses_unsupported_host(self):
        self.os_release.write_text('ID=unknown\nVERSION_ID=1\n')
        self.env['SUFFIX'] = '-x86_64.AppImage'
        for unused in range(2):
            out = self.run_script()
            self.assertIn('No matching distro package is published. Using AppImage.', out)
            installed = self.home / '.local/bin/putgd.AppImage'
            self.assertEqual(installed.read_bytes(), PAYLOAD)
            self.assertEqual(installed.stat().st_mode & 0o777, 0o755)
        self.assertFalse(any(Path(call[0]).name in ('sudo', 'apt', 'dnf', 'pacman') for call in self.calls()))
        self.assertFalse(list(self.root.glob('putgd-install.*')))

        shutil.rmtree(self.home / '.local')
        for overrides, expected in (({'GLIBC': 'glibc 2.35'}, 'glibc 2.39+'),
                                    ({'GLIBC': 'musl 1.2'}, 'glibc 2.39+'),
                                    ({'ARCH': 'aarch64'}, 'Unsupported architecture')):
            with self.subTest(overrides=overrides):
                self.log.unlink(missing_ok=True)
                saved = {key: self.env.get(key) for key in overrides}
                self.env.update(overrides)
                try:
                    self.assertIn(expected, self.run_script(ok=False))
                finally:
                    for key, value in saved.items():
                        if value is None:
                            self.env.pop(key, None)
                        else:
                            self.env[key] = value
                self.assertEqual(self.calls(), [])
                self.assertFalse((self.home / '.local').exists())

    def test_bad_metadata_and_downloads_never_install(self):
        for mode in ('bad', 'path', 'missing', 'duplicate', 'download-failure'):
            self.env.update(CHECKSUM_MODE=mode, SUFFIX='-x86_64.AppImage')
            self.run_script('--appimage', ok=False)
            self.assertFalse((self.home / '.local').exists())
            self.assertFalse(list(self.root.glob('putgd-install.*')))
        self.assertFalse(any(Path(call[0]).name == 'sudo' for call in self.calls()))

    def test_incomplete_download_defines_but_never_calls_main(self):
        source = self.script.read_text()
        for marker in ('    base=', '    umask ', '\nmain "$@"'):
            self.script.write_text(source[:source.index(marker)])
            subprocess.run(['/bin/sh', str(self.script)], env=self.env, capture_output=True, timeout=5)
            self.assertEqual(self.calls(), [])


if __name__ == '__main__':
    unittest.main()
