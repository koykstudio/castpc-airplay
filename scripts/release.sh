#!/usr/bin/env bash
# Builds both exes (x64, ARM64) with cross-build.sh and publishes them as a GitHub release of this (public) repo:
# castpc-airplay-x64.exe, castpc-airplay-arm64.exe, SHA256SUMS, and the exact source tarballs of the libraries built
# into them (OpenSSL, libplist, FFmpeg: GPL-3 section 6 / FFmpeg's checklist want them next to the binaries). Cast to PC pins a release by tag + checksums
# (winapp-receiver/AirPlay/helper.json, scripts/fetch-airplay.sh): no GPL source in the closed repo.
# Usage: scripts/release.sh <tag, e.g. v0.2.0> [notes]     (CASTPC_OUT: the work folder, default out/)
set -euo pipefail
R=$(cd "$(dirname "$0")/.." && pwd)
tag=${1:?tag}; notes=${2:-"castpc-airplay $tag"}
W=${CASTPC_OUT:-$R/out}
[ -z "$(git -C "$R" status --porcelain -- helper lib CMakeLists.txt)" ] || { echo "commit the helper first" >&2; exit 1; }
for T in x86_64-w64-mingw32 aarch64-w64-mingw32; do CASTPC_OUT=$W TRIPLE=$T "$R/scripts/cross-build.sh" > /dev/null; done
rel=$W/release-$tag; rm -rf "$rel"; mkdir -p "$rel"
cp "$W/build-x86_64-w64-mingw32/castpc-airplay-x86_64-w64-mingw32.exe" "$rel/castpc-airplay-x64.exe"
cp "$W/build-aarch64-w64-mingw32/castpc-airplay-aarch64-w64-mingw32.exe" "$rel/castpc-airplay-arm64.exe"
"$R/scripts/source-tarballs.sh" "$rel"
(cd "$rel" && shasum -a 256 castpc-airplay-*.exe > SHA256SUMS && cat SHA256SUMS)
git -C "$R" tag -a "$tag" -m "$notes" && git -C "$R" push -q origin "$tag"
gh release create "$tag" -R koykstudio/castpc-airplay --title "castpc-airplay $tag" --notes "$notes (built from $(git -C "$R" rev-parse --short HEAD) by scripts/release.sh; source: this tag)" \
  "$rel/castpc-airplay-x64.exe" "$rel/castpc-airplay-arm64.exe" "$rel/SHA256SUMS" "$rel"/src-*
