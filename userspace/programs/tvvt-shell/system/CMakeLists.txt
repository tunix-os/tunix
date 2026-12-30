# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

cmake_minimum_required(VERSION 3.22)
project(tunix_system LANGUAGES CXX C)
set(CMAKE_CXX_STANDARD 20)
find_package(Qt6 6.11 REQUIRED COMPONENTS Gui Qml Quick Concurrent DBus)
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
client_binding(shell "${data}/tunix-wayland/tvvt-shell-v1.xml")
client_binding(appearance "${data}/tunix-wayland/tunix-appearance-v1.xml")
client_binding(workspace "${data}/wayland-protocols/staging/ext-workspace/ext-workspace-v1.xml")

qt_add_qml_module(TunixSystem
    SHARED URI Tunix.System VERSION 1.0
    PLUGIN_TARGET TunixSystem
    OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/Tunix/System"
    SOURCES sound.hpp sound_model.cpp sound_model.hpp desktop.cpp desktop.hpp media.cpp media.hpp telemetry.cpp telemetry.hpp
            task_monitor.cpp task_monitor.hpp
            catalog.cpp catalog.hpp calculate.cpp calculate.hpp match.hpp process.hpp
            results.cpp results.hpp scanner.cpp scanner.hpp launcher.cpp launcher.hpp launcher_preferences.hpp
            shell.h shell.c workspace.h workspace.c appearance.h appearance.c)
target_link_libraries(TunixSystem PRIVATE tunix-audio Qt6::Qml Qt6::Quick Qt6::Gui Qt6::Concurrent Qt6::DBus wayland-client)
target_include_directories(TunixSystem PRIVATE ${CMAKE_CURRENT_BINARY_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
install(TARGETS TunixSystem LIBRARY DESTINATION qml/Tunix/System)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/Tunix/System/qmldir"
              "${CMAKE_CURRENT_BINARY_DIR}/Tunix/System/TunixSystem.qmltypes"
        DESTINATION qml/Tunix/System)
