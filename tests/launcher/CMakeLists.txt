# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

cmake_minimum_required(VERSION 3.22)
project(tunix_launcher_probe LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
find_package(Qt6 6.11 REQUIRED COMPONENTS Widgets)
add_executable(launcher-probe probe.cpp calculate.cpp catalog.cpp results.cpp)
target_link_libraries(launcher-probe PRIVATE Qt6::Widgets wayland-client)
install(TARGETS launcher-probe RUNTIME DESTINATION bin)
