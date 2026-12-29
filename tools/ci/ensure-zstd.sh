#!/usr/bin/env bash
# Nightly retention runs on Ubuntu 24.04. USN-9627-1 fixes both packages
# without changing the upstream version printed by zstd --version.
set -euo pipefail

zstd_ready() {
  local arch package installed decoded
  arch=$(dpkg --print-architecture) || return 1
  for package in zstd libzstd1; do
    installed=$(dpkg-query -W -f='${db:Status-Status} ${Version}' "$package:$arch") || return 1
    [[ $installed == 'installed '* ]] || return 1
    dpkg --compare-versions "${installed#installed }" ge '1.5.5+dfsg2-2ubuntu0.1' || return 1
  done
  decoded=$(printf putgd | zstd -q -c | zstd -q -d -c) || return 1
  [[ $decoded == putgd ]]
}

if ! zstd_ready; then
  sudo bash tools/ci/install-packages.sh --no-install-recommends zstd libzstd1
  if ! zstd_ready; then
    echo 'Cannot check the RPM indexes. Verify the Ubuntu zstd and libzstd1 updates and decompression.' >&2
    exit 1
  fi
fi
