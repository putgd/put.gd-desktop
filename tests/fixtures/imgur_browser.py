#!/usr/bin/env python3
"""A scripted browser for putgd-imgur-worker's tests (no live Imgur in CI).

Run as `chromium` (any name the worker treats as Chromium) it speaks the DevTools protocol over
fds 3 and 4, NUL-delimited, as --remote-debugging-pipe does. Run as `firefox` it prints
"WebDriver BiDi listening on ws://127.0.0.1:<port>" on stderr and speaks WebDriver BiDi over a
WebSocket. Either way it plays imgur.com's upload page: it answers the worker's page checks,
takes the file the worker sets, and reports the page's album and upload calls through the hook
channel, as the real page's hook would.

`imgur_browser.py --serve <port> <state>` is the image host the links point at: GET and HEAD of
/<id>.<ext> answer 200 with the uploaded bytes until the image is deleted, then 302 to /removed.png.

State lives in IMGUR_FAKE_STATE (a folder): uploaded/<id> holds bytes, deleted/<id> marks a
deletion, decisions.log records each allowed or refused request, launches.log each start with
its arguments, pids/<pid> the browser's own pid while it runs, signals.log each SIGTERM it gets, and
files.log each file the page was given. IMGUR_FAKE_MODE chooses the page's behaviour: ok (default),
challenge, ratelimit, refuse, layout, region, signedin; or the browser's: noclose (ignores
Browser.close, ends on SIGTERM), stubborn (ignores both), nopage (Vivaldi: no first page, and a tab
it opens answers nothing until it navigates), killworker (SIGKILLs its worker on the first navigation,
then hangs until a signal ends it).
"""
import http.server
import json
import os
import random
import re
import string
import sys
import threading

STATE = os.environ.get('IMGUR_FAKE_STATE', '')
NAME = 'chromium'


def state(*parts):
    path = os.path.join(STATE, *parts)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    return path


def note(name, line):
    with open(state(name), 'a') as f:
        f.write(line + '\n')


def token(n=7):
    return ''.join(random.choice(string.ascii_letters + string.digits) for _ in range(n))


class Page:
    """imgur.com's upload page as the worker sees it."""

    def __init__(self, emit):
        # Each call is reported as it starts and again with its answer, as the page hook does.
        self.emit = lambda report: (emit({'m': report['m'], 'u': report['u'], 'p': 'start', 'a': report.get('a', '')}), emit(report))
        self.url = ''
        self.base = ''
        self.notice = ''

    def navigate(self, url, intercept):
        self.url = url
        scheme_host = url.split('/upload')[0] if '/upload' in url else url.rsplit('/', 1)[0]
        self.base = scheme_host
        # The page loads its own scripts and an ad; the worker decides each.
        intercept(url)
        intercept('https://s.imgur.com/desktop-assets/js/main.js')
        intercept('https://ads.example.net/track.js')

    def state_json(self):
        return json.dumps({'ready': True, 'state': 'complete', 'authed': False,
                           'large': False, 'captcha': False, 'text': self.notice or 'Upload images', 'origin': self.base})

    def evaluate(self, expression):
        if 'is_authed' in expression and 'JSON.stringify(/' in expression:
            return json.dumps(False)
        if 'readyState' in expression:
            return self.state_json()
        if 'putgd-handoff' in expression:
            note('banners.log', 'shown')
            return json.dumps(True)
        if 'DELETE' in expression or '/delete/' in expression:
            for key in re.findall(r'"(albdel[A-Za-z0-9]{8})"', expression):
                note('albums-deleted.log', key)
            # Only the images whose delete keys the script names.
            for key in re.findall(r'"(del[A-Za-z0-9]{12})"', expression):
                path = os.path.join(STATE, 'hashes', key)
                if os.path.exists(path):
                    open(state('deleted', open(path).read().strip()), 'w').close()
            note('deletes.log', 'api' if 'DELETE' in expression else 'page')
            return json.dumps({'image': {'s': 200, 'b': '{"data":true,"success":true,"status":200}'},
                               'album': {'s': 200, 'b': '{"data":true,"success":true,"status":200}'}})
        return json.dumps(None)

    def set_file(self, path):
        note('files.log', path)
        with open(path, 'rb') as f:
            data = f.read()
        # A browser takes a file's type from its name; Imgur's page refuses a file without an image type
        # with a notice and sends nothing.
        if os.path.splitext(path)[1].lower() not in ('.png', '.apng', '.jpg', '.jpeg', '.gif'):
            self.notice = "Sorry, you can't upload that type of file"
            return
        api = 'https://api.imgur.com/3/'
        # Imgur's page names its client ID either way: an Authorization header (played as Chromium)
        # or a client_id in the call's address (played as Firefox).
        auth = 'Client-ID fixtureclient1' if not NAME.startswith('firefox') else ''
        query = '?client_id=fixtureclient1' if NAME.startswith('firefox') else ''
        album = {'id': 'alb' + token(4), 'deletehash': 'albdel' + token(8)}
        self.emit({'m': 'POST', 'u': api + 'album' + query, 's': 200, 'b': json.dumps({'data': album, 'success': True}), 'a': auth})
        self.emit({'m': 'POST', 'u': api + 'upload/checkcaptcha', 's': 200, 'b': json.dumps({'data': {'OverLimit': 0, 'UploadCount': 1}}), 'a': auth})
        image = token(7)
        with open(state('uploaded', image), 'wb') as f:
            f.write(data)
        deletehash = 'del' + token(12)
        with open(state('hashes', deletehash), 'w') as f:
            f.write(image)
        link = f'{self.base}/{image}.png'
        self.emit({'m': 'POST', 'u': api + 'upload' + query, 's': 200, 'a': auth,
                   'b': json.dumps({'data': {'id': image, 'deletehash': deletehash, 'link': link, 'type': 'image/png', 'size': len(data)}, 'success': True})})
        self.emit({'m': 'PUT', 'u': api + 'album/' + album['deletehash'], 's': 200, 'b': '{"success":true}', 'a': auth})


# ---- Chromium: DevTools over fds 3 and 4 ----
def run_cdp():
    read_fd, write_fd = 3, 4
    out_lock = threading.Lock()

    def send(message):
        with out_lock:
            os.write(write_fd, json.dumps(message).encode() + b'\0')

    page = Page(lambda report: send({'method': 'Runtime.bindingCalled', 'sessionId': 'S1', 'params': {'name': 'putgdReport', 'payload': json.dumps(report)}}))
    pending = {}

    def intercept(url):
        rid = 'R' + token(5)
        pending[rid] = url
        send({'method': 'Fetch.requestPaused', 'sessionId': 'S1', 'params': {'requestId': rid, 'request': {'url': url}}})

    buffer = b''
    while True:
        chunk = os.read(read_fd, 65536)
        if not chunk:
            return
        buffer += chunk
        while b'\0' in buffer:
            raw, buffer = buffer.split(b'\0', 1)
            message = json.loads(raw)
            method, params, mid = message.get('method'), message.get('params', {}), message.get('id')
            result = {}
            if method == 'Target.getTargets':
                result = {'targetInfos': [{'targetId': 'T1', 'type': 'page', 'url': 'about:blank'}]}
            elif method == 'Target.createTarget':
                result = {'targetId': 'T1'}
            elif method == 'Target.attachToTarget':
                result = {'sessionId': 'S1'}
            elif method == 'Page.navigate':
                send({'id': mid, 'sessionId': 'S1', 'result': {'frameId': 'F1'}})
                page.navigate(params['url'], intercept)
                continue
            elif method in ('Fetch.continueRequest', 'Fetch.failRequest'):
                url = pending.pop(params.get('requestId'), '?')
                note('decisions.log', ('allow ' if method == 'Fetch.continueRequest' else 'refuse ') + url)
            elif method == 'Runtime.evaluate':
                expression = params.get('expression', '')
                if expression.startswith('document.querySelector('):
                    result = {'result': {'type': 'object', 'objectId': 'O1'}}
                else:
                    result = {'result': {'type': 'string', 'value': page.evaluate(expression)}}
            elif method == 'DOM.setFileInputFiles':
                send({'id': mid, 'sessionId': 'S1', 'result': {}})
                page.set_file(params['files'][0])
                continue
            elif method == 'Browser.close':
                send({'id': mid, 'result': {}})
                return
            reply = {'id': mid, 'result': result}
            if 'sessionId' in message:
                reply['sessionId'] = message['sessionId']
            send(reply)


# ---- The image host the links point at ----
def serve(port, folder):
    global STATE
    STATE = folder

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def answer(self, body):
            image = self.path.strip('/').split('.', 1)[0]
            if os.path.exists(os.path.join(STATE, 'deleted', image)):
                self.send_response(302)
                self.send_header('Location', '/removed.png')
                self.send_header('Content-Length', '0')
                self.end_headers()
                return
            path = os.path.join(STATE, 'uploaded', image)
            if not image or not os.path.exists(path):
                self.send_response(404)
                self.send_header('Content-Length', '0')
                self.end_headers()
                return
            data = open(path, 'rb').read()
            self.send_response(200)
            self.send_header('Content-Type', 'image/png')
            self.send_header('Content-Length', str(len(data)))
            self.end_headers()
            if body:
                self.wfile.write(data)

        def do_HEAD(self):
            self.answer(False)

        def do_GET(self):
            self.answer(True)

    server = http.server.ThreadingHTTPServer(('127.0.0.1', port), Handler)
    # Port 0 picks a free one; the first line says which.
    print(server.server_address[1], flush=True)
    server.serve_forever()


def main():
    if len(sys.argv) == 4 and sys.argv[1] == '--serve':
        serve(int(sys.argv[2]), sys.argv[3])
        return
    # The wrapper the test installs runs `imgur_browser.py --as <name> <browser arguments>`.
    name, arguments = os.path.basename(sys.argv[0]), sys.argv[1:]
    if len(arguments) >= 2 and arguments[0] == '--as':
        name, arguments = arguments[1], arguments[2:]
    global NAME
    NAME = name
    note('launches.log', name + ' ' + ' '.join(arguments))
    run_cdp()


if __name__ == '__main__':
    main()
