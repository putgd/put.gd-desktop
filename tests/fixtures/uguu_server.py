#!/usr/bin/env python3
"""Scripted loopback stand-in for a self-hosted nokonoko/Uguu server. Synthetic data only."""
import hashlib, json, random, socket, threading
from email.parser import BytesParser
from email.policy import HTTP
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ID_CHARSET = 'abcdefghijklmnopqrstuvwxyzABCDEFGHJKLMNOPQRSTUVWXYZ'
NO_FILE = {'success': False, 'errorcode': 400, 'description': 'No input file(s)'}
lock = threading.RLock()
state = {}
rules = []


def reset():
    global state, rules
    with lock:
        state = {'uploads': [], 'files': {}}
        rules = []


reset()


def rule_for(call):
    with lock:
        for rule in rules:
            if rule.get('call') == call and rule.get('remaining', 1) > 0:
                rule['remaining'] = rule.get('remaining', 1) - 1
                return dict(rule)
    return None


def parse_form(content_type, body):
    message = BytesParser(policy=HTTP).parsebytes(b'Content-Type: ' + content_type.encode() + b'\r\n\r\n' + body)
    uploads = []
    if not message.is_multipart():
        return uploads
    for part in message.iter_parts():
        name = part.get_param('name', header='content-disposition')
        filename = part.get_param('filename', header='content-disposition')
        if filename is not None:
            uploads.append({'field': name, 'filename': filename, 'bytes': part.get_payload(decode=True) or b'', 'mime': part.get_content_type()})
    return uploads


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *args):
        pass

    def reply(self, status, body=b'', content_type='application/json; charset=UTF-8'):
        if isinstance(body, (dict, list)):
            body = json.dumps(body, indent=4)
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

    def url(self, name):
        return 'http://127.0.0.1:%d/files/%s' % (self.server.server_address[1], name)

    def do_POST(self):
        length = int(self.headers.get('Content-Length', '0') or 0)
        body = self.rfile.read(length) if length else b''
        if self.path == '/__reset':
            reset()
            return self.reply(200, {})
        if self.path == '/__rules':
            with lock:
                rules.extend(json.loads(body or b'{}').get('rules', []))
            return self.reply(200, {})
        if self.path != '/upload.php':
            return self.reply(404, '<html><body>404 Not Found</body></html>', 'text/html')
        uploads = [u for u in parse_form(self.headers.get('Content-Type', ''), body) if u['field'] == 'files[]']
        if not uploads:
            return self.reply(400, NO_FILE)
        upload = uploads[0]
        extension = upload['filename'].rsplit('.', 1)[-1].lower() if '.' in upload['filename'] else ''
        rule = rule_for('upload')
        name = ''.join(random.choice(ID_CHARSET) for _ in range(8)) + ('.' + extension if extension else '')
        record = {'name': name, 'field': upload['field'], 'filename': upload['filename'], 'bytes': len(upload['bytes']),
                  'sha256': hashlib.sha256(upload['bytes']).hexdigest(), 'mime': upload['mime']}
        store = rule is None or rule.get('store', False) or ('status' not in rule and 'body' not in rule and not rule.get('drop'))
        with lock:
            state['uploads'].append(record)
            if store:
                state['files'][name] = upload['bytes']
        if rule and rule.get('drop'):
            return self.drop()
        success = {'success': True, 'files': [{'hash': hashlib.sha256(upload['bytes']).hexdigest()[:16], 'filename': name,
                                                'url': self.url(name), 'size': len(upload['bytes']), 'dupe': False}]}
        if rule:
            body = rule.get('body')
            if body is None:
                return self.reply(rule.get('status', 200), success)
            if isinstance(body, str):
                body = body.replace('{url}', self.url(name)).replace('{size}', str(len(upload['bytes'])))
            return self.reply(rule.get('status', 200), body, rule.get('contentType', 'application/json; charset=UTF-8'))
        return self.reply(200, success)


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
