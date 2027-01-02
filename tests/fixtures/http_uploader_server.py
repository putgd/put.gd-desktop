#!/usr/bin/env python3
"""Scripted loopback receiver for custom HTTP uploader, resident lifecycle, and MCP tests.

Supports:
  /upload/json        {"files":[{"url","thumb","delete"}],"id"}
  /upload/nolink      200 with nothing a template finds
  /upload/pretend     JSON whose deletion URL answers 200 and deletes nothing
  /upload/away        302 to /result/<id> on another host name (localhost)
  /upload/moved-away  307 to /upload/json on another host name (localhost)
  /rest/v3/short-urls Shlink shortener test/create/delete endpoints
  /api/v2/links       Kutt shortener create/delete endpoints

Control: POST /__reset {auth, token}, POST /__rules {rules}, POST /__release {barrier}, GET /__state.
"""
import hashlib, json, os, socket, sys, threading, urllib.parse, uuid
from email.parser import BytesParser
from email.policy import HTTP
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

TOKEN = 'putgd-synthetic-uploader-token-not-real'
lock = threading.RLock()
barriers = {}
OTHER_HOST = 'localhost'


def fresh():
    return {'events': [], 'rules': [], 'auth': 'header', 'token': TOKEN, 'files': {}}


state = fresh()
blobs = {}


class TruncatedRequest(Exception):
    pass


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *_):
        pass

    def origin(self, host=None):
        sent_to = self.headers.get('Host') if os.environ.get('PUTGD_HTTP_FIXTURE_TRUST_HOST') and not host else None
        if sent_to:
            return 'http://' + sent_to
        return 'http://%s:%d' % (host or '127.0.0.1', self.server.server_address[1])

    def reply(self, code, body=b'', content_type='application/json', headers=None):
        if isinstance(body, (dict, list)):
            body = json.dumps(body).encode()
        elif isinstance(body, str):
            body = body.encode()
        try:
            self.send_response(code)
            self.send_header('Content-Type', content_type)
            self.send_header('Content-Length', str(len(body)))
            for name, value in (headers or {}).items():
                self.send_header(name, value)
            self.end_headers()
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            self.close_connection = True

    def drop(self):
        try:
            self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, b'\x01\x00\x00\x00\x00\x00\x00\x00')
            self.connection.close()
        except OSError:
            pass
        self.close_connection = True

    def rule(self, call):
        with lock:
            for rule in state['rules']:
                if rule.get('call') == call and rule.get('remaining', 1) > 0:
                    rule['remaining'] = rule.get('remaining', 1) - 1
                    return rule
        return {}

    def body(self):
        length = int(self.headers.get('Content-Length') or 0)
        data = b''
        while len(data) < length:
            chunk = self.rfile.read(min(65536, length - len(data)))
            if not chunk:
                if os.environ.get('PUTGD_HTTP_FIXTURE_STRICT_BODY'):
                    raise TruncatedRequest()
                break
            data += chunk
        return data

    def record(self, call, extra=None):
        parsed = urllib.parse.urlsplit(self.path)
        kept = {k.lower(): v for k, v in self.headers.items()
                if k.lower() in ('authorization', 'content-type', 'content-length', 'accept-encoding', 'user-agent', 'host')
                or k.lower().startswith('x-')}
        event = {'call': call, 'method': self.command, 'path': parsed.path,
                 'query': dict(urllib.parse.parse_qsl(parsed.query, keep_blank_values=True)), 'headers': kept}
        event.update(extra or {})
        with lock:
            state['events'].append(event)
        return event

    def serve(self, file_id, rule):
        if rule.get('barrier'):
            with lock:
                barrier = barriers.setdefault(rule['barrier'], threading.Event())
            barrier.wait(60)
        if rule.get('status'):
            return self.reply(rule['status'], rule.get('body', ''), headers={'Location': rule['location']} if rule.get('location') else None)
        with lock:
            entry = state['files'].get(file_id)
        if not entry or entry.get('deleted'):
            return self.reply(404, {'error': 'no such file'})
        return self.reply(200, blobs[file_id], entry['type'] or 'application/octet-stream')

    def do_GET(self):
        parsed = urllib.parse.urlsplit(self.path)
        parts = parsed.path.strip('/').split('/')
        if parsed.path == '/rest/v3/short-urls':
            self.record('check-shortener')
            if self.headers.get('X-Api-Key') != TOKEN:
                return self.reply(401, {})
            return self.reply(200, {'shortUrls': {}})
        if parsed.path == '/__state':
            with lock:
                return self.reply(200, state)
        if parts[0] == 'f' and len(parts) >= 2:
            self.record('file')
            return self.serve(parts[1], self.rule('file'))
        if parts[0] == 'result' and len(parts) == 2:
            self.record('result')
            with lock:
                entry = state['files'].get(parts[1])
            if not entry:
                return self.reply(404, {'error': 'no such upload'})
            return self.reply(200, self.links(parts[1]))
        if parts[0] == 'pretend' and len(parts) == 3:
            self.record('delete', {'deleteKind': parts[0]})
            return self.reply(200, {'deleted': True})
        if parts[0] == 'delete' and len(parts) == 3:
            self.record('delete')
            rule = self.rule('delete')
            with lock:
                entry = state['files'].get(parts[1])
                valid = bool(entry) and entry['deleteToken'] == parts[2] and not entry.get('deleted')
                if valid and (not rule or rule.get('store')):
                    entry['deleted'] = True
            if rule.get('drop'):
                return self.drop()
            headers = {'Location': rule['location']} if rule.get('location') else {}
            if rule.get('status'):
                return self.reply(rule['status'], rule.get('body', ''), headers=headers)
            return self.reply(200, {'deleted': True}, headers=headers) if valid else self.reply(404, {'error': 'no such file'}, headers=headers)
        self.reply(404, {'error': 'unknown path'})

    def do_DELETE(self):
        if self.path == '/api/v2/links/5d8f0097-c731-4eb6-8204-1afd033a46ab' and self.headers.get('X-Api-Key') == TOKEN:
            self.record('delete-kutt')
            rule = self.rule('delete-kutt')
            return self.reply(rule.get('status', 200), rule.get('body', '<html>Sign in</html>'))
        if self.path == '/rest/v3/short-urls/tiny' and self.headers.get('X-Api-Key') == TOKEN:
            self.record('delete-short-link')
            if self.rule('delete-short-link').get('drop'):
                return self.drop()
            self.send_response(204)
            self.end_headers()
            return
        self.reply(404, {})

    def do_POST(self):
        if self.path == '/__reset':
            options = json.loads(self.body() or b'{}')
            with lock:
                state.clear()
                state.update(fresh())
                state.update({k: options[k] for k in ('auth', 'token') if k in options})
                blobs.clear()
            return self.reply(200, {})
        if self.path == '/__rules':
            with lock:
                state['rules'] = json.loads(self.body())['rules']
            return self.reply(200, {})
        if self.path == '/__release':
            name = json.loads(self.body())['barrier']
            with lock:
                barriers.setdefault(name, threading.Event()).set()
            return self.reply(200, {})
        if self.path == '/api/v2/links' and self.headers.get('X-Api-Key') == TOKEN:
            value = json.loads(self.body())
            if value.get('reuse') is not False:
                return self.reply(400, {})
            return self.reply(201, {'link': self.origin() + '/sample', 'id': '5d8f0097-c731-4eb6-8204-1afd033a46ab'})
        if self.path == '/rest/v3/short-urls':
            value = json.loads(self.body())
            with lock:
                expected = state['token']
            if self.headers.get('X-Api-Key') != expected:
                return self.reply(401, {})
            self.record('shorten', {'target': value['longUrl']})
            rule = self.rule('shorten')
            return self.reply(rule.get('status', 201), {'shortUrl': self.origin() + '/' + rule.get('path', 'tiny'), 'shortCode': rule.get('path', 'tiny')})
        if self.path.startswith('/upload/'):
            return self.upload(self.body())
        self.body()
        self.reply(404, {'error': 'unknown path'})

    do_PUT = do_POST
    do_PATCH = do_POST

    def links(self, file_id):
        entry = state['files'][file_id]
        base = self.origin()
        kind = entry.get('deleteKind', 'delete')
        return {'id': file_id, 'files': [{'url': '%s/f/%s/%s' % (base, file_id, urllib.parse.quote(entry['name'])),
                                          'thumb': '%s/f/%s/thumb' % (base, file_id),
                                          'delete': '%s/%s/%s/%s' % (base, kind, file_id, entry['deleteToken'])}]}

    def upload(self, data):
        parsed = urllib.parse.urlsplit(self.path)
        style = parsed.path.strip('/').split('/')[1] if '/' in parsed.path.strip('/') else 'json'
        query = dict(urllib.parse.parse_qsl(parsed.query, keep_blank_values=True))
        content_type = self.headers.get('Content-Type', '')
        fields, name, content, file_type, kind = {}, '', data, content_type, 'binary'
        if content_type.startswith('multipart/form-data'):
            kind = 'multipart'
            message = BytesParser(policy=HTTP).parsebytes(b'Content-Type: ' + content_type.encode() + b'\r\n\r\n' + data)
            content = None
            for part in message.iter_parts():
                field = part.get_param('name', header='content-disposition')
                if part.get_filename() is not None:
                    name, content, file_type = part.get_filename(), part.get_payload(decode=True), part.get_content_type()
                    fields['__file_field'] = field
                else:
                    fields[field] = part.get_payload(decode=True).decode()
            if content is None:
                content, name = fields.get('content', '').encode(), fields.get('name', '')
        elif content_type.startswith('application/json'):
            kind = 'json'
            try:
                fields = json.loads(data)
            except ValueError:
                return self.reply(400, {'error': 'body is not JSON'})
            content, name = str(fields.get('content', '')).encode(), str(fields.get('name', ''))
        else:
            name = query.get('name', '')
        with lock:
            auth, token = state['auth'], state['token']
        offered = {'header': self.headers.get('Authorization', ''), 'query': query.get('key', ''), 'argument': str(fields.get('key', '')), 'none': ''}[auth]
        event = self.record('upload', {'style': style, 'kind': kind, 'fields': {k: v for k, v in fields.items() if isinstance(v, str)}, 'fileName': name,
                                       'fileBytes': len(content), 'fileType': file_type, 'sha256': hashlib.sha256(content).hexdigest()})
        if auth != 'none' and offered not in (token, 'Bearer ' + token):
            event['refused'] = True
            return self.reply(401, {'error': 'token %s is not valid' % offered})
        if style == 'moved-away':
            target = '%s/upload/json%s' % (self.origin(OTHER_HOST), ('?' + parsed.query) if parsed.query else '')
            return self.reply(307, '', 'text/plain', {'Location': target})
        rule = self.rule('upload')
        if rule.get('barrier'):
            with lock:
                barrier = barriers.setdefault(rule['barrier'], threading.Event())
            barrier.wait(60)
        if rule and not rule.get('store') and (rule.get('drop') or rule.get('status')):
            if rule.get('drop'):
                return self.drop()
            return self.reply(rule['status'], rule.get('body', {'error': 'synthetic failure'}), rule.get('type', 'application/json'))
        file_id = uuid.uuid4().hex[:12]
        with lock:
            blobs[file_id] = content
            state['files'][file_id] = {'name': name or 'file', 'type': file_type, 'bytes': len(content), 'sha256': hashlib.sha256(content).hexdigest(),
                                       'deleteToken': uuid.uuid4().hex, 'deleted': False,
                                       'deleteKind': 'pretend' if style == 'pretend' else 'delete'}
            links = self.links(file_id)
        event['stored'] = file_id
        first = links['files'][0]
        credential = offered[len('Bearer '):] if offered.startswith('Bearer ') else offered
        if rule.get('elsewhere') in first:
            first[rule['elsewhere']] = first[rule['elsewhere']].replace(self.origin(), self.origin(OTHER_HOST), 1)
        if rule.get('echo') in first:
            first[rule['echo']] += '?key=' + (urllib.parse.quote(credential, safe='') if rule.get('encoding') == 'percent' else credential)
        if rule.get('drop'):
            return self.drop()
        if rule.get('status'):
            return self.reply(rule['status'], rule.get('body', {'error': 'synthetic failure'}), rule.get('type', 'application/json'))
        if style in ('json', 'pretend'):
            return self.reply(200, links)
        if style == 'nolink':
            return self.reply(200, {'ok': True})
        if style == 'away':
            return self.reply(302, '', 'text/plain', {'Location': '%s/result/%s' % (self.origin(OTHER_HOST), file_id)})
        return self.reply(404, {'error': 'unknown reply style'})


def main():
    server = ThreadingHTTPServer(('127.0.0.1', int(os.environ.get('PUTGD_HTTP_FIXTURE_PORT', '0'))), Handler)
    server.daemon_threads = True
    handle_error = server.handle_error
    server.handle_error = lambda request, client_address: None if isinstance(sys.exc_info()[1], TruncatedRequest) else handle_error(request, client_address)
    sys.stdout.write('%d\n' % server.server_address[1])
    sys.stdout.flush()
    server.serve_forever()


if __name__ == '__main__':
    main()
