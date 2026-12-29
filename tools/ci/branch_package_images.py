#!/usr/bin/env python3
"""Resolve only the existing build images a package-only dispatch needs."""
import json
import os
import re
import subprocess
import sys

import ci_images

TARGETS = ('archlinux', 'appimage', 'ubuntu24.04', 'ubuntu26.04', 'debian13', 'fedora44', 'fedora45')


def profiles(target):
    if target != 'all' and target not in TARGETS:
        raise ValueError('Unknown branch package target.')
    selected = TARGETS if target == 'all' else (target,)
    return ['linux-26.04', *('appimage' if p == 'appimage' else f'native-{p}' for p in selected)]


def resolve(target, registry):
    images, missing, _ = ci_images.plan(registry, ci_images.week(), True, profiles=profiles(target))
    if missing:
        raise ValueError('CI has no existing build image for ' + ', '.join(missing) + '.')
    for profile, tag in images.items():
        digest = subprocess.check_output(['docker', 'buildx', 'imagetools', 'inspect',
                                          '--format', '{{.Manifest.Digest}}', tag], text=True).strip()
        if not re.fullmatch(r'sha256:[a-f0-9]{64}', digest):
            raise ValueError(f'Could not pin the {profile} build image.')
        images[profile] = f'{tag}@{digest}'
    return images


if __name__ == '__main__':
    try:
        registry = 'ghcr.io/' + os.environ['GITHUB_REPOSITORY_OWNER'].lower() + '/putgd-ci'
        ci_images.output('images', json.dumps(resolve(sys.argv[1], registry), separators=(',', ':')))
    except (ValueError, subprocess.SubprocessError) as error:
        sys.exit(str(error))
