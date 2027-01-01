"""Official SDK / production CLI contract tests; synthetic local IPC only.

Run with PUTGD_CLI pointing at the built production binary. No desktop/cloud proof.
"""
import asyncio
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest
import urllib.error
import urllib.request
import zipfile
import zlib

from mcp import ClientSession, StdioServerParameters
from mcp.client.stdio import stdio_client
from share_mcp.server import CliAdapter, create_server, safe_commands


def synthetic_png() -> bytes:
    def chunk(kind: bytes, data: bytes) -> bytes:
        return len(data).to_bytes(4, 'big') + kind + data + zlib.crc32(kind + data).to_bytes(4, 'big')
    header = (2).to_bytes(4, 'big') + (1).to_bytes(4, 'big') + bytes([8, 2, 0, 0, 0])
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', header) +
            chunk(b'IDAT', zlib.compress(b'\x00' + bytes(6))) + chunk(b'IEND', b''))


class AdapterTests(unittest.IsolatedAsyncioTestCase):
    async def test_session_actions(self):
        # Destructive actions require confirm=True; core session actions forward cleanly.
        from unittest.mock import AsyncMock
        adapter = CliAdapter('/does/not/exist')
        adapter.call = AsyncMock(return_value={'ok': True, 'result': {'synthetic': True}})
        server = create_server(adapter)
        tools = {tool.name: tool for tool in await server.list_tools()}
        destination = {'profile_id': 'test', 'expected_revision': 'rev'}
        profile = {'profileId': 'test', 'expectedRevision': 'rev'}
        confirmed = {'confirm': True}
        document = {'document': {'schemaVersion': 1}}
        for method, tool, arguments, params in [
            ('ui.show', 'show_window', {'view': 'settings'}, {'view': 'settings'}),
            ('ui.quit', 'quit_app', confirmed, {}),
            ('settings.validate', 'validate_configuration', document, document),
            ('history.clear', 'clear_history', confirmed, {}),
            ('cache.clear', 'clear_cache', confirmed, {}),
            ('setup.forgetCredentials', 'forget_destination_credentials', destination | confirmed, profile),
            ('setup.signOut', 'sign_out_destination', destination | confirmed | {'local_only': False, 'erase_all': True},
             profile | {'input': {'localOnly': False, 'eraseAll': True}}),
        ]:
            with self.subTest(method=method, tool=tool):
                adapter.call.reset_mock()
                if 'confirm' in arguments:
                    self.assertTrue(tools[tool].annotations.destructive_hint)
                    await server.call_tool(tool, arguments | {'confirm': False})
                    adapter.call.assert_not_awaited()
                reply = await server.call_tool(tool, arguments)
                self.assertEqual(reply.structured_content, adapter.call.return_value)
                adapter.call.assert_awaited_once_with(method, params)

    async def test_safe_fields_never_echo_private_values(self):
        from unittest.mock import AsyncMock
        adapter = CliAdapter('/does/not/exist')
        adapter.call = AsyncMock(return_value={'ok': True, 'result': {}})
        server = create_server(adapter)
        for name, args, field, reason in [
            ('copy_history_image', {}, 'id', 'missing'),
            ('copy_history_image', {'id': 'test', 'private-key': 'private-value'}, None, 'unexpected_field'),
            ('patch_configuration', {'patch': {'token': 'private-value'}, 'expected_revision': 'r'}, 'patch', 'invalid_value'),
            ('drive_gcs_destination', {'action': 'set', 'field': 'private-key', 'value': '123'}, 'field', 'invalid_value'),
        ]:
            reply = await server.call_tool(name, args)
            envelope = reply.structured_content or json.loads(reply.content[0].text)
            expected = {'reason': reason}
            if field:
                expected['field'] = field
            self.assertIn('error', envelope, name)
            self.assertEqual(envelope['error']['details'], expected, name)
            self.assertNotIn('private-', str(reply))
        adapter.call.assert_not_awaited()

    async def test_invalid_input_never_spawns_cli(self):
        # What an agent must never get through: an action outside the list, a secret
        # written through a configuration patch or destination form, a delete without its
        # acknowledgement, an arbitrary path or passphrase, or an update image of its choosing.
        adapter = CliAdapter('/does/not/exist')
        server = create_server(adapter)
        schemas = {tool.name: tool.input_schema for tool in await server.list_tools()}
        for name, args in [
            ('perform_action', {'action': 'shell'}),
            ('delete_history_uploads', {'ids': [], 'acknowledgement': ''}),
            ('delete_history_files', {'ids': []}),
            ('delete_history_files', {'ids': ['synthetic-entry'], 'acknowledgement': ''}),
            ('validate_configuration', {'document': {'nested': {'password': 'synthetic'}}}),
            ('patch_configuration', {'patch': {'shorteners': [{'apiKey': 'synthetic'}]}, 'expected_revision': 'r'}),
            ('patch_configuration', {'patch': {'accessKey': 'synthetic'}, 'expected_revision': 'r'}),
            ('patch_configuration', {'patch': {'captureDefaults': {'accessKey': 'synthetic'}}, 'expected_revision': 'r'}),
            ('install_update', {'confirm': True, 'image': '/tmp/x.AppImage'}),
            ('drive_dav_destination', {'action': 'set', 'field': 'password', 'value': 'x'}),
            ('drive_sftp_destination', {'action': 'set', 'field': 'password', 'value': 'x'}),
            ('drive_gcs_destination', {'action': 'set', 'field': 'serviceAccountJson', 'value': '{}'}),
            ('drive_gdrive_destination', {'action': 'set', 'field': 'oauthClientJson', 'value': '{}'}),
            ('drive_dropbox_destination', {'action': 'set', 'field': 'appKey', 'value': 'secret'}),
            ('drive_imgur_destination', {'action': 'set', 'field': 'clientId', 'value': 'secret'}),
            ('share_page', {'items': [{'history_id': 'h', 'path': '/etc/passwd'}]}),
            ('share_page', {'items': [{'history_id': 'h'}], 'encrypt': True, 'passphrase': 'synthetic'}),
            ('page_draft', {'action': 'set', 'draft': {'encrypt': {'passphrase': 'synthetic'}}, 'revision': 1}),
            ('page_draft', {'action': 'add', 'paths': ['a.png']}),
            ('page_draft', {'action': 'set', 'draft': {'rows': [{'copyId': 'c' * 32, 'sha256': 'a' * 64, 'pageSource': 'p'}]}, 'revision': 1}),
        ]:
            result = await server.call_tool(name, args)
            envelope = result.structured_content or json.loads(result.content[0].text)
            self.assertEqual(envelope['error']['code'], 'invalid_request', name)
            details = envelope['error']['details']
            self.assertTrue(details['reason'], name)
            if 'field' in details:
                self.assertIn(details['field'], schemas[name]['properties'], name)

    def test_redact_terms_and_patterns_follow_the_shared_table(self):
        # #1618: the editor's validation table (tests/fixtures/text/redact-validation.json) feeds the same inputs
        # to this helper. Only the rules it can check without PCRE2 are held to it: valid rows are accepted, and
        # line breaks, empty and too long values and words without a letter or digit are refused. Every other rule
        # (compiling, empty matches and whatever else the editor adds) is skipped by name, so the table can gain or
        # lose rules; the editor's edit_command_invalid stays authoritative.
        table = json.loads((Path(__file__).resolve().parents[1] / 'fixtures/text/redact-validation.json').read_text(encoding='utf-8'))
        refused = {'lineBreak', 'empty', 'length', 'letter'}
        checked = 0
        for key in ('terms', 'patterns'):
            for row in table[key]:
                accepted = safe_commands([{'op': 'redactText', 'categories': ['list'], key: [row['value']]}])
                if row['rule'] == 'ok':
                    self.assertTrue(accepted, (key, row['value'][:40]))
                elif row['rule'] in refused:
                    self.assertFalse(accepted, (key, row['rule'], row['value'][:40]))
                else:
                    continue
                checked += 1
        self.assertGreater(checked, 30)
        # A pattern is not trimmed when it runs, so its 500 code points are counted as written.
        self.assertTrue(safe_commands([{'op': 'redactText', 'categories': ['list'], 'patterns': ['x' * 500]}]))
        self.assertFalse(safe_commands([{'op': 'redactText', 'categories': ['list'], 'patterns': [' ' * 500 + 'x']}]))


    async def test_parameters_use_stdin_without_process_argument_exposure(self):
        from unittest.mock import AsyncMock, patch
        process = AsyncMock()
        process.communicate.return_value = (b'{}', b'')
        with patch.dict(os.environ, {'XDG_RUNTIME_DIR': ''}), \
                patch('asyncio.create_subprocess_exec', return_value=process) as start:
            await CliAdapter().call('share.inspect', {'link': 'synthetic-secret-opaque'})
        self.assertIn('--params-stdin', start.call_args.args)
        self.assertNotIn('synthetic-secret-opaque', repr(start.call_args.args))
        self.assertIn(b'synthetic-secret-opaque', process.communicate.call_args.args[0])

    async def test_direct_unix_socket_happy_path_and_xdg_discovery(self):
        from unittest.mock import patch
        received: list[dict] = []

        async def handle(reader: asyncio.StreamReader, writer: asyncio.StreamWriter):
            line = await reader.readline()
            req = json.loads(line)
            received.append(req)
            reply = {
                'schemaVersion': 1,
                'requestId': req['requestId'],
                'ok': True,
                'result': {'echoMethod': req['method'], 'echoParams': req['params']},
                'error': {'code': '', 'message': '', 'details': {}},
            }
            writer.write(json.dumps(reply, separators=(',', ':')).encode('utf-8') + b'\n')
            await writer.drain()
            writer.close()
            await writer.wait_closed()

        with tempfile.TemporaryDirectory(prefix='pgmcp-') as tmp:
            runtime = Path(tmp) / 'rt'
            runtime.mkdir(mode=0o700)
            sock_dir = runtime / 'putgd'
            sock_dir.mkdir(mode=0o700)
            sock_path = str(sock_dir / 'session.sock')
            server = await asyncio.start_unix_server(handle, path=sock_path)
            try:
                with patch('asyncio.create_subprocess_exec', side_effect=AssertionError('CLI should not run')):
                    explicit = CliAdapter('/usr/bin/putgd-cli', sock_path)
                    reply = await explicit.call('settings.get', {'key': 'synthetic'})
                    self.assertTrue(reply['ok'], reply)
                    self.assertEqual(reply['result'], {'echoMethod': 'settings.get', 'echoParams': {'key': 'synthetic'}})
                    self.assertEqual(received[-1]['schemaVersion'], 1)
                    self.assertEqual(received[-1]['session'], sock_path)

                    with patch.dict(os.environ, {'XDG_RUNTIME_DIR': str(runtime)}):
                        discovered = CliAdapter('putgd-cli')
                        reply2 = await discovered.call('capabilities', {})
                        self.assertTrue(reply2['ok'], reply2)
                        self.assertEqual(received[-1]['session'], sock_path)
                        self.assertEqual(received[-1]['method'], 'capabilities')
            finally:
                server.close()
                await server.wait_closed()

    async def test_direct_unix_socket_errors(self):
        from unittest.mock import patch

        with tempfile.TemporaryDirectory(prefix='pgmcp-') as tmp:
            missing_sock = str(Path(tmp) / 'missing.sock')
            adapter = CliAdapter('putgd-cli', missing_sock, timeout=1.0)
            with patch('asyncio.create_subprocess_exec', side_effect=AssertionError('CLI should not run')):
                missing = await adapter.call('settings.get', {})
                self.assertEqual(missing['error']['code'], 'session_unavailable')

                too_long = await CliAdapter('putgd-cli', '/' + 'a' * 120).call('settings.get', {})
                self.assertEqual(too_long['error']['code'], 'session_unavailable')

                huge = await adapter.call('settings.validate', {'blob': 'x' * (1024 * 1024)})
                self.assertEqual(huge['error']['code'], 'request_too_large')

                mode = {'kind': 'drop'}
                sock_path = str(Path(tmp) / 'live.sock')

                async def handle(reader: asyncio.StreamReader, writer: asyncio.StreamWriter):
                    await reader.readline()
                    try:
                        if mode['kind'] == 'drop':
                            writer.write(b'{"schemaVersion":1,"ok":true')
                        else:
                            bad = {'schemaVersion': 1, 'requestId': 'other-id', 'ok': True, 'result': {},
                                   'error': {'code': '', 'message': '', 'details': {}}}
                            writer.write(json.dumps(bad).encode('utf-8') + b'\n')
                        await writer.drain()
                    except OSError:
                        pass
                    finally:
                        writer.close()

                srv = await asyncio.start_unix_server(handle, path=sock_path)
                live = CliAdapter('putgd-cli', sock_path, timeout=0.5)
                try:
                    for kind, expected_code in [('drop', 'transport_failed'), ('wrong_id', 'invalid_response')]:
                        mode['kind'] = kind
                        res = await live.call('settings.get', {})
                        self.assertFalse(res['ok'], (kind, res))
                        self.assertEqual(res['error']['code'], expected_code, (kind, res))
                        self.assertTrue(res['error']['details'].get('outcomeUnknown'), (kind, res))
                finally:
                    srv.close()
                    await srv.wait_closed()

    async def test_cli_fallback_for_secret_file_flags(self):
        from unittest.mock import AsyncMock, patch

        async def noop(_r, writer):
            writer.close()

        with tempfile.TemporaryDirectory(prefix='pgmcp-') as tmp:
            sock_path = str(Path(tmp) / 'session.sock')
            srv = await asyncio.start_unix_server(noop, path=sock_path)
            try:
                def make_proc():
                    proc = AsyncMock()
                    proc.returncode = 0
                    proc.communicate.return_value = (b'{}', b'')
                    return proc

                for method, params, expected_flag in [
                    ('setup.storeShortenerKey', {'profileId': 's', 'expectedRevision': 'r', 'keyFile': '/tmp/k'}, '--key-file'),
                    ('setup.testDestination', {'profileId': 'p', 'expectedRevision': 'r', 'credentialsFile': '/tmp/c'}, '--credentials-file'),
                    ('setup.storeCredentials', {'profileId': 'p'}, '--params-stdin'),
                ]:
                    with patch('asyncio.create_subprocess_exec', side_effect=lambda *a, **k: make_proc()) as start:
                        await CliAdapter('putgd-cli', sock_path).call(method, params)
                        self.assertEqual(start.call_count, 1, method)
                        self.assertIn(expected_flag, start.call_args.args, method)
            finally:
                srv.close()
                await srv.wait_closed()


class CustomUploaderResidentTests(unittest.IsolatedAsyncioTestCase):
    """#1361 through the MCP helper against a real private resident and the scripted loopback
    receiver (tests/fixtures/http_uploader_server.py): import a .sxcu, test, upload, retry a
    lost reply, delete, and check its token is in nothing the resident wrote. Set PUTGD_APP
    and PUTGD_CLI to the built production binaries. Synthetic token; nothing leaves loopback."""
    TOKEN = 'putgd-synthetic-uploader-token-not-real'

    async def asyncSetUp(self):
        self.cli, self.app = os.environ.get('PUTGD_CLI'), os.environ.get('PUTGD_APP')
        if not self.cli or not self.app:
            self.fail('PUTGD_CLI and PUTGD_APP must select the built production putgd-cli and putgd')
        repository = Path(__file__).resolve().parents[2]
        self.directory = tempfile.TemporaryDirectory(prefix='putgd-mcp-')
        # Registered before anything starts: a cleanup also runs when the rest of this setup fails.
        self.addAsyncCleanup(self.stop_processes)
        self.root = Path(self.directory.name)
        runtime = self.root / 'rt'
        runtime.mkdir(mode=0o700)
        self.socket = str(runtime / 'putgd/session.sock')
        self.assertLessEqual(len(self.socket.encode('utf-8')), 107, 'Test socket exceeds Linux path limit')
        environment = os.environ | {'QT_QPA_PLATFORM': 'offscreen', 'XDG_RUNTIME_DIR': str(runtime), 'XDG_CONFIG_HOME': str(self.root / 'config'),
                                    'XDG_DATA_HOME': str(self.root / 'data'), 'XDG_STATE_HOME': str(self.root / 'state'),
                                    'XDG_CACHE_HOME': str(self.root / 'cache'), 'XDG_SESSION_TYPE': 'unspecified', 'XDG_CURRENT_DESKTOP': 'putgd-mcp-fixture'}
        for key in ('DISPLAY', 'WAYLAND_DISPLAY', 'DBUS_SESSION_BUS_ADDRESS', 'SESSION_MANAGER'):
            environment.pop(key, None)
        self.receiver = subprocess.Popen([sys.executable, str(repository / 'tests/fixtures/http_uploader_server.py')], stdout=subprocess.PIPE, text=True)
        self.base = 'http://127.0.0.1:' + self.receiver.stdout.readline().strip()
        self.log = (self.root / 'resident.log').open('w')
        self.resident = subprocess.Popen([self.app, '--background'], env=environment, stdout=self.log, stderr=self.log)
        deadline = time.monotonic() + 15
        while not Path(self.socket).exists() and self.resident.poll() is None and time.monotonic() < deadline:
            await asyncio.sleep(.05)
        self.assertTrue(Path(self.socket).exists(), 'Private resident did not start')

    async def stop_processes(self):
        for process in (getattr(self, 'resident', None), getattr(self, 'receiver', None)):
            if process is not None and process.poll() is None:
                process.terminate()
                try:
                    process.wait(10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
        if getattr(self, 'receiver', None) is not None:
            self.receiver.stdout.close()
        if hasattr(self, 'log'):
            self.log.close()
        if hasattr(self, 'directory'):
            self.directory.cleanup()

    def receiver_call(self, path, body=None):
        request = urllib.request.Request(self.base + path, data=None if body is None else json.dumps(body).encode(),
                                         headers={'Content-Type': 'application/json'}, method='GET' if body is None else 'POST')
        with urllib.request.urlopen(request, timeout=10) as reply:
            return json.loads(reply.read())

    def stored(self):
        return [entry for entry in self.receiver_call('/__state')['files'].values() if not entry['deleted']]

    def fetch(self, link):
        try:
            with urllib.request.urlopen(link, timeout=10) as reply:
                return reply.status, reply.read()
        except urllib.error.HTTPError as error:
            return error.code, b''

    def files_with_token(self):
        found = []
        for path in self.root.rglob('*'):
            if path.is_file() and path.suffix != '.sxcu' and self.TOKEN.encode() in path.read_bytes():
                found.append(str(path.relative_to(self.root)))
        return found

    async def test_destination_uses_credentials_file_without_saving(self):
        adapter = CliAdapter(self.cli, self.socket)
        server = create_server(adapter)
        before = (await adapter.call('settings.get', {}))['result']
        rev = before['metadata']['acceptedRevision']
        profile = {
            'id': 'ephemeral-http', 'label': 'Ephemeral HTTP', 'provider': 'custom-http',
            'settings': {
                'requestMethod': 'POST', 'requestUrl': self.base + '/upload/json', 'body': 'multipart',
                'allowInsecureHttp': False, 'secrets': [],
                'fileFormName': 'file', 'headers': [{'name': 'Authorization', 'secret': True}],
                'parameters': [], 'arguments': [], 'data': '', 'dataSecret': False, 'accepts': ['image', 'text', 'file'],
                'connectTimeoutMs': 10000, 'requestTimeoutMs': 60000,
                'responseUrl': '{json:files[0].url}', 'thumbnailUrl': '', 'deletionUrl': '{json:files[0].delete}', 'errorMessage': ''
            },
            'credentials': {'mode': 'keychain', 'reference': 'putgd/http/ephemeral-http'}
        }
        patched = (await server.call_tool('patch_configuration', {
            'patch': {'profiles': list(before['document']['profiles']) + [profile]},
            'expected_revision': rev
        })).structured_content
        self.assertTrue(patched['ok'], patched)
        rev = (await adapter.call('settings.get', {}))['result']['metadata']['acceptedRevision']

        # A brand-new destination never reports locked=True.
        hint = (await server.call_tool('get_destination_credentials', {
            'profile_id': 'ephemeral-http', 'expected_revision': rev
        })).structured_content
        self.assertTrue(hint['ok'], hint)
        self.assertFalse(hint['result']['available'])
        self.assertFalse(hint['result']['locked'])

        # Relative path is refused by schema/validation; world-readable file is refused by CLI.
        bad_rel = (await server.call_tool('test_destination', {
            'profile_id': 'ephemeral-http', 'expected_revision': rev, 'credentials_file': 'relative.json'
        })).structured_content
        self.assertEqual(bad_rel['error']['code'], 'invalid_request')

        cred_file = self.root / 'dest-test-creds.json'
        cred_file.write_text(json.dumps({'values': {'headers/Authorization': 'Bearer ' + self.TOKEN}}))
        cred_file.chmod(0o644)
        bad_perm = (await server.call_tool('test_destination', {
            'profile_id': 'ephemeral-http', 'expected_revision': rev, 'credentials_file': str(cred_file)
        })).structured_content
        self.assertEqual(bad_perm['error']['code'], 'credentials_file')

        cred_file.chmod(0o600)
        started = (await server.call_tool('test_destination', {
            'profile_id': 'ephemeral-http', 'expected_revision': rev, 'credentials_file': str(cred_file)
        })).structured_content
        cred_file.unlink()
        self.assertTrue(started['ok'], started)
        for _ in range(100):
            job = (await server.call_tool('get_setup_job', {'id': started['result']['setupId']})).structured_content['result']
            if job['state'] != 'running':
                break
            await asyncio.sleep(.1)
        self.assertEqual(job['state'], 'completed', job)
        self.assertTrue(job['result'].get('ephemeralCredentials'))
        self.assertEqual(job['result']['uploadStatus'], 'uploaded')
        self.assertEqual(job['result']['cleanupStatus'], 'removed')
        self.assertNotIn(self.TOKEN, json.dumps(job))
        self.assertEqual(self.stored(), [])
        # Credentials were never saved and never written to disk.
        after_hint = (await server.call_tool('get_destination_credentials', {
            'profile_id': 'ephemeral-http', 'expected_revision': rev
        })).structured_content
        self.assertFalse(after_hint['result']['available'])
        self.assertEqual(self.files_with_token(), [])

    async def test_import_test_upload_retry_delete_and_no_token_on_disk(self):
        sxcu = self.root / 'scripted receiver.sxcu'
        sxcu.write_text(json.dumps({
            'Version': '17.0.0', 'Name': 'Scripted receiver', 'DestinationType': 'ImageUploader, TextUploader, FileUploader', 'RequestMethod': 'POST',
            'RequestURL': self.base + '/upload/json', 'Headers': {'Authorization': 'Bearer ' + self.TOKEN}, 'Body': 'MultipartFormData',
            'FileFormName': 'file', 'URL': '{json:files[0].url}', 'DeletionURL': '{json:files[0].delete}', 'ErrorMessage': '{json:error}'}))
        sxcu.chmod(0o600)
        shortener = self.root / 'shortener.sxcu'
        shortener.write_text(json.dumps({'Version': '17.0.0', 'DestinationType': 'URLShortener', 'RequestURL': self.base + '/shorten'}))
        payload = self.root / 'synthetic.png'
        payload.write_bytes(synthetic_png())
        parameters = StdioServerParameters(command=sys.executable, args=['-m', 'share_mcp.server', '--cli', self.cli, '--socket', self.socket])
        async with stdio_client(parameters) as (read, write):
            async with ClientSession(read, write) as session:
                await session.initialize()

                async def call(name, args):
                    reply = await session.call_tool(name, args)
                    self.assertFalse(reply.is_error, reply)
                    self.assertNotIn(self.TOKEN, json.dumps(reply.structured_content), name + ' returned the token')
                    return reply.structured_content

                async def until(name, args, done, seconds=30):
                    deadline = time.monotonic() + seconds
                    while True:
                        reply = await call(name, args)
                        if (reply['ok'] and done(reply['result'])) or time.monotonic() > deadline:
                            return reply
                        await asyncio.sleep(.1)

                async def revision():
                    return (await call('inspect', {}))['result']['configuration']['result']['metadata']['observedRevision']

                refused = await call('import_custom_uploader', {'path': str(shortener), 'expected_revision': await revision(), 'credential_mode': 'session'})
                self.assertEqual(refused['error']['code'], 'sxcu_unsupported_type', refused)
                stale = await call('import_custom_uploader', {'path': str(sxcu), 'expected_revision': 'stale', 'credential_mode': 'session'})
                self.assertEqual(stale['error']['code'], 'config_conflict', stale)
                imported = await call('import_custom_uploader', {'path': str(sxcu), 'expected_revision': await revision(), 'profile_id': 'scripted',
                                                                 'credential_mode': 'session'})
                self.assertTrue(imported['ok'], imported)
                self.assertEqual(imported['result']['profileId'], 'scripted')
                self.assertEqual(imported['result']['label'], 'Scripted receiver')
                self.assertEqual(imported['result']['storedValues'], ['header Authorization'])
                self.assertEqual(imported['result']['credentials'], {'mode': 'session'})
                # The configuration holds the header's name and a reference, never its value.
                configuration = (await call('inspect', {}))['result']['configuration']['result']
                profile = next(entry for entry in configuration['document']['profiles'] if entry['id'] == 'scripted')
                self.assertEqual(profile['provider'], 'custom-http')
                self.assertEqual(profile['settings']['headers'], [{'name': 'Authorization', 'secret': True}])
                self.assertEqual(profile['settings']['responseUrl'], '{json:files[0].url}')
                self.assertEqual(profile['credentials'], {'mode': 'session', 'reference': None})
                # What the resident saved is what schemas/config.schema.json describes.
                from jsonschema import Draft202012Validator
                Draft202012Validator(json.loads((Path(__file__).resolve().parents[2] / 'schemas/config.schema.json').read_text(encoding='utf-8'))).validate(configuration['document'])
                current = configuration['metadata']['observedRevision']
                hint = await call('get_destination_credentials', {'profile_id': 'scripted', 'expected_revision': current})
                self.assertEqual(hint['result']['storedValues'], ['headers/Authorization'])
                self.assertEqual(hint['result']['missingValues'], [])
                # A second import cannot take the same ID.
                again = await call('import_custom_uploader', {'path': str(sxcu), 'expected_revision': current, 'profile_id': 'scripted', 'credential_mode': 'session'})
                self.assertEqual(again['error']['code'], 'profile_exists', again)

                started = await call('test_destination', {'profile_id': 'scripted', 'expected_revision': current})
                self.assertTrue(started['ok'], started)
                job = await until('get_setup_job', {'id': started['result']['setupId']}, lambda result: result['state'] != 'running')
                self.assertEqual(job['result']['state'], 'completed', job)
                self.assertEqual(job['result']['result']['uploadStatus'], 'uploaded')
                self.assertTrue(job['result']['result']['publicReachable'])
                self.assertEqual(job['result']['result']['cleanupStatus'], 'removed')
                self.assertEqual(self.stored(), [])

                async def upload():
                    # A resident reads its saved credentials about three seconds after it
                    # starts and answers `initializing` to uploads until it has.
                    deadline = time.monotonic() + 20
                    while True:
                        accepted = await call('upload_files', {'paths': [str(payload)], 'profile_id': 'scripted'})
                        if accepted['ok'] or accepted['error']['code'] != 'initializing' or time.monotonic() > deadline:
                            break
                        await asyncio.sleep(.25)
                    self.assertTrue(accepted['ok'], accepted)
                    operation = accepted['result']['operationId']
                    finished = await until('get_operation', {'id': operation}, lambda result: result['state'] in ('completed', 'partial', 'failed', 'cancelled'))
                    records = (await call('list_history', {'limit': 20}))['result']['records']
                    return operation, finished['result'], next(record for record in records if record['operationId'] == operation)

                operation, finished, record = await upload()
                self.assertEqual(finished['state'], 'completed', finished)
                self.assertEqual(record['uploadStatus'], 'uploaded')
                link = record['receipt']['directUrl']
                self.assertEqual(self.fetch(link), (200, synthetic_png()))
                upload_event = [event for event in self.receiver_call('/__state')['events'] if event['call'] == 'upload'][-1]
                self.assertEqual(upload_event['headers']['authorization'], 'Bearer ' + self.TOKEN)
                # Deletion from History: prepared with its effect, then confirmed.
                entry = await call('get_history_entry', {'id': record['id']})
                self.assertTrue(entry['result']['capabilities']['delete'])
                self.assertTrue(entry['result']['capabilities']['referenceDelete'])
                self.assertFalse(entry['result']['capabilities']['stat'])
                prepared = await call('delete_history_uploads', {'ids': [record['id']]})
                self.assertIn('deletion URL', prepared['result']['targets'][0]['effect'])
                confirmed = await call('delete_history_uploads', {'ids': [record['id']], 'acknowledgement': prepared['result']['acknowledgement']})
                self.assertTrue(confirmed['ok'], confirmed)
                removed = await until('get_history_entry', {'id': record['id']}, lambda result: result['remoteStatus'] == 'removed')
                self.assertEqual(removed['result']['remoteStatus'], 'removed', removed)
                self.assertEqual(self.fetch(link)[0], 404)
                # Gone online, it's now only here: Delete… lists what goes, and nothing goes without that list.
                listed = await call('delete_history_files', {'ids': [record['id']]})
                self.assertEqual([target['historyId'] for target in listed['result']['targets']], [record['id']])
                refused = await call('delete_history_files', {'ids': [record['id']], 'acknowledgement': 'f' * 64})
                self.assertEqual(refused['error']['code'], 'delete_confirmation_changed')
                deleted = await call('delete_history_files', {'ids': [record['id']], 'acknowledgement': listed['result']['acknowledgement']})
                self.assertEqual(deleted['result']['removed'], 1, deleted)
                self.assertEqual((await call('get_history_entry', {'id': record['id']}))['error']['code'], 'history_not_found')

                # A reply lost after the file was stored: unknown, never resent on its own,
                # and the explicit retry leaves a second copy, as History says it may.
                self.receiver_call('/__rules', {'rules': [{'call': 'upload', 'store': True, 'drop': True}]})
                operation, finished, record = await upload()
                self.assertEqual(finished['state'], 'partial', finished)
                self.assertEqual(record['uploadStatus'], 'unknown')
                self.assertEqual(record['error']['code'], 'http_outcome_unknown')
                self.assertIn('second copy', record['error']['message'])
                self.assertEqual(len(self.stored()), 1)
                entry = await call('get_history_entry', {'id': record['id']})
                self.assertTrue(entry['result']['capabilities']['serverNamesObjects'])
                # #1753: the error log keeps it, open, with Retry; its Retry step is operation.retry, and
                # the upload that then works marks the same entry resolved.
                logged = await until('list_errors', {'operation_id': operation}, lambda result: result['entries'])
                problem = logged['result']['entries'][0]
                self.assertEqual((problem['kind'], problem['code'], problem['historyId'], problem['resolved']),
                                 ('upload', 'http_outcome_unknown', record['id'], False), problem)
                self.assertIn('retry', problem['nextSteps'])
                retried = await call('act_on_error', {'id': problem['id'], 'action': 'retry'})
                self.assertTrue(retried['ok'], retried)
                self.assertEqual(retried['result']['method'], 'operation.retry')
                finished = await until('get_operation', {'id': operation}, lambda result: result['state'] in ('completed', 'failed', 'cancelled'))
                self.assertEqual(finished['result']['state'], 'completed', finished)
                self.assertEqual(len(self.stored()), 2)
                resolved = await until('get_error', {'id': problem['id']}, lambda result: result['resolved'])
                self.assertTrue(resolved['result']['resolved'], resolved)
                cleared = await call('clear_errors', {'resolved_only': True})
                self.assertGreaterEqual(cleared['result']['removed'], 1, cleared)
                self.assertEqual((await call('get_error', {'id': problem['id']}))['error']['code'], 'error_not_found')

                # Diagnostics packages, with names kept and hashed: neither carries the token.
                for index, names in enumerate((True, False)):
                    package = self.root / f'package-{index}.zip'
                    bundle = await call('create_diagnostics_bundle', {'output': str(package), 'include_names': names})
                    self.assertTrue(bundle['ok'], bundle)
                    with zipfile.ZipFile(package) as archive:
                        members = archive.namelist()
                        self.assertIn('config.redacted.json', members)
                        for member in members:
                            self.assertNotIn(self.TOKEN.encode(), archive.read(member), member)
                        redacted = json.loads(archive.read('config.redacted.json'))
                    packaged = next(entry for entry in redacted['profiles'] if entry['provider'] == 'custom-http')
                    self.assertEqual(packaged['settings']['headers'], [{'name': 'Authorization', 'secret': True}] if names else packaged['settings']['headers'])
                    self.assertTrue(all('value' not in row for row in packaged['settings']['headers']))
                    self.assertEqual(packaged['credentials'], {'mode': 'session'})
        # Configuration, journal, artifacts, logs and both packages: the token is in none of them.
        self.assertEqual(self.files_with_token(), [])
        self.assertTrue((self.root / 'config/putgd/config.json').is_file())
        self.assertTrue(any((self.root / 'state/putgd/logs').glob('*.jsonl')))


if __name__ == '__main__':
    unittest.main()
