#!/usr/bin/env python3
"""Scripted Chromium DevTools pipe + image host fixture for putgd-imgur-worker integration tests."""
import http.server
import json
import os
import random
import re
import string
import sys
import threading

STATE = os.environ.get('IMGUR_FAKE_STATE', '')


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
    def __init__(self, emit):
        self.emit = lambda report: (emit({'m': report['m'], 'u': report['u'], 'p': 'start', 'a': report.get('a', '')}), emit(report))
        self.base = ''
        self.notice = ''

    def navigate(self, url, intercept):
        self.base = url.split('/upload')[0] if '/upload' in url else url.rsplit('/', 1)[0]
        intercept(url)
        intercept('https://s.imgur.com/desktop-assets/js/main.js')
        intercept('https://ads.example.net/track.js')

    def evaluate(self, expression):
        if 'is_authed' in expression and 'JSON.stringify(/' in expression:
            return json.dumps(False)
        if 'readyState' in expression:
            return json.dumps({'ready': True, 'state': 'complete', 'authed': False,
                               'large': False, 'captcha': False, 'text': self.notice or 'Upload images', 'origin': self.base})
        if 'DELETE' in expression or '/delete/' in expression:
            for key in re.findall(r'"(del[A-Za-z0-9]{12})"', expression):
                path = os.path.join(STATE, 'hashes', key)
                if os.path.exists(path):
                    open(state('deleted', open(path).read().strip()), 'w').close()
            return json.dumps({'image': {'s': 200, 'b': '{"data":true,"success":true,"status":200}'},
                               'album': {'s': 200, 'b': '{"data":true,"success":true,"status":200}'}})
        return json.dumps(None)

    def set_file(self, path):
        with open(path, 'rb') as f:
            data = f.read()
        if os.path.splitext(path)[1].lower() not in ('.png', '.apng', '.jpg', '.jpeg', '.gif'):
            self.notice = "Sorry, you can't upload that type of file"
            return
        api = 'https://api.imgur.com/3/'
        auth = 'Client-ID fixtureclient1'
        album = {'id': 'alb' + token(4), 'deletehash': 'albdel' + token(8)}
        self.emit({'m': 'POST', 'u': api + 'album', 's': 200, 'b': json.dumps({'data': album, 'success': True}), 'a': auth})
        self.emit({'m': 'POST', 'u': api + 'upload/checkcaptcha', 's': 200, 'b': json.dumps({'data': {'OverLimit': 0, 'UploadCount': 1}}), 'a': auth})
        image = token(7)
        with open(state('uploaded', image), 'wb') as f:
            f.write(data)
        deletehash = 'del' + token(12)
        with open(state('hashes', deletehash), 'w') as f:
            f.write(image)
        link = f'{self.base}/{image}.png'
        self.emit({'m': 'POST', 'u': api + 'upload', 's': 200, 'a': auth,
                   'b': json.dumps({'data': {'id': image, 'deletehash': deletehash, 'link': link, 'type': 'image/png', 'size': len(data)}, 'success': True})})
        self.emit({'m': 'PUT', 'u': api + 'album/' + album['deletehash'], 's': 200, 'b': '{"success":true}', 'a': auth})


def run_cdp():
    read_fd, write_fd = 3, 4
    out_lock = threading.Lock()

    def send(message):
        with out_lock:
            os.write(write_fd, json.dumps(message).encode() + b'\0')

    page = Page(lambda report: send({'method': 'Runtime.bindingCalled', 'sessionId': 'S1', 'params': {'name': 'putgdReport', 'payload': json.dumps(report)}}))

    def intercept(url):
        send({'method': 'Fetch.requestPaused', 'sessionId': 'S1', 'params': {'requestId': 'R' + token(5), 'request': {'url': url}}})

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
    print(server.server_address[1], flush=True)
    server.serve_forever()


def main():
    if len(sys.argv) == 4 and sys.argv[1] == '--serve':
        serve(int(sys.argv[2]), sys.argv[3])
        return
    name, arguments = os.path.basename(sys.argv[0]), sys.argv[1:]
    if len(arguments) >= 2 and arguments[0] == '--as':
        name, arguments = arguments[1], arguments[2:]
    note('launches.log', name + ' ' + ' '.join(arguments))
    run_cdp()


if __name__ == '__main__':
    main()
