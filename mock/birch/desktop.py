#!/usr/bin/env python3
"""Starts one fresh lab desktop with the mock, ready to use on the lab's wall.

  python3 mock/birch/desktop.py --ci-run RUN --commit SHA                    Kubuntu, for two hours
  python3 mock/birch/desktop.py --ci-run RUN --commit SHA --desktop ubuntu   Ubuntu GNOME
  --minutes 240   keep it longer. Ctrl+C ends it, and so does touch /tmp/mock-stop inside it.

It uses the lab checkout's own code and runs nothing of put.gd on this computer."""
import argparse
import importlib.machinery
import importlib.util
import pathlib
import sys

parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('--lab', type=pathlib.Path, default=pathlib.Path.home() / 'work/lab')
parser.add_argument('--desktop', default='kubuntu', choices=('kubuntu', 'ubuntu'))
parser.add_argument('--ci-run', type=int, required=True)
parser.add_argument('--commit', required=True)
parser.add_argument('--minutes', type=int, default=120)
options = parser.parse_args()

sys.path.insert(0, str(options.lab))
loader = importlib.machinery.SourceFileLoader('lab', str(options.lab / 'lab'))
lab = importlib.util.module_from_spec(importlib.util.spec_from_loader('lab', loader))
sys.modules['lab'] = lab
loader.exec_module(lab)

plain = lab.start
def start(name, chart, values):
    values['minutes'] = options.minutes + 10
    values['title'] = f'Mock Birch on {options.desktop}'
    print('job', name, flush=True)
    plain(name, chart, values)
lab.start = start

lab.LOGS.mkdir(parents=True, mode=0o700, exist_ok=True)
try:
    artifacts = lab.github_artifacts(options.desktop, argparse.Namespace(ci_run=options.ci_run, commit=options.commit))
    passed = lab.test(options.desktop, '', pathlib.Path(__file__).with_name('setup.py'), '', 'mock',
                      settings={'mockMinutes': options.minutes}, ci=artifacts)
except KeyboardInterrupt:
    passed = True
finally:
    lab.remove(*list(lab.jobs))
sys.exit(0 if passed else 1)
