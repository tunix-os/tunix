#!/usr/bin/env bash
# Build the pinned CET-capable emulator without installing system-wide files.
set -euo pipefail

repo_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tools_dir="$repo_dir/build/tools"
version=11.1.2
archive="$tools_dir/qemu-$version.tar.xz"
source_dir="$tools_dir/qemu-$version"
output_dir="$tools_dir/qemu-build"
sha256=731b5681e4bb18be313231579b8efd0296c5b015fa36dc533874b639ba838016
jobs=${QEMU_BUILD_JOBS:-8}
if [[ ! $jobs =~ ^[1-9][0-9]*$ ]]; then
    echo 'QEMU_BUILD_JOBS must be a positive integer' >&2
    exit 1
fi
for tool in curl sha256sum tar ninja pkg-config python3 cc c++ flock; do
    command -v "$tool" >/dev/null || { echo "Missing QEMU build tool: $tool (see README.md)" >&2; exit 1; }
done
pkg-config --exists glib-2.0 pixman-1 gtk+-3.0 || {
    echo 'Install libglib2.0-dev libpixman-1-dev libgtk-3-dev (see README.md)' >&2
    exit 1
}
mkdir -p "$tools_dir"
# Serialize independent invocations sharing the same source and output tree.
exec 9>"$tools_dir/qemu-build.lock"
flock 9
if [[ ! -f $archive ]]; then
    curl --fail --location --retry 3 "https://download.qemu.org/qemu-$version.tar.xz" -o "$archive.part"
    mv -- "$archive.part" "$archive"
fi
printf '%s  %s\n' "$sha256" "$archive" | sha256sum --check --status || {
    echo "QEMU checksum mismatch: remove $archive and retry" >&2
    exit 1
}
if [[ ! -d $source_dir ]]; then
    tar -xJf "$archive" -C "$tools_dir"
fi
mkdir -p "$output_dir"
cd "$output_dir"
# Reconfiguration is inexpensive; Ninja reuses existing objects on repeated runs.
"$source_dir/configure" --target-list=x86_64-softmmu --enable-kvm --enable-tcg \
    --enable-gtk --disable-sdl --disable-docs --disable-werror
ninja -j "$jobs"
"$output_dir/qemu-system-x86_64" --version
