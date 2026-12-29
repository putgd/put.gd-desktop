#!/usr/bin/env python3
"""Run shell commands side by side: side_by_side.py COMMAND COMMAND...

When one fails, stop the others with everything they started, and exit with its status.
A plain `command &` would keep running after the step had failed.
"""
import ctypes
import os
import signal
import subprocess
import sys

PR_SET_CHILD_SUBREAPER = 36


def stop(groups):
    for number in (signal.SIGINT, signal.SIGTERM):
        signal.signal(number, signal.SIG_IGN)
    for group in groups:
        try:
            os.killpg(group, signal.SIGKILL)
        except ProcessLookupError:
            pass
    for group in groups:
        try:
            while True:
                os.waitpid(-group, 0)
        except ChildProcessError:
            pass


def run(commands):
    # Orphans of a stopped command become our children, so stop() can wait for them too.
    if ctypes.CDLL(None, use_errno=True).prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0):
        raise OSError(ctypes.get_errno(), 'prctl')
    # A cancelled step gets a signal; leave through stop().
    for number in (signal.SIGINT, signal.SIGTERM):
        signal.signal(number, lambda received, _: sys.exit(128 + received))
    running = {}
    try:
        for command in commands:
            # Its own session, and so its own process group, which stop() ends as a whole.
            process = subprocess.Popen(['bash', '-ec', command], stdin=subprocess.DEVNULL, start_new_session=True)
            running[process.pid] = process
        waiting = set(running)
        while waiting:
            pid, status = os.wait()
            if pid not in waiting:
                continue
            waiting.remove(pid)
            code = os.waitstatus_to_exitcode(status)
            if code:
                code = code if code > 0 else 128 - code
                print(f'Exit status {code}, so the commands beside it are stopped: {running[pid].args[-1]}',
                      file=sys.stderr, flush=True)
                return code
        return 0
    finally:
        stop(running)


if __name__ == '__main__':
    sys.exit(run(sys.argv[1:]))
