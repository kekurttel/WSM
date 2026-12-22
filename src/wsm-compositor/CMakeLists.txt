if(WIN32)
    add_library(wsm-compositor STATIC
        src/compositor.cpp
        src/keycodes.cpp
    )

    target_include_directories(wsm-compositor PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )

    target_link_libraries(wsm-compositor PUBLIC
        wsm-proto
        wsm-platform
        d3d11
        dxgi
        dcomp
        user32
        imm32
    )
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(WSM_WAYLAND REQUIRED IMPORTED_TARGET
        wayland-client>=1.22 wayland-cursor xkbcommon)
    pkg_check_modules(WSM_XCB REQUIRED IMPORTED_TARGET
        xcb xcb-shm xcb-render xcb-randr xcb-xkb xkbcommon-x11)
    pkg_check_modules(WSM_PNG REQUIRED IMPORTED_TARGET libpng)
    pkg_check_modules(WSM_WAYLAND_PROTOCOLS REQUIRED wayland-protocols>=1.38)
    pkg_get_variable(WSM_WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
    pkg_get_variable(WSM_WAYLAND_SCANNER wayland-scanner wayland_scanner)
    if(NOT WSM_WAYLAND_SCANNER)
        find_program(WSM_WAYLAND_SCANNER wayland-scanner REQUIRED)
    endif()

    # The Wayland extensions the compositor speaks.
    set(WSM_PROTOCOL_DIR "${CMAKE_CURRENT_BINARY_DIR}/protocols")
    file(MAKE_DIRECTORY "${WSM_PROTOCOL_DIR}")
    set(WSM_PROTOCOLS
        stable/xdg-shell/xdg-shell
        stable/viewporter/viewporter
        stable/tablet/tablet-v2                                 # cursor-shape refers to it
        staging/cursor-shape/cursor-shape-v1
        staging/fractional-scale/fractional-scale-v1
        staging/xdg-activation/xdg-activation-v1
        staging/xdg-toplevel-icon/xdg-toplevel-icon-v1
        unstable/xdg-decoration/xdg-decoration-unstable-v1
        unstable/xdg-output/xdg-output-unstable-v1
        unstable/pointer-gestures/pointer-gestures-unstable-v1
    )
    set(WSM_PROTOCOL_SOURCES)
    set(WSM_PROTOCOL_CLIENT_HEADERS)
    foreach(protocol IN LISTS WSM_PROTOCOLS)
        get_filename_component(name "${protocol}" NAME)
        set(xml "${WSM_WAYLAND_PROTOCOLS_DIR}/${protocol}.xml")
        foreach(kind private-code client-header)
            if(kind STREQUAL "private-code")
                set(out "${WSM_PROTOCOL_DIR}/${name}.c")
                list(APPEND WSM_PROTOCOL_SOURCES "${out}")
            else()
                set(out "${WSM_PROTOCOL_DIR}/${name}-client-protocol.h")
                list(APPEND WSM_PROTOCOL_CLIENT_HEADERS "${out}")
            endif()
            add_custom_command(OUTPUT "${out}"
                COMMAND "${WSM_WAYLAND_SCANNER}" ${kind} "${xml}" "${out}"
                DEPENDS "${xml}" VERBATIM)
        endforeach()
    endforeach()

    add_library(wsm-wayland-protocols STATIC ${WSM_PROTOCOL_SOURCES} ${WSM_PROTOCOL_CLIENT_HEADERS})
    target_include_directories(wsm-wayland-protocols PUBLIC "${WSM_PROTOCOL_DIR}")
    target_link_libraries(wsm-wayland-protocols PUBLIC PkgConfig::WSM_WAYLAND)

    add_library(wsm-compositor STATIC
        src/keycodes.cpp
        src/linux/compositor.cpp
        src/linux/engine.cpp
        src/linux/frames.cpp
        src/linux/icon.cpp
        src/linux/keyboard.cpp
        src/linux/wayland_backend.cpp
        src/linux/x11_backend.cpp
        ../wsm-platform/linux/display.cpp
    )

    target_include_directories(wsm-compositor PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )

    target_link_libraries(wsm-compositor
        PUBLIC wsm-proto wsm-platform
        PRIVATE wsm-wayland-protocols PkgConfig::WSM_WAYLAND PkgConfig::WSM_XCB PkgConfig::WSM_PNG
    )
endif()
