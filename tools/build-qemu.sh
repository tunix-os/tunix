#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Build the pinned CET-capable emulator without installing system-wide files.
set -euo pipefail

repo_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tools_dir="$repo_dir/build/tools"
source_dir="$repo_dir/qemu"
output_dir="$tools_dir/qemu-build"
jobs=${QEMU_BUILD_JOBS:-8}
if [[ ! $jobs =~ ^[1-9][0-9]*$ ]]; then
    echo 'QEMU_BUILD_JOBS must be a positive integer' >&2
    exit 1
fi
for tool in git ninja pkg-config python3 cc c++ flock; do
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
# Do not reset an initialized checkout: local emulator patches are intentional.
if [[ ! -f $source_dir/configure ]]; then
    git -C "$repo_dir" submodule update --init -- qemu
fi
# Meson build directories cannot be moved between source trees. Preserve the old
# tarball build for comparison, and start fresh when switching to the submodule.
if [[ -f $output_dir/config-host.mak ]] &&
   ! grep -Fxq "SRC_PATH=$source_dir" "$output_dir/config-host.mak"; then
    mv -- "$output_dir" "$output_dir.previous.$(date +%s).$$"
fi
mkdir -p "$output_dir"
cd "$output_dir"
# Reconfiguration is inexpensive; Ninja reuses existing objects on repeated runs.
graphics=()
if [[ ${QEMU_VIRGL:-0} == 1 ]]; then
    graphics+=(--enable-opengl --enable-virglrenderer)
    case ${QEMU_VIRGL_RENDERER:-local} in
        local)
            # Keep the renderer private to this emulator. Guests can change
            # VirGL hosts without changing Tunix or the desktop's libraries.
            prefix=$(python3 -B "$repo_dir/tools/virgl/host.py" "$tools_dir" "$jobs")
            export PKG_CONFIG_PATH="$prefix/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
            graphics+=("--extra-ldflags=-Wl,-rpath,$prefix/lib")
            ;;
        system) ;;
        *) echo "QEMU_VIRGL_RENDERER must be local or system" >&2; exit 1 ;;
    esac
fi
"$source_dir/configure" "${graphics[@]}" --target-list=x86_64-softmmu --enable-kvm --enable-tcg \
    --enable-gtk --disable-sdl --disable-docs --disable-werror
ninja -j "$jobs"
"$output_dir/qemu-system-x86_64" --version
