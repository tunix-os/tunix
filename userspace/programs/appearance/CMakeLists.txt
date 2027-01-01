# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

cmake_minimum_required(VERSION 3.22)
project(tunix_appearance LANGUAGES CXX C)
set(CMAKE_CXX_STANDARD 20)
find_package(Qt6 6.11 REQUIRED COMPONENTS Widgets Concurrent)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
qt_standard_project_setup(REQUIRES 6.6)

# Generate client bindings from the same protocol packages as the compositor.
# Only the scanner and Qt generators run on the build machine.
function(client_binding name xml)
    foreach(format client-header private-code)
        if(format STREQUAL client-header)
            set(output "${name}.h")
        else()
            set(output "${name}.c")
        endif()
        add_custom_command(OUTPUT "${output}"
            COMMAND "${WAYLAND_SCANNER}" "${format}" "${xml}" "${output}"
            DEPENDS "${xml}" VERBATIM)
    endforeach()
endfunction()
set(data "${CMAKE_SYSROOT}/usr/share")
client_binding(display_control "${data}/tunix-wayland/tvvt-display-v1.xml")
client_binding(shell "${data}/tunix-wayland/tvvt-shell-v1.xml")
client_binding(appearance "${data}/tunix-wayland/tunix-appearance-v1.xml")
find_package(Freetype REQUIRED)
find_package(Fontconfig REQUIRED)
add_executable(tunix-appearance appearance.cpp sound_model.cpp sound_model.hpp fonts.cpp admin_grant.cpp time_page.cpp users_page.cpp session.c
    display_page.cpp display_layout.cpp display_control.h display_control.c
    shell.h shell.c appearance.h appearance.c)
target_include_directories(tunix-appearance PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(tunix-appearance PRIVATE xkbcommon Qt6::Widgets Qt6::Concurrent tunix-audio wayland-client
    Freetype::Freetype Fontconfig::Fontconfig)
