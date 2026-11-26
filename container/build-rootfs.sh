#!/bin/sh
# Builds the desktop container image with Docker and flattens it into
# .cache/desktop-rootfs.tar.xz for the OpenEmbedded recipe. Prints the SHA-256
# the recipe must pin.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
out=${1:-$here/../.cache/desktop-rootfs.tar.xz}
tag=onekvm-sim-desktop:build
mkdir -p "$(dirname "$out")"

docker build --pull -t "$tag" -f "$here/Dockerfile" "$here/.."
id=$(docker create "$tag")
trap 'docker rm "$id" >/dev/null' EXIT
# Docker injects empty device nodes and mountpoints; nspawn creates its own.
docker export "$id" | xz -T0 -6 > "$out.tmp"
mv "$out.tmp" "$out"
sha256sum "$out"
