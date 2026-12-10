#!/bin/bash
# Copyright 2026 Subspace
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail

if [ -z "${SUBSPACE_REPO:-}" ]; then
  export SUBSPACE_REPO="$(cd "$(dirname "$0")/.." && pwd)"
  copy="$(mktemp /tmp/update-linux.XXXXXX.sh)"
  cp "$0" "$copy"
  exec bash "$copy" "$@"
fi
trap 'rm -f "$0"' EXIT

version="${1:-}"
cd "$SUBSPACE_REPO"
build=build/linux
out=/mnt/c/Users/Dust/Desktop/Subspace-Project/zip
[ -d "$out" ] || out="$SUBSPACE_REPO/build"

if [ -n "$(git status --porcelain --untracked-files=no)" ]; then
  echo "Local changes in $SUBSPACE_REPO:"
  git status --short --untracked-files=no
  echo "Discard them with: git checkout -- ."
  exit 1
fi

git fetch origin --tags
if [ -n "$version" ]; then
  git checkout -q "Subspace-$version"
else
  git checkout -q main
  git pull -q --ff-only origin main
fi
echo "Building $(git describe --tags --always)"

if [ ! -f "$build/build.ninja" ]; then
  cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_QT=ON -DENABLE_NOGUI=ON \
    -DLINUX_LOCAL_DEV=ON -DENABLE_VULKAN=ON -DENABLE_AUTOUPDATE=OFF -DENABLE_ANALYTICS=OFF \
    -DENCODE_FRAMEDUMPS=OFF -DENABLE_LLVM=OFF -DUSE_DISCORD_PRESENCE=OFF -DUSE_RETRO_ACHIEVEMENTS=OFF \
    -DUSE_MGBA=OFF -DUSE_UPNP=OFF -DENABLE_CLI_TOOL=OFF -DENABLE_TESTS=OFF
fi
ninja -C "$build"

if [ -z "$version" ]; then
  echo "Built latest main in $build/Binaries (no package without a version)."
  exit 0
fi

bin="$build/Binaries"
stage="$(mktemp -d)"
pkg="$stage/Subspace"
mkdir -p "$pkg"
install -m 755 "$bin/dolphin-emu" "$bin/dolphin-emu-nogui" "$pkg/"
strip --strip-unneeded "$pkg/dolphin-emu" "$pkg/dolphin-emu-nogui"
cp -RL "$bin/Sys" "$pkg/Sys"
for extra in Games Licenses COPYING; do
  [ -e "$bin/$extra" ] && cp -RL "$bin/$extra" "$pkg/$extra"
done
find "$pkg/Games" -type f ! -name '*.txt' -delete 2>/dev/null || true
touch "$pkg/portable.txt"

tarball="$out/Subspace-$version-linux.tar.gz"
tar -czf "$tarball" -C "$stage" Subspace
rm -rf "$stage"
echo "Packaged $tarball"
ls -lh "$tarball"
