# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
cmake_minimum_required(VERSION 3.22)
project(tvvt_layout_test LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_AUTOMOC ON)
find_package(Qt6 6.11 REQUIRED COMPONENTS Core Qml)
get_filename_component(panel ../../userspace/programs/tvvt-shell/panel ABSOLUTE)
add_executable(layout-test layout.cpp ${panel}/layout_store.cpp ${panel}/layout_schema.cpp
    ${panel}/widget_catalog.cpp ${panel}/widget_catalog.hpp)
target_include_directories(layout-test PRIVATE ${panel})
target_link_libraries(layout-test PRIVATE Qt6::Core Qt6::Qml)
qt_add_resources(layout-test presets PREFIX "/tvvt" BASE ${panel}
    FILES ${panel}/Geometry.js ${panel}/Layout.js ${panel}/layouts/vector.json ${panel}/layouts/orbit.json ${panel}/layouts/bloom.json)
qt_add_resources(layout-test tests PREFIX "/tvvt" FILES geometry.js)
target_compile_options(layout-test PRIVATE -UNDEBUG -Wall -Wextra)

# Exercise the same geometry model as the Settings page, without a display
# server or a copy of the wire constants.
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
get_filename_component(settings ../../userspace/programs/appearance ABSOLUTE)
get_filename_component(display_xml ../../ports/tunix-display-protocol/data/tvvt-display-v1.xml ABSOLUTE)
add_custom_command(OUTPUT display_control.h
    COMMAND ${WAYLAND_SCANNER} --strict client-header ${display_xml} display_control.h
    DEPENDS ${display_xml} VERBATIM)
add_executable(arrangement-test arrangement.cpp ${settings}/display_layout.cpp display_control.h)
target_include_directories(arrangement-test PRIVATE ${settings} ${CMAKE_CURRENT_BINARY_DIR})
target_compile_options(arrangement-test PRIVATE -UNDEBUG -Wall -Wextra)
target_link_libraries(arrangement-test PRIVATE Qt6::Core)
