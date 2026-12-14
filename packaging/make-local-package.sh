#!/usr/bin/env bash
# Stage a local Arch package recipe from this exact tree; no network or install.
set -euo pipefail
repo_dir=$(cd -- "$(dirname -- "$0")/.." && pwd)
if (( $# != 1 )); then
  printf 'Usage: %s NEW-OUTPUT-DIRECTORY\n' "$0" >&2
  exit 2
fi
# Use a new directory so existing recipe, tarball, and project are untouched.
mkdir -- "$1"
out=$(cd -- "$1" && pwd)
version=0.1.0.pointer1
archive="hintbox-local-$version.tar.gz"

stage=$(mktemp -d)
trap 'rm -rf -- "$stage"' EXIT
base="hintbox-local-$version"
mkdir -- "$stage/$base"
cd -- "$repo_dir"
cp -R LICENSE Makefile README.md hintbox-focused-pids protocols "$stage/$base"
mkdir -- "$stage/$base/src"
cp -- src/hintbox.c src/hint_selection.h src/pointer_mode.[ch] "$stage/$base/src/"
chmod +x -- "$stage/$base/hintbox-focused-pids"
tar -C "$stage" --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner \
    -cf - "$base" | gzip -n > "$out/$archive"
read -r digest _ < <(sha256sum "$out/$archive")
sed -e "s/@VERSION@/$version/g" -e "s/@SHA256@/$digest/g" \
    packaging/PKGBUILD.local.in > "$out/PKGBUILD"

printf 'Staged local Arch source package in %s.\n' "$out"
printf 'To build a package (not install): cd %q && makepkg\n' "$out"
