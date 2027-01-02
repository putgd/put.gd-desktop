#!/usr/bin/env python3
"""CycloneDX SBOMs of the release packages and their Grype vulnerability report (#420).

tools:    download the pinned Syft and Grype (packaging/sbom/tools.lock.json).
database: the current Grype database archive, verified, for `grype db import`.
generate: Syft's catalog of one extracted package, completed with the components
          the package's own inventories name. Syft finds little by itself: the
          AppImage has no dpkg database, and nothing records the built AWS SDK,
          FFmpeg or Proton helper versions in a form it reads.
scan:     Grype over each SBOM against the imported database.
report:   classify the findings with packaging/sbom/policy.json, write the job
          summary, and fail only where the policy blocks this channel.
issue:    keep one tracking issue current for flagged stable or nightly scans.
"""
import argparse
import datetime
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tarfile
import tempfile
from urllib.parse import quote
import urllib.request
import uuid

from github_api import GitHub
import http_retry

ROOT = Path(__file__).resolve().parents[2]
TOOLS_LOCK = ROOT / 'packaging/sbom/tools.lock.json'
POLICY = ROOT / 'packaging/sbom/policy.json'
LABELS = ('appimage', 'ubuntu24.04', 'ubuntu26.04', 'debian13', 'fedora44', 'fedora45', 'archlinux')
DISTROS = {'appimage': 'ubuntu:24.04', 'ubuntu24.04': 'ubuntu:24.04', 'ubuntu26.04': 'ubuntu:26.04',
           'debian13': 'debian:13', 'fedora44': 'fedora:44', 'fedora45': 'fedora:45',
           'archlinux': 'archlinux:base'}
SEVERITIES = ('Critical', 'High', 'Medium', 'Low', 'Negligible', 'Unknown')
# Origins: code put.gd builds or ships itself, and the Ubuntu packages the AppImage
# freezes, are put.gd's to fix; components Syft found on its own are reported with them.
BUNDLED = ('bundled', 'bundled-distro', 'detected')
# NVD product names for components that have CVEs under them; checked with `grype db search`.
CPES = {
    'tesseract': ('tesseract-ocr:tesseract_ocr', 'tesseract_project:tesseract'),
    'leptonica': ('leptonica:leptonica',),
    'onnxruntime': ('microsoft:onnx_runtime',),
    'protobuf': ('google:protobuf', 'google:protobuf-cpp'),
    'flatbuffers': ('google:flatbuffers',),
    'onnx': ('onnx:onnx', 'linuxfoundation:onnx'),
    'abseil-cpp': ('abseil:common_libraries',),
    # No verified NVD product for ZXing-cpp or tessdata_fast; retain their
    # package identity and exact upstream commit rather than inventing a CPE.
    'qt': ('qt:qt',), 'ffmpeg': ('ffmpeg:ffmpeg',),
    'icu': ('icu-project:international_components_for_unicode', 'unicode:international_components_for_unicode'),
    'harfbuzz': ('harfbuzz_project:harfbuzz',), 'libpng': ('libpng:libpng',), 'pcre2': ('pcre:pcre2',),
    'sqlite': ('sqlite:sqlite',), 'libjpeg-turbo': ('libjpeg-turbo:libjpeg-turbo',), 'md4c': ('md4c_project:md4c',),
    'libtiff': ('libtiff:libtiff',), 'libwebp': ('webmproject:libwebp',), 'freetype': ('freetype:freetype',),
    # Proton's fork of OpenPGP.js keeps upstream's versions.
    'openpgp': ('openpgpjs:openpgpjs',),
}
# Qt's third-party attributions by name: (component key, CPE key).
QT_EMBEDDED = (('harfbuzz', 'harfbuzz'), ('libjpeg-turbo', 'libjpeg-turbo'), ('libpng', 'libpng'), ('md4c', 'md4c'),
               ('pcre2', 'pcre2'), ('sqlite', 'sqlite'), ('libtiff', 'libtiff'), ('libwebp', 'libwebp'),
               ('tinycbor', None), ('double-conversion', None))
# AWS CRT submodules the SDK build links (aws-lc is not built: provision-sdk.sh uses
# the system OpenSSL; the CBMC model is test-only).
AWS_REPOSITORIES = {'s2n': 'https://github.com/aws/s2n-tls'}
AWS_UNSHIPPED = ('aws-lc', 'aws-verification-model-for-libcrypto')
PROTON_BUNDLED = ('bundled-js', 'embedded-runtime')
# Dispositions for these libraries describe a particular build, not a version
# range. Hash the package's actual files (including FFmpeg's compiled configure
# string), and revoke the disposition if a formerly omitted tool is deployed.
UNSHIPPED_TOOLS = {'ffmpeg': {'ffmpeg', 'ffprobe', 'ffplay', 'zmqsend'}, 'icu': {'genrb'}}
# Qt's embedded HarfBuzz (#1055): the disposition covers HarfBuzz's experimental
# WebAssembly shaper, which Qt's bundled build does not compile. Its scope hashes
# the Qt libraries that embed HarfBuzz and is revoked by a shipped WAMR runtime or
# by the shaper's WAMR import names (hb-wasm-api-list.hh) in those libraries.
WASM_SHAPER_MARKERS = (b'font_glyph_to_string', b'buffer_contents_realloc', b'glyph_outline_free',
                       b'feature_copy_contents', b'features_free', b'shape_plan_create', b'wasm_runtime_')
WASM_RUNTIME_LIBRARY = re.compile(r'lib(?:iwasm|vmlib)\b.*')
# Qt's embedded SQLite (#1210): the disposition covers the session extension, which
# Qt's build does not compile, and FTS5, which it compiles but put.gd never reaches.
# Its scope hashes the Qt SQL driver and is revoked by the session extension's entry
# in SQLite's compile options. test_sbom.py guards put.gd's own use of SQLite.
SQLITE_SESSION_MARKERS = (b'ENABLE_SESSION', b'ENABLE_PREUPDATE_HOOK')
# Embedded component: (name in errors, byte markers and library name that revoke its scope).
EMBEDDED_SCOPES = {'harfbuzz': ('HarfBuzz', WASM_SHAPER_MARKERS, WASM_RUNTIME_LIBRARY),
                   'sqlite': ('SQLite', SQLITE_SESSION_MARKERS, None)}


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as stream:
        for block in iter(lambda: stream.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def download(url, path):
    request = urllib.request.Request(url, headers={'User-Agent': 'putgd-sbom'})
    http_retry.download(request, path, timeout=300)


def fetch_tools(output, lock=TOOLS_LOCK):
    output.mkdir(parents=True, exist_ok=True)
    found = {}
    for tool in json.loads(lock.read_text())['tools']:
        archive = output / Path(tool['url']).name
        download(tool['url'], archive)
        if sha256(archive) != tool['sha256']:
            raise ValueError(tool['name'] + ' archive differs from the locked SHA-256')
        with tarfile.open(archive) as bundle:
            member = bundle.getmember(tool['name'])
            if not member.isfile():
                raise ValueError(tool['name'] + ' is not a regular file in its archive')
            bundle.extract(member, output, filter='data')
        archive.unlink()
        found[tool['name']] = {'release': tool['release'], 'sha256': tool['sha256'], 'path': str(output / tool['name'])}
    return found


def database_listing(lock=TOOLS_LOCK):
    """The current database archive: its file name, URL and SHA-256."""
    listing_url = json.loads(lock.read_text())['grypeDatabase']['listing']
    with tempfile.TemporaryDirectory() as work:
        listing = Path(work) / 'latest.json'
        download(listing_url, listing)
        value = json.loads(listing.read_text())
    name, checksum = value['path'], value['checksum']
    if Path(name).name != name or not re.fullmatch(r'sha256:[0-9a-f]{64}', checksum):
        raise ValueError('Unexpected Grype database listing')
    return {'name': name, 'url': listing_url.rsplit('/', 1)[0] + '/' + name, 'sha256': checksum.split(':', 1)[1],
            'built': value.get('built', ''), 'schemaVersion': value.get('schemaVersion', '')}


def extract(package, label, work):
    """Unpack one package into a new directory; returns its root."""
    root = work / 'root'
    root.mkdir(parents=True)
    if label == 'appimage':
        package = package.resolve()
        package.chmod(0o755)
        subprocess.run([str(package), '--appimage-extract'], check=True, cwd=work, stdout=subprocess.DEVNULL)
        root.rmdir()
        (work / 'squashfs-root').rename(root)
    elif label == 'archlinux':
        subprocess.run(['tar', '--zstd', '-xf', str(package.resolve()), '-C', str(root)], check=True)
    elif package.suffix == '.deb':
        subprocess.run(['dpkg-deb', '-x', str(package), str(root)], check=True)
    else:
        rpm = subprocess.Popen(['rpm2cpio', str(package)], stdout=subprocess.PIPE)
        subprocess.run(['cpio', '-idm', '--quiet', '--no-absolute-filenames'], stdin=rpm.stdout, check=True, cwd=root)
        if rpm.wait() != 0:
            raise ValueError('rpm2cpio failed for ' + package.name)
    return root


def component(name, version, purl, origin, *, cpes=(), license=None, repository=None, commit=None, properties=()):
    item = {'type': 'library', 'bom-ref': purl, 'name': name}
    if version:
        item['version'] = version
    item['purl'] = purl
    if cpes:
        item['cpe'] = cpes[0]
    if license:
        item['licenses'] = [{'expression': license}]
    if repository:
        item['externalReferences'] = [{'type': 'vcs', 'url': repository + ('#' + commit if commit else '')}]
    values = [('putgd:origin', origin), *(('syft:cpe23', cpe) for cpe in cpes[1:]), *properties]
    if commit:
        values.append(('putgd:commit', commit))
    item['properties'] = [{'name': key, 'value': value} for key, value in values]
    return item


def cpes_for(key, version):
    if not re.fullmatch(r'[0-9]+(?:\.[0-9]+)*', version or ''):
        return ()
    return tuple(f'cpe:2.3:a:{product}:{version}:*:*:*:*:*:*:*' for product in CPES.get(key, ()))


def generic_purl(name, version):
    return f'pkg:generic/{quote(name, safe="")}' + (f'@{quote(version, safe="")}' if version else '')


def deb_purl(name, version, distro, source, source_version):
    purl = f'pkg:deb/{distro[0]}/{quote(name, safe="")}@{quote(version, safe="")}?arch=amd64&distro={distro[0]}-{distro[1]}'
    if source and (source, source_version) != (name, version):
        purl += '&upstream=' + quote(source, safe='') + ('%40' + quote(source_version, safe='') if source_version != version else '')
    return purl


def npm_purl(name, version):
    return 'pkg:npm/' + quote(name, safe='/').replace('@', '%40', 1) + '@' + quote(version, safe='')


def qt_embedded(module, entry, properties=()):
    """Qt's own third-party code with a usable version (qt_attribution.json via bundled-components.json)."""
    lowered = re.sub(r'[^a-z0-9]+', '-', entry['name'].lower())
    version = entry.get('version') or ''
    version = version[1:] if re.fullmatch(r'v[0-9.]+', version) else version
    for key, cpe in QT_EMBEDDED:
        if key in lowered or key.replace('-', '') in lowered.replace('-', ''):
            if not re.fullmatch(r'[0-9]+(?:\.[0-9]+)*', version):
                return None
            # PCRE2's JIT is a second attribution of the same library.
            if key == 'pcre2' and 'just-in-time' in lowered:
                return None
            return component(key, version, generic_purl(key, version), 'bundled', cpes=cpes_for(cpe, version) if cpe else (),
                             license=entry.get('license'), properties=[('putgd:embeddedIn', module), *properties])
    return None


def aws_components(lock):
    sdk = lock['awsSdk']
    found = [component('aws-sdk-cpp', sdk['release'], generic_purl('aws-sdk-cpp', sdk['release']), 'bundled',
                       license='Apache-2.0', repository=sdk['repository'].removesuffix('.git'), commit=sdk['commit'])]
    for item in sdk['submodules']:
        name = item['path'].rsplit('/', 1)[1]
        if name in AWS_UNSHIPPED:
            continue
        repository = AWS_REPOSITORIES.get(name, 'https://github.com/awslabs/' + name)
        owner_repo = repository.removeprefix('https://github.com/')
        found.append(component(name, item['commit'], f'pkg:github/{owner_repo}@{item["commit"]}', 'bundled',
                               license='Apache-2.0', repository=repository, commit=item['commit'],
                               properties=[('putgd:embeddedIn', 'aws-sdk-cpp')]))
    return found


def qr_components(lock):
    pin = lock.get('qrCodeGenerator')
    if pin is None:
        return []
    return [component('qrcodegen', pin['release'],
                      'pkg:github/nayuki/QR-Code-generator@' + pin['release'], 'bundled',
                      license='MIT', repository=pin['repository'].removesuffix('.git'),
                      commit=pin['commit'])]


def proton_components(notices):
    """The packages the shipped helper's notices classify as bundled or embedded."""
    found = []
    blocks = re.findall(r'^Package: (\S+) (\S+)\nClassification: (\S+)\nDeclared license: (.*)$', notices.read_text(errors='replace'), re.M)
    if not blocks:
        raise ValueError('Proton notices list no packages: ' + str(notices))
    for name, version, classification, license in blocks:
        if classification not in PROTON_BUNDLED:
            continue
        properties = [('putgd:embeddedIn', 'proton-helper'), ('putgd:protonClassification', classification)]
        if classification == 'embedded-runtime':
            # @oven/bun-<platform> is the Bun runtime itself: advisories name the `bun` package.
            properties.append(('putgd:npmPackage', name))
            name = 'bun'
        key = name.rsplit('/', 1)[-1]
        license = None if license == 'not declared' else license
        found.append(component(name, version, npm_purl(name, version), 'bundled', cpes=cpes_for(key, version),
                               license=license, properties=properties))
    return found


def files_digest(root, names):
    files = {}
    for name in sorted(names):
        path = root / name
        if not path.resolve().is_relative_to(root.resolve()) or not path.is_file():
            raise ValueError('Invalid disposition component file: ' + name)
        files[name] = sha256(path)
    return hashlib.sha256(json.dumps(files, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def appimage_scope_properties(root, item):
    identifier = item['id']
    if identifier not in UNSHIPPED_TOOLS or not item.get('files'):
        return []
    digest = files_digest(root, item['files'])
    names = {path.name for path in root.rglob('*') if path.is_file()}
    absent = not names.intersection(UNSHIPPED_TOOLS[identifier])
    if identifier == 'icu':
        # Only data, common and internationalisation libraries were audited.
        # In particular libicutu (tool utilities) must not acquire this waiver.
        absent = absent and all(re.fullmatch(r'libicu(?:data|i18n|uc)\.so(?:\.[0-9]+)*', name)
                                for name in names if name.startswith('libicu'))
    properties = [('putgd:filesSha256', digest), ('putgd:toolsAbsent', str(absent).lower())]
    if identifier == 'icu' and item.get('source', {}).get('patchSha256'):
        properties.append(('putgd:patchSha256', item['source']['patchSha256']))
    return properties


def embedded_scope_properties(root, module, entry):
    """Scope evidence for Qt's embedded HarfBuzz and SQLite: the Qt source commit, the
    bytes of the module's libraries that embed it, and the absence of the code its
    disposition rules out."""
    scope = next((scope for key, scope in EMBEDDED_SCOPES.items() if key in entry['name'].lower()), None)
    if not scope or not entry.get('usedBy'):
        return []
    label, markers, library = scope
    used = set(entry['usedBy'])
    files = sorted(name for name in module.get('files', []) if Path(name).name in used)
    if {Path(name).name for name in files} != used:
        raise ValueError(f'Embedded {label} library missing from its Qt module: ' + ', '.join(sorted(used)))
    digest = files_digest(root, files)
    runtime = library and any(library.match(path.name) for path in root.rglob('*') if path.is_file())
    compiled = any(marker in (root / name).read_bytes() for name in files for marker in markers)
    return [('putgd:commit', module['source']['commit']), ('putgd:filesSha256', digest),
            ('putgd:toolsAbsent', str(not runtime and not compiled).lower())]


def zxing_embedded(item):
    source = item['source']
    found = []
    for embedded in item.get('embedded', []):
        found.append(component(embedded['name'], embedded['version'],
                               generic_purl(embedded['name'], embedded['version']), 'bundled',
                               license=embedded['license'], repository=source['repository'].removesuffix('.git'),
                               commit=source['commit'], properties=[('putgd:embeddedIn', 'zxing-cpp')]))
    return found


def appimage_components(root):
    inventory = json.loads((root / 'usr/share/doc/putgd/bundled-components.json').read_text())
    found = []
    for item in inventory['components']:
        identifier, version, source = item['id'], item.get('version', ''), item.get('source', {})
        if identifier == 'putgd':
            continue
        if identifier.startswith('ubuntu:'):
            distribution = source['distribution'].lower().split()
            properties = [('putgd:sourcePackage', source.get('sourcePackage', ''))]
            if fix := source.get('backport'):
                properties.extend([('putgd:backport', fix['advisory']), ('putgd:backportFile', fix['file']),
                                   ('putgd:backportSha256', fix['sha256']), ('putgd:patchSha256', fix['patchSha256'])])
            found.append(component(item['name'], version, deb_purl(item['name'], version, distribution,
                                                                  source.get('sourcePackage'), source.get('sourceVersion')),
                                   'bundled-distro', license=item.get('license'),
                                   properties=properties))
            continue
        if identifier in ('aws-sdk-cpp', 'proton-helper', 'qrcodegen', 'onnxruntime'):
            continue  # Itemized below from their own locks.
        key = 'qt' if identifier.startswith('qt') and identifier != 'qtkeychain' else identifier
        name = 'zxing-cpp' if identifier == 'zxing' else identifier
        found.append(component(name, version, generic_purl(name, version), 'bundled', cpes=cpes_for(key, version),
                               license=item.get('license'), repository=(source.get('repository') or '').removesuffix('.git') or None,
                               commit=source.get('commit'), properties=appimage_scope_properties(root, item)))
        if identifier == 'zxing':
            found += zxing_embedded(item)
        if key == 'qt':
            found += [entry for entry in (qt_embedded(identifier, embedded, embedded_scope_properties(root, item, embedded))
                                          for embedded in item.get('embedded', [])) if entry]
    lock = json.loads((root / 'usr/share/putgd/dependency-lock.json').read_text())
    found += aws_components(lock)
    found += qr_components(lock)
    found += paddle_components(root)
    if any(item['id'] == 'onnxruntime' for item in inventory['components']):
        found += ort_components(root, lock, require_manifest=False)
    found += proton_components(root / 'usr/libexec/putgd/proton/THIRD-PARTY-NOTICES.txt')
    return found


def paddle_components(root):
    notices = root / 'usr/share/doc/putgd/runtime-notices.txt'
    if not (root / 'usr/share/doc/putgd/paddleocr-LICENSE').is_file():
        return []
    models = re.findall(r'PaddlePaddle/(PP-OCRv6_tiny_(?:det|rec)_onnx) @ ([a-f0-9]{40})', notices.read_text())
    if len(models) != 2:
        raise ValueError('Missing PaddleOCR source revisions')
    return [component(name, revision, generic_purl(name, revision), 'bundled', license='Apache-2.0',
                      repository='https://huggingface.co/PaddlePaddle/' + name, commit=revision,
                      properties=[('putgd:embeddedIn', 'putgd-ocr')]) for name, revision in models]


def ort_components(root, lock, *, require_manifest=True):
    if require_manifest and not (root / 'usr/share/putgd/ort-runtime-manifest.json').is_file():
        return []
    pin = lock.get('onnxRuntime')
    if pin is None:
        return []
    found = [component('onnxruntime', pin['release'], generic_purl('onnxruntime', pin['release']), 'bundled',
                       cpes=cpes_for('onnxruntime', pin['release']), license='MIT',
                       repository=pin['repository'].removesuffix('.git'), commit=pin['commit'])]
    for embedded in pin.get('embedded', []):
        name = embedded['name']
        version = embedded['version']
        found.append(component(name, version, generic_purl(name, version), 'bundled',
                               cpes=cpes_for(name, version), license=embedded.get('license'),
                               repository=(embedded.get('repository') or '').removesuffix('.git') or None,
                               commit=embedded.get('commit'),
                               properties=[('putgd:embeddedIn', 'onnxruntime')]))
    return found


def native_components(root):
    lock = json.loads((root / 'usr/share/putgd/dependency-lock.json').read_text())
    found = aws_components(lock)
    found += qr_components(lock)
    found += paddle_components(root)
    found += ort_components(root, lock)
    reader = root / 'usr/share/putgd/zxing.json'
    if reader.is_file():
        item = json.loads(reader.read_text())
        source = item['source']
        found.append(component('zxing-cpp', item['version'], generic_purl('zxing-cpp', item['version']), 'bundled',
                               license=item['license'], repository=source['repository'].removesuffix('.git'),
                               commit=source['commit'], properties=[('putgd:embeddedIn', 'putgd-ocr')]))
        found += zxing_embedded(item)
    found += proton_components(root / 'usr/libexec/putgd/proton/THIRD-PARTY-NOTICES.txt')
    return found


def dedupe(components):
    seen, unique = set(), []
    for item in components:
        if item['bom-ref'] not in seen:
            seen.add(item['bom-ref'])
            unique.append(item)
    return unique


def merge_syft(syft, declared):
    """Syft's components, without those the inventories already declare (its binary
    classifiers read FFmpeg's library versions as FFmpeg's, for example)."""
    names = {item['name'].lower() for item in declared}
    names |= {prop['value'].lower() for item in declared for prop in item['properties'] if prop['name'] == 'putgd:sourcePackage' and prop['value']}
    names |= {'qtbase', 'qt', 'ffmpeg', 'putgd'}
    kept = []
    for item in syft.get('components', []):
        if item.get('type') == 'file' or item.get('name', '').lower() in names:
            continue
        item = dict(item)
        item.setdefault('properties', []).append({'name': 'putgd:origin', 'value': 'detected'})
        kept.append(item)
    return kept


def generate(package, label, syft, output, timestamp, version):
    if label not in LABELS:
        raise ValueError('Unknown package label: ' + label)
    with tempfile.TemporaryDirectory(prefix='putgd-sbom-') as work:
        work = Path(work)
        root = extract(package, label, work)
        catalog = work / 'syft.cdx.json'
        subprocess.run([str(syft), 'scan', 'dir:' + str(root), '--source-name', 'putgd-' + label, '--source-version', version,
                        '-o', 'cyclonedx-json=' + str(catalog), '-q'], check=True,
                       env={**os.environ, 'SYFT_CHECK_FOR_APP_UPDATE': 'false'})
        syft_bom = json.loads(catalog.read_text())
        declared = appimage_components(root) if label == 'appimage' else native_components(root)
    digest = sha256(package)
    components = dedupe(declared) + merge_syft(syft_bom, declared)
    tools = syft_bom.get('metadata', {}).get('tools', {})
    tools.setdefault('components', []).append({'type': 'application', 'name': 'putgd sbom.py', 'version': '1'})
    bom = {'bomFormat': 'CycloneDX', 'specVersion': syft_bom.get('specVersion', '1.6'),
           'serialNumber': 'urn:uuid:' + str(uuid.uuid5(uuid.NAMESPACE_URL, 'https://put.gd/sbom/' + digest)), 'version': 1,
           'metadata': {'timestamp': datetime.datetime.fromtimestamp(timestamp, datetime.timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ'),
                        'tools': tools,
                        'component': {'type': 'application', 'bom-ref': 'putgd-package', 'name': package.name, 'version': version,
                                      'hashes': [{'alg': 'SHA-256', 'content': digest}],
                                      'properties': [{'name': 'putgd:label', 'value': label},
                                                     {'name': 'putgd:distro', 'value': DISTROS[label]}]}},
           'components': components}
    output.write_text(json.dumps(bom, indent=1, sort_keys=False) + '\n')
    origins = {}
    for item in components:
        origin = next(prop['value'] for prop in item['properties'] if prop['name'] == 'putgd:origin')
        origins[origin] = origins.get(origin, 0) + 1
    return {'label': label, 'file': output.name, 'sha256': sha256(output), 'bytes': output.stat().st_size,
            'package': package.name, 'packageSha256': digest, 'components': len(components), 'origins': origins}


def scan(grype, sboms, output):
    results = {}
    for path in sboms:
        bom = json.loads(path.read_text())
        properties = {prop['name']: prop['value'] for prop in bom['metadata']['component']['properties']}
        target = output / (path.name.removesuffix('.cdx.json') + '.grype.json')
        subprocess.run([str(grype), 'sbom:' + str(path), '--distro', properties['putgd:distro'], '-o', 'json', '--file', str(target), '-q'],
                       check=True, env={**os.environ, 'GRYPE_CHECK_FOR_APP_UPDATE': 'false', 'GRYPE_DB_AUTO_UPDATE': 'false'})
        results[properties['putgd:label']] = target
    return results


def load_policy(path=POLICY):
    policy = json.loads(path.read_text())
    if policy.get('schemaVersion') not in (1, 2) or not set(policy['severities']) <= set(SEVERITIES):
        raise ValueError('Unsupported vulnerability policy')
    if policy['schemaVersion'] == 1 and (policy.get('scopes') or any('scope' in entry for entry in policy['ignore'])):
        raise ValueError('Scoped acceptances require policy schemaVersion 2')
    for entry in policy['ignore']:
        if policy['schemaVersion'] == 2 and 'scope' not in entry:
            raise ValueError('Policy schemaVersion 2 requires scoped acceptances')
        missing = {'id', 'component', 'reason', 'expires'} - set(entry)
        if missing or not entry['reason'].strip():
            raise ValueError('Ignore entries need id, component, a reason and an expiry: ' + json.dumps(entry))
        datetime.date.fromisoformat(entry['expires'])
        if 'scope' in entry and (not isinstance(entry['scope'], str) or entry['scope'] not in policy.get('scopes', {})):
            raise ValueError('Unknown acceptance scope: ' + str(entry['scope']))
    for name, scope in policy.get('scopes', {}).items():
        if (set(scope) != {'package', 'component', 'version', 'properties'}
                or scope['package'] not in LABELS or not scope['version'] or scope['component'] == '*'):
            raise ValueError('Invalid acceptance scope: ' + name)
        props = scope['properties']
        if (not isinstance(props, dict) or set(props) != {'putgd:commit', 'putgd:filesSha256', 'putgd:toolsAbsent'}
                or not all(isinstance(value, str) for value in props.values())
                or not re.fullmatch(r'[0-9a-f]{40}', props['putgd:commit'])
                or not re.fullmatch(r'[0-9a-f]{64}', props['putgd:filesSha256'])
                or props['putgd:toolsAbsent'] != 'true'):
            raise ValueError('Acceptance scope needs a source commit, actual file hashes and absent tools: ' + name)
    for entry in policy['ignore']:
        if 'scope' in entry and entry['component'] != policy['scopes'][entry['scope']]['component']:
            raise ValueError('Acceptance component differs from its scope: ' + entry['id'])
    # Official upstream advisories (audit_assets.py) that Grype does not see: one advisory, Bun version and helper each.
    for entry in policy.get('upstreamAdvisories', []):
        if (set(entry) != {'id', 'component', 'version', 'helperSha256', 'reason', 'expires', 'issue', 'evidence'}
                or not all(isinstance(entry[key], str) and entry[key].strip()
                           for key in ('id', 'component', 'version', 'reason', 'expires'))
                or not isinstance(entry['helperSha256'], str) or not re.fullmatch(r'[0-9a-f]{64}', entry['helperSha256'])
                or not isinstance(entry['issue'], int) or isinstance(entry['issue'], bool) or entry['issue'] < 1
                or not isinstance(entry['evidence'], str)
                or not re.fullmatch(r'packaging/sbom/dispositions/[0-9]+\.json', entry['evidence'])):
            raise ValueError('Upstream advisory acceptances need id, component, version, helperSha256, a reason, '
                             'an expiry, an issue and evidence: ' + json.dumps(entry))
        datetime.date.fromisoformat(entry['expires'])
    return policy


def channel(release_tag):
    if not release_tag:
        return 'development'
    return 'nightly' if release_tag.endswith('-nightly') else 'stable'


def findings(bom_path, grype_path):
    bom = json.loads(bom_path.read_text())
    label = next(prop['value'] for prop in bom['metadata']['component']['properties'] if prop['name'] == 'putgd:label')
    origin = {}
    components = {}
    for item in bom['components']:
        value = next((prop['value'] for prop in item.get('properties', []) if prop['name'] == 'putgd:origin'), 'detected')
        origin[item.get('purl')] = value
        origin[(item['name'], item.get('version'))] = value
        if item.get('purl'):
            components[item['purl']] = item
        components[(item['name'], item.get('version'))] = item
    found = []
    for match in json.loads(grype_path.read_text()).get('matches', []):
        artifact, vulnerability = match['artifact'], match['vulnerability']
        fix = vulnerability.get('fix') or {}
        actual = components.get(artifact.get('purl')) or components.get((artifact['name'], artifact.get('version'))) or {}
        found.append({'id': vulnerability['id'], 'severity': vulnerability.get('severity') or 'Unknown',
                      'aliases': sorted({item['id'] for item in match.get('relatedVulnerabilities', []) if item['id'] != vulnerability['id']}),
                      'component': artifact['name'], 'version': artifact.get('version', ''),
                      'origin': origin.get(artifact.get('purl')) or origin.get((artifact['name'], artifact.get('version'))) or 'detected',
                      'fixState': fix.get('state', 'unknown'), 'fixedIn': fix.get('versions', []), 'package': label,
                      'properties': {prop['name']: prop['value'] for prop in actual.get('properties', [])}})
    return found


def scope_matches(item, rule, policy):
    if 'scope' not in rule:
        return True
    scope = policy['scopes'][rule['scope']]
    return (all(item.get(key) == scope[key] for key in ('package', 'component', 'version'))
            and all(item.get('properties', {}).get(key) == value for key, value in scope['properties'].items()))


def classify(items, policy, mode, today):
    """Mark each finding blocking, ignored (until a date) or reported."""
    blocks = policy['block'].get(mode, False)
    for item in items:
        names = {item['id'], *item['aliases']}
        rules = [entry for entry in policy['ignore'] if entry['id'] in names and entry['component'] in (item['component'], '*')]
        rule = next((entry for entry in rules if scope_matches(item, entry, policy)), None)
        item.pop('acceptance', None)
        candidate = (item['origin'] in BUNDLED and item['severity'] in policy['severities']
                     and (item['fixState'] == 'fixed' or not policy.get('requireFix', True)))
        if rule and datetime.date.fromisoformat(rule['expires']) >= today:
            item['status'] = 'accepted until ' + rule['expires']
            item['acceptance'] = {key: rule[key] for key in ('reason', 'expires', 'scope') if key in rule}
        elif candidate:
            detail = (' (acceptance expired ' + rule['expires'] + ')' if rule else
                      ' (acceptance scope mismatch)' if rules else '')
            item['status'] = ('blocking' if blocks else 'flagged') + detail
        else:
            item['status'] = 'reported'
    return blocks


def summary_markdown(receipts, items, database, mode, blocks, limit=150):
    lines = [f'### Vulnerability scan ({mode})', '',
             f'Grype database `{database.get("schemaVersion", "?")}` built {database.get("built", "?")}. '
             f'Policy: `packaging/sbom/policy.json`; findings in bundled code at {", ".join(SEVERITIES[:2])} with a fix are '
             + ('**blocking** on this channel.' if blocks else 'flagged, not blocking, on this channel.'), '',
             '| Package | Components | ' + ' | '.join(SEVERITIES) + ' | Flagged |', '| --- | ---: |' + ' ---: |' * (len(SEVERITIES) + 1)]
    for label, receipt in receipts.items():
        mine = [item for item in items if item['package'] == label]
        counts = [str(sum(1 for item in mine if item['severity'] == severity)) for severity in SEVERITIES]
        flagged = sum(1 for item in mine if item['status'].startswith(('blocking', 'flagged')))
        lines.append(f'| {label} | {receipt["components"]} | ' + ' | '.join(counts) + f' | {flagged} |')
    serious = {}
    for item in items:
        if item['severity'] in ('Critical', 'High'):
            key = (item['id'], item['component'], item['version'])
            serious.setdefault(key, {**item, 'packages': []})['packages'].append(item['package'])
    order = {severity: index for index, severity in enumerate(SEVERITIES)}
    rows = sorted(serious.values(), key=lambda item: (not item['status'].startswith(('blocking', 'flagged')), order[item['severity']], item['component'], item['id']))
    lines += ['', f'#### Critical and high ({len(rows)})', '']
    if rows:
        lines += ['| ID | Severity | Component | Version | Fixed in | Origin | Packages | Status |', '| --- | --- | --- | --- | --- | --- | --- | --- |']
        for item in rows[:limit]:
            lines.append(f'| {item["id"]} | {item["severity"]} | {item["component"]} | {item["version"]} | '
                         f'{", ".join(item["fixedIn"]) or item["fixState"]} | {item["origin"]} | {", ".join(sorted(set(item["packages"])))} | {item["status"]} |')
        if len(rows) > limit:
            lines.append(f'| … {len(rows) - limit} more in the report artifact | | | | | | | |')
    else:
        lines.append('None.')
    return '\n'.join(lines) + '\n'


def published_receipts(directory):
    """A published release's SBOMs (downloaded beside its SHA256SUMS), by package label."""
    receipts = {}
    for path in sorted(directory.glob('*.cdx.json')):
        bom = json.loads(path.read_text())
        label = next(prop['value'] for prop in bom['metadata']['component']['properties'] if prop['name'] == 'putgd:label')
        receipts[label] = {'label': label, 'file': path.name, 'components': len(bom['components'])}
    if not receipts:
        raise ValueError('No SBOMs in ' + str(directory))
    return receipts


def report(sbom_dir, grype_dir, receipts, policy, mode, database, today):
    items = []
    for label in receipts:
        items += findings(sbom_dir / receipts[label]['file'], grype_dir / (receipts[label]['file'].removesuffix('.cdx.json') + '.grype.json'))
    blocks = classify(items, policy, mode, today)
    flagged = [item for item in items if item['status'].startswith(('blocking', 'flagged'))]
    return items, flagged, blocks


ISSUE_TITLE_SUFFIX = ': bundled components with fixed critical or high CVEs'
PACKAGING_LABEL = 'area: packaging'


def is_flagged(item):
    return item.get('status', '').startswith(('blocking', 'flagged'))


def flagged_rows_in_issue(body):
    """Flagged (id, component, package) tuples from a vulnerability-summary table in an issue body."""
    found = set()
    for line in (body or '').splitlines():
        stripped = line.strip()
        if not (stripped.startswith('|') and stripped.endswith('|')):
            continue
        cells = [cell.strip() for cell in stripped[1:-1].split('|')]
        if len(cells) != 8 or not cells[7].startswith(('blocking', 'flagged')):
            continue
        vuln_id, _, component, _, _, _, packages, _ = cells
        for package in (p.strip() for p in packages.split(',') if p.strip()):
            found.add((vuln_id, component, package))
    return found


def list_open_packaging_issues(api):
    pages = api.json('issues?state=open&labels=' + quote(PACKAGING_LABEL, safe='') + '&per_page=100', paginate=True)
    return [issue for page in pages for issue in page if 'pull_request' not in issue]


def plan_issue(channel_name, tag, report_data, summary_md, run_url, open_issues):
    """Decide whether to create, update, close or skip a vulnerability tracking issue."""
    if channel_name not in ('stable', 'nightly'):
        raise ValueError('Unsupported issue channel: ' + channel_name)
    if report_data.get('releaseTag') and report_data['releaseTag'] != tag:
        raise ValueError(f'Report releaseTag {report_data["releaseTag"]!r} differs from tag {tag!r}')
    flagged = [item for item in report_data.get('findings', []) if is_flagged(item)]
    ordered = sorted(open_issues, key=lambda issue: issue['number'])
    title = (f'Stable {tag}' if channel_name == 'stable' else 'Nightly') + ISSUE_TITLE_SUFFIX
    labels = [PACKAGING_LABEL, 'needs-patrick'] if channel_name == 'stable' else [PACKAGING_LABEL]
    existing = next((issue for issue in ordered if issue.get('title') == title), None)
    covered_issues = []
    uncovered = flagged
    if channel_name == 'nightly':
        stable_flagged = {}
        for issue in ordered:
            issue_title = issue.get('title', '')
            if issue_title.startswith('Stable ') and issue_title.endswith(ISSUE_TITLE_SUFFIX):
                for key in flagged_rows_in_issue(issue.get('body', '')):
                    stable_flagged.setdefault(key, issue['number'])
        uncovered, seen_stable = [], set()
        for item in flagged:
            match = next((stable_flagged[(vid, item['component'], item['package'])]
                          for vid in (item['id'], *item.get('aliases', ()))
                          if (vid, item['component'], item['package']) in stable_flagged), None)
            if match is not None:
                seen_stable.add(match)
            else:
                uncovered.append(item)
        covered_issues = sorted(seen_stable)
    if channel_name == 'stable':
        header = (f"The daily re-scan of `{tag}`'s published SBOMs ([run]({run_url})) flags {len(flagged)} finding(s).\n"
                  'Policy: `packaging/sbom/policy.json`; re-release policy: #420; '
                  'docs/release/release.md, "SBOMs and vulnerability scans".\n\n')
    else:
        also = (' Also tracked in open stable issue(s): ' + ', '.join(f'#{n}' for n in covered_issues) + '.'
                if covered_issues else '')
        header = (f'The vulnerability scan of published nightly `{tag}` ([run]({run_url})) '
                  f'flags {len(flagged)} finding(s).{also}\n'
                  'Policy: `packaging/sbom/policy.json`; docs/release/release.md, "SBOMs and vulnerability scans".\n\n')
    body = header + summary_md
    comment = None
    if channel_name == 'stable':
        if existing:
            action, reason = 'update', f'Update #{existing["number"]} for {tag} ({len(flagged)} flagged).'
        elif flagged:
            action, reason = 'create', f'Open tracking issue for {tag} ({len(flagged)} flagged).'
        else:
            action, reason = 'noop', f'No flagged findings for {tag}; nothing to open.'
    elif uncovered:
        if existing:
            action, reason = 'update', f'Update #{existing["number"]} for {tag} ({len(flagged)} flagged, {len(uncovered)} new to nightly).'
        else:
            action, reason = 'create', f'Open nightly tracking issue for {tag} ({len(flagged)} flagged, {len(uncovered)} not in open stable issues).'
    elif existing:
        action = 'close'
        if flagged:
            refs = ', '.join(f'#{n}' for n in covered_issues)
            comment = f'All {len(flagged)} flagged finding(s) in `{tag}` ([run]({run_url})) are tracked in {refs}. Closing.'
            reason = f'Close #{existing["number"]} for {tag}: all {len(flagged)} flagged finding(s) are tracked in {refs}.'
        else:
            comment = f'No bundled critical or high findings with a fix remain flagged in `{tag}` ([run]({run_url})). Closing.'
            reason = f'Close #{existing["number"]} for {tag}: nothing flagged.'
    elif flagged:
        refs = ', '.join(f'#{n}' for n in covered_issues)
        action, reason = 'noop', f'{len(flagged)} flagged finding(s) in {tag} already tracked in {refs}; not opening a duplicate issue.'
    else:
        action, reason = 'noop', f'No flagged findings for {tag}; nothing to open.'
    return {'action': action, 'channel': channel_name, 'tag': tag, 'title': title, 'labels': labels,
            'number': existing['number'] if existing else None, 'flagged': len(flagged), 'uncovered': len(uncovered),
            'coveredBy': covered_issues, 'reason': reason, 'comment': comment, 'body': body}


def sync_issue(api, channel_name, tag, report_dir, run_url, *, dry_run=False):
    report_data = json.loads((report_dir / 'vulnerability-report.json').read_text())
    summary_md = (report_dir / 'vulnerability-summary.md').read_text()
    plan = plan_issue(channel_name, tag, report_data, summary_md, run_url, list_open_packaging_issues(api))
    if not dry_run:
        if plan['action'] == 'create':
            created = api.json('issues', method='POST',
                               data={'title': plan['title'], 'body': plan['body'], 'labels': plan['labels']})
            plan['number'] = created['number']
            plan['url'] = created.get('html_url')
        elif plan['action'] == 'update':
            api.json(f'issues/{plan["number"]}', method='PATCH', data={'body': plan['body']})
        elif plan['action'] == 'close':
            api.json(f'issues/{plan["number"]}/comments', method='POST', data={'body': plan['comment']})
            api.json(f'issues/{plan["number"]}', method='PATCH',
                     data={'body': plan['body'], 'state': 'closed', 'state_reason': 'completed'})
    return plan


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    tools = commands.add_parser('tools', help='Download the pinned Syft and Grype')
    tools.add_argument('--output', type=Path, required=True)
    database = commands.add_parser('database', help='Download the current Grype database archive')
    database.add_argument('--output', type=Path, required=True, help='Directory; reuses a verified archive already there')
    database.add_argument('--listing', type=Path, help='Write the listing here (for cache keys)')
    database.add_argument('--listing-only', action='store_true')
    generate_command = commands.add_parser('generate', help='SBOMs of a staged package set')
    generate_command.add_argument('--inputs', type=Path, required=True, help='Downloaded release-* artifacts')
    generate_command.add_argument('--syft', type=Path, required=True)
    generate_command.add_argument('--output', type=Path, required=True)
    generate_command.add_argument('--timestamp', type=int, required=True)
    scan_command = commands.add_parser('scan', help='Grype and the policy over generated SBOMs')
    scan_command.add_argument('--sboms', type=Path, required=True)
    scan_command.add_argument('--grype', type=Path, required=True)
    scan_command.add_argument('--output', type=Path, required=True)
    scan_command.add_argument('--database', type=Path, required=True, help='Listing of the imported database')
    scan_command.add_argument('--release-tag', default='')
    scan_command.add_argument('--policy', type=Path, default=POLICY)
    scan_command.add_argument('--summary', type=Path)
    scan_command.add_argument('--released', action='store_true',
                              help="Re-scan a published release's SBOMs: report and flag, never block")
    issue_command = commands.add_parser('issue', help='Keep one vulnerability tracking issue current')
    issue_command.add_argument('--channel', choices=('stable', 'nightly'), required=True)
    issue_command.add_argument('--tag', required=True)
    issue_command.add_argument('--report', type=Path, required=True, help='Directory with vulnerability-report.json and vulnerability-summary.md')
    issue_command.add_argument('--run-url', required=True)
    issue_command.add_argument('--repository', default=os.environ.get('GITHUB_REPOSITORY', ''))
    issue_command.add_argument('--summary', type=Path)
    issue_command.add_argument('--dry-run', action='store_true', help='Print the planned issue action without writing to GitHub')
    args = parser.parse_args()
    if args.command == 'tools':
        print(json.dumps(fetch_tools(args.output), indent=2))
    elif args.command == 'database':
        listing = database_listing()
        if args.listing:
            args.listing.write_text(json.dumps(listing, indent=2) + '\n')
        if not args.listing_only:
            args.output.mkdir(parents=True, exist_ok=True)
            archive = args.output / listing['name']
            if not archive.is_file() or sha256(archive) != listing['sha256']:
                download(listing['url'], archive)
                if sha256(archive) != listing['sha256']:
                    raise ValueError('Grype database archive differs from its listed SHA-256')
            for stale in args.output.glob('vulnerability-db_*'):
                if stale != archive:
                    stale.unlink()
        print(json.dumps(listing))
    elif args.command == 'generate':
        args.output.mkdir(parents=True, exist_ok=False)
        receipts = {}
        for label in LABELS:
            directory = args.inputs / ('release-appimage' if label == 'appimage' else 'release-native-' + label)
            if label == 'appimage':
                receipt = json.loads((directory / 'appimage-build.json').read_text())
                package, version = directory / receipt['artifact']['file'], receipt['build']['version']
            else:
                receipt = json.loads((directory / 'native-audit.json').read_text())
                package, version = directory / receipt['package']['file'], receipt['manifest']['version']
                if sha256(package) != receipt['package']['sha256']:
                    raise ValueError('Package differs from its audit receipt: ' + package.name)
            receipts[label] = generate(package, label, args.syft, args.output / ('putgd-' + version + '-' + label + '.cdx.json'),
                                       args.timestamp, version)
        (args.output / 'sbom-receipts.json').write_text(json.dumps({'schemaVersion': 1, 'sboms': receipts}, indent=2) + '\n')
        print(json.dumps(receipts, indent=2))
    elif args.command == 'issue':
        if not args.repository:
            parser.error('--repository or GITHUB_REPOSITORY is required')
        plan = sync_issue(GitHub(args.repository), args.channel, args.tag, args.report, args.run_url,
                          dry_run=args.dry_run)
        if args.summary:
            with open(args.summary, 'a') as stream:
                stream.write(plan['reason'] + '\n')
        output = {key: value for key, value in plan.items() if key != 'body'}
        if args.dry_run and plan['action'] != 'noop':
            output['body'] = plan['body']
        print(json.dumps(output, indent=2))
    else:
        receipts = (published_receipts(args.sboms) if args.released
                    else json.loads((args.sboms / 'sbom-receipts.json').read_text())['sboms'])
        args.output.mkdir(parents=True, exist_ok=True)
        scan(args.grype, [args.sboms / receipt['file'] for receipt in receipts.values()], args.output)
        policy, mode = load_policy(args.policy), channel(args.release_tag)
        if args.released:
            # The release already shipped: what it needs is a new release, not a failed job.
            mode = 'published ' + mode
        database = json.loads(args.database.read_text())
        today = datetime.datetime.now(datetime.timezone.utc).date()
        items, flagged, blocks = report(args.sboms, args.output, receipts, policy, mode, database, today)
        (args.output / 'vulnerability-report.json').write_text(json.dumps(
            {'schemaVersion': 1, 'channel': mode, 'releaseTag': args.release_tag, 'database': database,
             'policy': policy, 'findings': items}, indent=1) + '\n')
        markdown = summary_markdown(receipts, items, database, mode, blocks)
        (args.output / 'vulnerability-summary.md').write_text(markdown)
        if args.summary:
            with open(args.summary, 'a') as stream:
                stream.write(markdown)
        level = 'error' if blocks else 'warning'
        for item in flagged[:20]:
            print(f'::{level}::{item["id"]} ({item["severity"]}) in {item["component"]} {item["version"]} '
                  f'({item["package"]}), fixed in {", ".join(item["fixedIn"]) or "?"}')
        print(f'{len(items)} findings, {len(flagged)} flagged; channel {mode} ' + ('blocks' if blocks else 'does not block'))
        if blocks and flagged:
            raise SystemExit(1)


if __name__ == '__main__':
    main()
