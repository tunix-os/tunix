# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
# Source from the pinned release's top level. rustc's metadata version must
# match the compiler that built the installed rlibs, including the tarball tag.
export RUSTC_BOOTSTRAP=1 RUSTC_INSTALL_BINDIR=bin
export CFG_COMPILER_HOST_TRIPLE=x86_64-unknown-tunix CFG_DEFAULT_CODEGEN_BACKEND=llvm
export CFG_RELEASE_CHANNEL=stable CFG_DISABLE_UNSTABLE_FEATURES=1
export CFG_RELEASE=$(cat src/version)
export CFG_VER_HASH=$(sed -n '1p' git-commit-info)
export CFG_VER_DATE=$(sed -n '3p' git-commit-info)
export CFG_VERSION="$CFG_RELEASE ($(sed -n '2p' git-commit-info) $CFG_VER_DATE) (built from a source tarball)"
# x.py normally declares this compiler-only cfg. Keep it recognized but
# unset in stage one and in the native rebuild.
export CARGO_TARGET_X86_64_UNKNOWN_TUNIX_RUSTFLAGS='--check-cfg=cfg(bootstrap)'
export LLVM_LINK_SHARED=1 LLVM_RUSTLLVM=1
export REAL_LIBRARY_PATH_VAR=LD_LIBRARY_PATH
