#!/usr/bin/env bash
# Use the same signed indexes when a shared download vanishes after push CI.
set -euo pipefail
export PUTGD_PKG_TIMEOUT=300 PUTGD_PKG_STALL=120 PUTGD_PKG_ATTEMPTS=3
# The AppImage's GPL corresponding source includes the bundled distro source packages.
printf 'Types: deb-src\nURIs: http://archive.ubuntu.com/ubuntu/\nSuites: noble noble-updates noble-security\nComponents: main restricted universe multiverse\nSigned-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg\n' | sudo tee /etc/apt/sources.list.d/putgd-appimage-src.sources > /dev/null
# The ranked mirror list the CI images are built with, for the source indexes too (#1668).
sudo python3 tools/ci/hosted_apt_mirrors.py
sudo bash tools/ci/ubuntu-mirrors.sh
if ! grep -rqs 'mirror+file:/etc/apt/putgd-mirrors.txt' /etc/apt/sources.list /etc/apt/sources.list.d; then
  echo '::error::The Ubuntu sources do not use the ranked mirror list /etc/apt/putgd-mirrors.txt'
  exit 1
fi
sudo --preserve-env=GITHUB_STEP_SUMMARY,PUTGD_PKG_TIMEOUT,PUTGD_PKG_STALL,PUTGD_PKG_ATTEMPTS bash tools/ci/install-packages.sh
