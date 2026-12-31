#!/usr/bin/env python3
"""Scripted loopback stand-in for the Catbox and Litterbox APIs. Synthetic data only.

One process plays both services. It prints its port on the first line of stdout, then serves:

  POST /user/api.php                      Catbox: reqtype=fileupload [userhash] fileToUpload,
                                          reqtype=deletefiles userhash files
  POST /resources/internals/api.php       Litterbox: reqtype=fileupload time fileToUpload
  GET  /                                  the site's front page (what Test connection asks for)
  GET  /<name>                            a stored file

A successful upload answers 200 with the stored file's link on this listener
(http://127.0.0.1:<port>/<6 letters>.<ext>), as Catbox answers with https://files.catbox.moe/....
A deletion answers 200 "Files successfully deleted." for files stored with that userhash.

Control: POST /__reset, POST /__rules {rules}, GET /__state. A rule:
  {"call": "upload" | "delete" | "site", "status", "body", "remaining",
   "drop": true      close without a reply (after reading the request)
   "store": true     store the file first (with drop or status: a reply lost after storing)
   "stall": seconds  wait before answering}
"body" may use {link}, the link the upload would have answered with.
/__state answers {"uploads": [{name, reqtype, userhash, time, filename, bytes, sha256, mime}],
"deletes": [{userhash, files}], "stored": {name: {userhash, bytes}}, "requests": [paths]}.
Every userhash the fixture saw is kept as sent, so a test can prove which requests carried one.
"""
import hashlib, json, random, socket, string, sys, threading
from email.parser import BytesParser
from email.policy import HTTP
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

lock = threading.RLock()
state = {}
rules = []


def reset():
    global state, rules
    with lock:
        state = {'uploads': [], 'deletes': [], 'stored': {}, 'requests': [], 'files': {}}
        rules = []


reset()


def rule_for(call):
    with lock:
        for rule in rules:
            if rule.get('call') == call and rule.get('remaining', 1) > 0:
                rule['remaining'] = rule.get('remaining', 1) - 1
                return dict(rule)
    return None


def parse_form(handler, body):
    content_type = handler.headers.get('Content-Type', '')
    message = BytesParser(policy=HTTP).parsebytes(b'Content-Type: ' + content_type.encode() + b'\r\n\r\n' + body)
    fields, upload = {}, None
    if not message.is_multipart():
        return fields, upload
    for part in message.iter_parts():
        name = part.get_param('name', header='content-disposition')
        filename = part.get_param('filename', header='content-disposition')
        payload = part.get_payload(decode=True) or b''
        if filename is not None:
            upload = {'field': name, 'filename': filename, 'bytes': payload, 'mime': part.get_content_type()}
        else:
            fields[name] = payload.decode('utf-8', 'replace')
    return fields, upload


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *args):
        pass

    def reply(self, status, body=b'', content_type='text/plain; charset=utf-8'):
        if isinstance(body, str):
            body = body.encode()
        self.send_response(status)
        self.send_header('Content-Type', content_type)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Connection', 'close')
        self.end_headers()
        self.wfile.write(body)
        self.close_connection = True

    def drop(self):
        try:
            self.connection.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.close_connection = True

    def read_body(self):
        length = int(self.headers.get('Content-Length', '0') or 0)
        return self.rfile.read(length) if length else b''

    def link(self, name):
        return 'http://127.0.0.1:%d/%s' % (self.server.server_address[1], name)

    def do_GET(self):
        with lock:
            state['requests'].append('GET ' + self.path)
        if self.path == '/__state':
            with lock:
                view = {k: v for k, v in state.items() if k != 'files'}
                return self.reply(200, json.dumps(view), 'application/json')
        if self.path == '/':
            return self.reply(200, 'catbox fixture', 'text/html')
        return self.reply(404, 'not found')

    def do_POST(self):
        body = self.read_body()
        with lock:
            state['requests'].append('POST ' + self.path)
        if self.path == '/__reset':
            reset()
            return self.reply(200, '{}', 'application/json')
        if self.path == '/__rules':
            with lock:
                rules.extend(json.loads(body or b'{}').get('rules', []))
            return self.reply(200, '{}', 'application/json')
        litter = self.path == '/resources/internals/api.php'
        if self.path not in ('/user/api.php', '/resources/internals/api.php'):
            return self.reply(404, 'not found')
        fields, upload = parse_form(self, body)
        reqtype = fields.get('reqtype')
        if reqtype == 'fileupload':
            return self.upload(fields, upload, litter)
        return self.reply(412, 'No request type given.')

    def upload(self, fields, upload, litter):
        rule = rule_for('upload')
        if upload is None:
            return self.reply(412, 'No input file(s).')
        extension = upload['filename'].rsplit('.', 1)[-1].lower() if '.' in upload['filename'] else ''
        name = ''.join(random.choice(string.ascii_lowercase + string.digits) for _ in range(6)) + ('.' + extension if extension else '')
        record = {'name': name, 'reqtype': fields.get('reqtype'), 'userhash': fields.get('userhash'), 'time': fields.get('time'),
                  'filename': upload['filename'], 'bytes': len(upload['bytes']), 'sha256': hashlib.sha256(upload['bytes']).hexdigest(),
                  'mime': upload['mime'], 'service': 'litterbox' if litter else 'catbox'}
        store = rule is None or rule.get('store', False) or ('status' not in rule and 'body' not in rule and not rule.get('drop'))
        with lock:
            state['uploads'].append(record)
            if store:
                state['stored'][name] = {'userhash': fields.get('userhash'), 'bytes': len(upload['bytes'])}
                state['files'][name] = upload['bytes']
        if rule and rule.get('drop'):
            return self.drop()
        if rule:
            return self.reply(rule.get('status', 200), rule.get('body', self.link(name)).replace('{link}', self.link(name)))
        return self.reply(200, self.link(name))


def main():
    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    server.daemon_threads = True
    print(server.server_address[1], flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == '__main__':
    main()
