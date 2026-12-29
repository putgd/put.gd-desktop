#!/usr/bin/env bash
# Run sdk-source.sh, and once more when its download fails or hangs. This isn't in that
# file because the file is part of the key of the built SDKs and the compiler caches,
# and trying again changes nothing about the source.
set -euo pipefail
source=build/dependencies/aws-sdk-cpp
if [ -e "$source" ] || [ -L "$source" ]; then echo "The SDK source directory must be new: $source" >&2; exit 1; fi
# Now and then a connection hangs for minutes while it is set up, and a new one
# works at once. So the first try gets 90 seconds; a usual one takes 25. The
# second has no limit, for a day when GitHub is slow. The limit ends every process of
# the first try, so that none still writes into the directory deleted here. Ubuntu
# 26.04's timeout command would only end the first of them. The first try also ends
# when this script is stopped, which side_by_side.py does when a command beside it fails.
if ! "${PYTHON:-python3}" -c '
import os, signal, subprocess, sys, time
os.setpgrp()
script, end = os.getppid(), time.monotonic() + 90
download = subprocess.Popen(sys.argv[1:])
while download.poll() is None:
    if time.monotonic() > end or os.getppid() != script:
        os.killpg(0, signal.SIGKILL)
    time.sleep(0.1)
sys.exit(download.returncode)
' bash tools/ci/sdk-source.sh; then
  echo '::warning::Downloading the AWS SDK source again: the first try failed or took over 90 seconds' >&2
  sleep 1
  rm -rf "$source"
  bash tools/ci/sdk-source.sh
fi
