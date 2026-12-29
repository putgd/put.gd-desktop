#!/usr/bin/env python3
"""Run shell commands side by side: side_by_side.py COMMAND COMMAND...

When one fails, stop the others with everything they started, and exit with its status.
A plain `command &` would keep running after the step had failed.
"""
import os
import signal
import subprocess
import sys
import time


def given_environment():
    """The environment this script was started with.

    Where no locale is set, Python adds LC_CTYPE to its own. ccache then finds
    nothing of what was compiled without it.
    """
    environment = dict(os.environ)
    with open('/proc/self/environ', 'rb') as given:
        if not any(entry.startswith(b'LC_CTYPE=') for entry in given.read().split(b'\0')):
            environment.pop('LC_CTYPE', None)
    return environment


def run(commands):
    signals = (signal.SIGINT, signal.SIGTERM)
    for number in signals:
        signal.signal(number, lambda received, _: sys.exit(128 + received))
    environment = given_environment()
    started = []
    try:
        for command in commands:
            started.append(subprocess.Popen(['bash', '-ec', command], stdin=subprocess.DEVNULL, start_new_session=True,
                                            env=environment))
        print(f'Started {len(started)} commands side by side', flush=True)
        while True:
            codes = [process.poll() for process in started]
            for process, code in zip(started, codes):
                if code:
                    code = code if code > 0 else 128 - code
                    print(f'Exit status {code}, so the commands beside it are stopped: {process.args[-1]}',
                          file=sys.stderr, flush=True)
                    return code
            if None not in codes:
                return 0
            time.sleep(0.1)
    finally:
        # A signal during Popen can still leave a command: a cancelled run publishes nothing and its machine is thrown away.
        for number in signals:
            signal.signal(number, signal.SIG_IGN)
        running = [process for process in started if process.poll() is None]
        for process in running:
            os.killpg(process.pid, signal.SIGKILL)
        for process in running:
            process.wait()


if __name__ == '__main__':
    sys.exit(run(sys.argv[1:]))
