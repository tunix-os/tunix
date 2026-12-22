# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set(CMAKE_SYSTEM_NAME Tunix)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
get_filename_component(_tunix_sdk "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_LIST_DIR}")
set(CMAKE_SYSROOT "${_tunix_sdk}/sysroot")
if(NOT DEFINED CMAKE_C_COMPILER)
  set(CMAKE_C_COMPILER "${_tunix_sdk}/bin/x86_64-unknown-tunix-gcc")
endif()
# The small SDK ships a C wrapper. C++ requires the target GNU compiler
# and its matching development headers/libraries in the sysroot.
if(NOT DEFINED CMAKE_CXX_COMPILER)
  set(CMAKE_CXX_COMPILER x86_64-unknown-tunix-g++)
endif()
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
