# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027 Tunix contributors

# Share the platform conventions with the LLVM bundled in Rust. Table
# generators are independent host binaries, never a target try_run.
list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_LIST_DIR}/../rust/cmake")
set(CMAKE_SYSTEM_NAME Tunix)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(CMAKE_C_COMPILER_TARGET x86_64-unknown-tunix)
set(CMAKE_CXX_COMPILER_TARGET x86_64-unknown-tunix)
set(CMAKE_ASM_COMPILER_TARGET x86_64-unknown-tunix)
set(CMAKE_C_COMPILER_EXTERNAL_TOOLCHAIN "$ENV{TUNIX_GNU_PREFIX}")
set(CMAKE_CXX_COMPILER_EXTERNAL_TOOLCHAIN "$ENV{TUNIX_GNU_PREFIX}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
