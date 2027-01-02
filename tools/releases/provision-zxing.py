"""Build the shared Ubuntu 26 DEB's static reader from the AppImage pin."""
import json
import os
from pathlib import Path
import runpy
import sys
import tempfile

root = Path(__file__).resolve().parents[2]
provision = runpy.run_path(str(root / 'tools/releases/provision-appimage.py'))
pin = provision['pins'](root)['zxing']
run = provision['run']
prefix = Path(sys.argv[1])
prefix.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(dir=prefix) as tmp:
    source = Path(tmp) / 'zxing'
    provision['checkout'](pin, source)
    provision['zxing_notices'](root, source)
    build = Path(tmp) / 'build'
    run('cmake', '-G', 'Ninja', '-S', source, '-B', build, '-DCMAKE_BUILD_TYPE=Release',
        '-DBUILD_SHARED_LIBS=OFF', '-DCMAKE_POSITION_INDEPENDENT_CODE=ON', '-DZXING_DISABLE_PCH=ON',
        '-DCMAKE_INSTALL_LIBDIR=lib', '-DCMAKE_INSTALL_PREFIX=' + str(prefix), *pin['configure'])
    run('cmake', '--build', build, '--parallel', str(len(os.sched_getaffinity(0))))
    run('cmake', '--install', build)
    item = next(c for c in json.loads((root / 'packaging/appimage/components.json').read_text())['components']
                if c['id'] == 'zxing')
    for name in item['licenseFiles']:
        (prefix / name).write_bytes((source / name).read_bytes())
    item.update(version=pin['release'], source=pin, files=['usr/bin/putgd-ocr'])
    (prefix / 'zxing.json').write_text(json.dumps(item, indent=2) + '\n')
