#!/usr/bin/env bash
# Puts the exact source tarballs of the libraries cross-build.sh builds into the exes (OpenSSL 3.5.10, libplist 2.8.1,
# FFmpeg 9.1) into <dir> as src-*, for the release (keep the versions in step with cross-build.sh).
# Usage: scripts/source-tarballs.sh <dir>
set -euo pipefail
d=${1:?dir}; mkdir -p "$d"; cd "$d"
[ -f src-openssl-3.5.10.tar.gz ] || gh release download openssl-3.5.10 -R openssl/openssl -p 'openssl-3.5.10.tar.gz' -O src-openssl-3.5.10.tar.gz
[ -f src-libplist-2.8.1.tar.bz2 ] || gh release download 2.8.1 -R libimobiledevice/libplist -p 'libplist-2.8.1.tar.bz2' -O src-libplist-2.8.1.tar.bz2
[ -f src-ffmpeg-9.1.tar.xz ] || curl -fsSL -o src-ffmpeg-9.1.tar.xz https://ffmpeg.org/releases/ffmpeg-9.1.tar.xz
ls -la src-*
