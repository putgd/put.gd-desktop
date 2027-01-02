#!/usr/bin/python3
"""Synthetic stdio peer for testing adapter failure disposition; no SDK or account."""
import json
import sys
import time

request = json.loads(sys.stdin.buffer.readline())
settings = request['destination']['settings']
case = settings.get('fixture', 'auth')


def emit(obj):
    print(json.dumps(obj), flush=True)


def uploaded_reply():
    artifact = request.get('artifact') or {}
    return {'ok': True, 'result': {'status': 'uploaded', 'error': {}, 'receipt': {
        'schemaVersion': 1, 'destination': request['destination'],
        'objectReference': {'accountRootUid': settings.get('accountRootUid', ''),
                            'folderUid': settings.get('folderUid', ''),
                            'name': request.get('candidate', 'synthetic.txt'),
                            'nodeUid': 'node-1', 'revisionUid': 'rev-1',
                            'sha256': artifact.get('sha256', 'a' * 64)},
        'concurrencyToken': 'rev-1', 'publicationId': request.get('publicationId', 'synthetic'), 'directUrl': ''}}}


if case == 'cancel-slow':
    emit({'event': 'progress', 'phase': 'uploading'})
    for i in range(1, 50):
        time.sleep(0.1)
        emit({'event': 'progress', 'phase': 'uploading', 'bytesTransferred': i * 100})
    emit(uploaded_reply())
    sys.exit(0)
if case == 'nested-auth':
    emit({'ok': True, 'result': {'status': 'inconclusive', 'error': {
        'code': 'authentication_required', 'message': 'Synthetic account is disconnected.', 'details': {}}}})
else:
    emit({'ok': False, 'error': {'code': 'authentication_required',
        'message': 'Synthetic account is disconnected.', 'details': {}}})
    if case == 'crash':
        sys.exit(1)
