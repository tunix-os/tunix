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
