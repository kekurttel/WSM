add_library(wsm-services STATIC
    src/services.cpp
)

target_include_directories(wsm-services PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(wsm-services PUBLIC
    wsm-proto
    wsm-platform
)

if(WIN32)
    target_link_libraries(wsm-services PUBLIC ole32 user32)
    return()
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(WSM_CLIPBOARD REQUIRED IMPORTED_TARGET wayland-client xcb xcb-xfixes)
pkg_check_modules(WSM_PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
# Unicode normalisation of file names (macOS and Linux spell accents differently).
pkg_check_modules(WSM_GLIB REQUIRED IMPORTED_TARGET glib-2.0)
# 1.39 is the first with ext-data-control. The older wlr protocol was never part of this package,
# so WSM carries its XML.
pkg_check_modules(WSM_WAYLAND_PROTOCOLS REQUIRED wayland-protocols>=1.39)
pkg_get_variable(WSM_WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
pkg_get_variable(WSM_WAYLAND_SCANNER wayland-scanner wayland_scanner)
if(NOT WSM_WAYLAND_SCANNER)
    find_program(WSM_WAYLAND_SCANNER wayland-scanner REQUIRED)
endif()

set(WSM_PROTOCOL_DIR "${CMAKE_CURRENT_BINARY_DIR}/protocol")
file(MAKE_DIRECTORY "${WSM_PROTOCOL_DIR}")
foreach(xml
        "${WSM_WAYLAND_PROTOCOLS_DIR}/staging/ext-data-control/ext-data-control-v1.xml"
        "${CMAKE_CURRENT_SOURCE_DIR}/protocol/wlr-data-control-unstable-v1.xml")
    get_filename_component(name "${xml}" NAME_WE)
    add_custom_command(OUTPUT "${WSM_PROTOCOL_DIR}/${name}-client.h" "${WSM_PROTOCOL_DIR}/${name}.c"
        COMMAND "${WSM_WAYLAND_SCANNER}" client-header "${xml}" "${WSM_PROTOCOL_DIR}/${name}-client.h"
        COMMAND "${WSM_WAYLAND_SCANNER}" private-code "${xml}" "${WSM_PROTOCOL_DIR}/${name}.c"
        DEPENDS "${xml}" VERBATIM)
    target_sources(wsm-services PRIVATE "${WSM_PROTOCOL_DIR}/${name}-client.h" "${WSM_PROTOCOL_DIR}/${name}.c")
endforeach()

target_sources(wsm-services PRIVATE
    src/linux/audio.cpp
    src/linux/bridges.cpp
    src/linux/clipboard.cpp
    src/linux/clipboard_wayland.cpp
    src/linux/clipboard_x11.cpp
    src/linux/share_fs.cpp
)
target_include_directories(wsm-services PRIVATE "${WSM_PROTOCOL_DIR}")
target_link_libraries(wsm-services PRIVATE
    PkgConfig::WSM_CLIPBOARD
    PkgConfig::WSM_PIPEWIRE
    PkgConfig::WSM_GLIB
)
