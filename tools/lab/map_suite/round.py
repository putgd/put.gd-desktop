#!/usr/bin/env python3
"""Read the status of a saved map round and check results against a nightly archive.

  round.py [--state DIR] status
"""
import http.client
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import urllib.request
import zlib

REPOSITORY = 'https://github.com/putgd/put.gd-desktop'

READER = """import json, sys
sys.path.insert(0, '.')
from tools.lab.surface_map import automated, evidence_results
def reads(document):
    try:
        evidence_results.parse(json.dumps(document).encode())
        return True
    except automated.ResultError:
        return False
print(json.dumps([reads(document) for document in json.load(sys.stdin)]))"""


def code_of(tag, folder):
    """Unpack GitHub's archive of TAG into FOLDER; returns where. Not with git, which could reach another checkout."""
    archive = Path(folder) / 'archive'
    try:
        with urllib.request.urlopen('%s/archive/refs/tags/%s.tar.gz' % (REPOSITORY, tag), timeout=60) as reply, archive.open('wb') as out:
            shutil.copyfileobj(reply, out)
        with tarfile.open(archive) as tar:
            tar.extractall(folder, filter='data')
        where, = (path for path in Path(folder).iterdir() if path.is_dir())
    except (http.client.HTTPException, tarfile.TarError, EOFError, zlib.error, ValueError) as error:
        raise OSError('the code of %s could not be fetched: %s' % (tag, error)) from None
    return where


def readable(documents, code):
    """For each document, whether the code in the folder CODE accepts it. -I: nothing of another checkout may help it."""
    return json.loads(subprocess.run([sys.executable, '-I', '-B', '-c', READER], input=json.dumps(documents), cwd=code, check=True,
                                     capture_output=True, text=True, timeout=300).stdout)
