#!/usr/bin/python3
"""Prepares a fresh lab desktop for the "several hotkeys" mock, then keeps it until someone stops it.

Runs inside the desktop container (desktop.py starts it there). Everything it makes is made up: two
destinations answered by a small server on 127.0.0.1, one of them able to show encrypted pages, and
two extra hotkeys. Nothing leaves the container.

/tmp/mock-stop ends it. /tmp/mock-ready appears when the desktop is ready to use."""
import email.parser
import email.policy
import html
import http.server
import json
import os
import pathlib
import socket
import struct
import subprocess
import sys
import threading
import time
import uuid

PORT = 8787
STORE = pathlib.Path('/tmp/mock-received')
PLACES = {'pictures': 'Team pictures', 'files': 'Work files'}
HOLD = int(os.environ.get('MOCK_MINUTES', '0')) or json.loads(pathlib.Path('/lab-test/settings.json').read_text()).get('mockMinutes', 60)


class Receiver(http.server.BaseHTTPRequestHandler):
    """Two made-up upload services, and a page that shows what each of them got."""
    def log_message(self, *_):
        pass

    def answer(self, status, body, kind='text/html'):
        self.send_response(status)
        self.send_header('Content-Type', kind)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        if self.command != 'HEAD':
            self.wfile.write(body)

    def file(self):
        place, _, name = self.path.split('?')[0].strip('/').partition('/')
        path = STORE / place / name
        return path if place in PLACES and name and '/' not in name and path.is_file() else None

    def do_POST(self):
        place = self.path.strip('/')
        body = self.rfile.read(int(self.headers['Content-Length']))
        if place not in PLACES:
            return self.answer(404, b'')
        message = email.parser.BytesParser(policy=email.policy.HTTP).parsebytes(
            b'Content-Type: ' + self.headers['Content-Type'].encode() + b'\r\n\r\n' + body)
        part = next(p for p in message.iter_parts() if p.get_filename())
        name = uuid.uuid4().hex[:8] + pathlib.Path(part.get_filename()).suffix
        (STORE / place / name).write_bytes(part.get_payload(decode=True))
        link = f'http://127.0.0.1:{PORT}/{place}/{name}'
        self.answer(200, json.dumps({'url': link, 'delete': link + '?delete'}).encode(), 'application/json')

    def do_GET(self):
        if self.path == '/':
            return self.answer(200, page().encode())
        path = self.file()
        if not path:
            return self.answer(404, b'<h1>Gone</h1>')
        if self.path.endswith('?delete'):
            path.unlink()
            return self.answer(200, b'Deleted')
        kind = {'.png': 'image/png', '.html': 'text/html', '.mp4': 'video/mp4', '.webm': 'video/webm'}
        self.answer(200, path.read_bytes(), kind.get(path.suffix, 'application/octet-stream'))

    do_HEAD = do_GET


def page():
    out = []
    for place, label in PLACES.items():
        rows = []
        for path in sorted((STORE / place).iterdir(), key=lambda p: -p.stat().st_mtime)[:6]:
            at = time.strftime('%H:%M:%S', time.localtime(path.stat().st_mtime))
            inside = (f'<img src="/{place}/{path.name}">' if path.suffix == '.png' else
                      '<div class="lock">Encrypted page<br><small>This server can\'t read it</small></div>'
                      if path.suffix == '.html' else f'<div class="lock">{html.escape(path.suffix[1:])}</div>')
            rows.append(f'<a href="/{place}/{path.name}">{inside}<span>{at}</span></a>')
        out.append(f'<section><h2>{label}</h2><div>{"".join(rows) or "<p>Nothing yet</p>"}</div></section>')
    return ('<!doctype html><meta charset="utf-8"><meta http-equiv="refresh" content="2"><title>What arrived</title><style>'
            'body{font:15px system-ui;margin:24px;background:#eef1f4;color:#20262c}h1{font-size:20px}h2{font-size:16px}'
            'section{background:#fff;border-radius:10px;padding:8px 18px 16px;margin:14px 0}section div{display:flex;flex-wrap:wrap;gap:12px}'
            'a{color:inherit;text-decoration:none;text-align:center;font-size:12px}img,.lock{width:150px;height:96px;object-fit:cover;'
            'border-radius:6px;border:1px solid #cdd4db;display:block!important}.lock{background:#263238;color:#fff;box-sizing:border-box;'
            'padding-top:30px;margin-bottom:2px}p{color:#78828c}</style>'
            '<h1>What arrived at the made-up destinations</h1>' + ''.join(out))


def cli(method, **params):
    done = subprocess.run(['putgd-cli', method, json.dumps(params)], capture_output=True, text=True, timeout=60)
    reply = json.loads(done.stdout)
    if not reply['ok']:
        sys.exit(f"{method}: {reply['error']}")
    return reply['result']


def revision():
    return cli('settings.get')['metadata']['observedRevision']


def uploader(place, accepts):
    return {'id': f'mock-{place}', **({'otherUploads': 'mock-files'} if place == 'pictures' else {}), 'label': PLACES[place], 'provider': 'custom-http',
            'credentials': {'mode': 'session', 'reference': None},
            'settings': {'accepts': accepts, 'allowInsecureHttp': False, 'arguments': [], 'body': 'multipart', 'connectTimeoutMs': 10000,
                         'data': '', 'dataSecret': False, 'deletionUrl': '{json:delete}', 'errorMessage': '', 'fileFormName': 'file',
                         'headers': [], 'parameters': [], 'requestMethod': 'POST', 'requestTimeoutMs': 600000,
                         'requestUrl': f'http://127.0.0.1:{PORT}/{place}', 'responseUrl': '{json:url}', 'secrets': [], 'thumbnailUrl': ''}}


def check(profile):
    """put.gd's own test of a destination. It also decides whether encrypted links work there."""
    job = cli('setup.testDestination', profileId=profile, expectedRevision=revision())['setupId']
    for _ in range(300):
        state = cli('setup.inspect', id=job)
        if state['state'] != 'running':
            print('tested', profile, json.dumps(state), flush=True)
            return
        time.sleep(0.2)


def browser():
    profile = pathlib.Path('/tmp/mock-firefox')
    profile.mkdir(exist_ok=True)
    (profile / 'user.js').write_text(''.join(f'user_pref("{name}", {value});\n' for name, value in {
        'browser.aboutwelcome.enabled': 'false', 'browser.preonboarding.enabled': 'false', 'datareporting.policy.dataSubmissionEnabled': 'false',
        'browser.startup.homepage_override.mstone': '"ignore"', 'browser.shell.checkDefaultBrowser': 'false',
        'termsofuse.bypassNotification': 'true', 'browser.toolbars.bookmarks.visibility': '"never"'}.items()))
    subprocess.Popen(['firefox', '--profile', str(profile), '--new-window', f'http://127.0.0.1:{PORT}/'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(7)


def settings():
    cli('ui.show', view='settings')
    time.sleep(2)
    cli('ui.settingsPage', action='show', page='Shortcuts')


def front():
    """Clicks put.gd's own window to the front, since GNOME may leave it behind the browser, and scrolls to where a hotkey is added."""
    desktop = socket.create_connection(('127.0.0.1', 5900), 10)
    wait = lambda size: desktop.recv(size, socket.MSG_WAITALL)
    wait(12)
    desktop.sendall(b'RFB 003.008\n')
    wait(wait(1)[0])
    desktop.sendall(b'\1')
    wait(4)
    desktop.sendall(b'\1')
    wait(struct.unpack('>20xI', wait(24))[0])
    for x, y, buttons in [(262, 930, 0), (262, 930, 1), (262, 930, 0), (640, 700, 0)] + [(640, 700, 16), (640, 700, 0)] * 10 + [(1500, 930, 0)]:
        desktop.sendall(struct.pack('>BBHH', 5, buttons, x, y))
        time.sleep(0.15)
    desktop.close()


def main():
    for place in PLACES:
        (STORE / place).mkdir(parents=True, exist_ok=True)
    server = http.server.ThreadingHTTPServer(('127.0.0.1', PORT), Receiver)
    threading.Thread(target=server.serve_forever, daemon=True).start()

    actions = cli('settings.get')['document']['actions']
    for name, action in actions.items():
        if 'destination' in action:
            action.update(destination='default', profileId=None)
    # Keys that a browser showing this desktop passes on, and that no desktop here uses.
    actions['region']['shortcut'] = 'Ctrl+Alt+1'
    for name in ('window', 'desktop'):
        actions[name]['shortcut'] = ''
    actions.setdefault('repeat', {})['shortcut'] = 'Ctrl+Alt+9'
    cli('settings.patch', expectedRevision=revision(), patch={
        'profiles': [uploader('pictures', ['image']), uploader('files', ['image', 'text', 'file'])],
        'captureDefaults': {'destination': 'upload', 'profileId': 'mock-pictures', 'publicationMode': 'default'},
        'actions': actions, 'archive': {'keepUploads': True},
        'extraHotkeys': [
            {'id': 'extra1', 'action': 'region', 'output': 'upload', 'profileId': 'mock-files', 'encrypt': True, 'shortcut': 'Ctrl+Alt+2'},
            {'id': 'extra2', 'action': 'region', 'output': 'copy', 'profileId': None, 'encrypt': False, 'shortcut': 'Ctrl+Alt+3'}]})
    check('mock-pictures')
    check('mock-files')
    browser()
    settings()
    front()
    pathlib.Path('/tmp/mock-ready').touch()
    print('ready', flush=True)
    end = time.monotonic() + HOLD * 60
    while time.monotonic() < end and not pathlib.Path('/tmp/mock-stop').exists():
        time.sleep(1)


main()
