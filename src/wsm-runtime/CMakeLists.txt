add_library(wsm-appman STATIC
    src/app_registry.cpp
    src/guest_bridge.cpp
    src/shell_integration.cpp
    src/provisioner.cpp
    src/runtime_host.cpp
    src/window_streamer.cpp
    src/setup_assistant.cpp
    src/runtime_storage.cpp
    src/app_installer.cpp
    src/webdav_server.cpp
    src/updater.cpp
    src/macos27_build.cpp
)
target_include_directories(wsm-appman PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(wsm-appman PUBLIC
    wsm-core
    wsm-compositor
    wsm-services
)
if(WIN32)
    target_link_libraries(wsm-appman PUBLIC ws2_32 ole32 shell32 advapi32 psapi winhttp bcrypt)
else()
    # linux/<name>.cpp: the Linux side of a source above. wsmd_*, wsm_manager_* belong to programs.
    file(GLOB WSM_RUNTIME_LINUX CONFIGURE_DEPENDS src/linux/*.cpp)
    list(FILTER WSM_RUNTIME_LINUX EXCLUDE REGEX "/(wsmd|wsm_manager|wsm_cli|wsm_app_launcher)[^/]*$")
    target_sources(wsm-appman PRIVATE ${WSM_RUNTIME_LINUX} src/runtime_password.cpp)
    find_package(PkgConfig REQUIRED)
    find_package(PNG REQUIRED)
    find_package(ZLIB REQUIRED)
    target_link_libraries(wsm-appman PUBLIC wsm-platform-desktop PRIVATE PNG::PNG ZLIB::ZLIB)
endif()

add_executable(wsm src/wsm_cli.cpp)
target_link_libraries(wsm PRIVATE
    wsm-core
    wsm-compositor
    wsm-services
    wsm-appman
)

add_executable(wsmd src/wsmd.cpp)
target_link_libraries(wsmd PRIVATE
    wsm-core
    wsm-compositor
    wsm-services
    wsm-appman
)

if(WIN32)
target_link_libraries(wsmd PRIVATE ws2_32 dbghelp)

add_executable(WsmManager WIN32 src/wsm_manager_launcher.cpp src/runtime_password.cpp)
target_include_directories(WsmManager PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
set(WSM_WEBVIEW2_DIR "${PROJECT_SOURCE_DIR}/third_party/webview2" CACHE PATH "Extracted Microsoft.Web.WebView2 SDK")
target_include_directories(WsmManager PRIVATE
    "${WSM_WEBVIEW2_DIR}/build/native/include"
)
target_link_libraries(WsmManager PRIVATE
    wsm-core
    "${WSM_WEBVIEW2_DIR}/build/native/x64/WebView2LoaderStatic.lib"
    dwmapi
    ole32
    ws2_32
    shell32
    advapi32
)

# Target of every Mac app's Start menu / Desktop shortcut (GUI subsystem: no console flash).
add_executable(wsmlaunch WIN32 src/wsm_app_launcher.cpp)
target_include_directories(wsmlaunch PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(wsmlaunch PRIVATE ws2_32 shell32)

# App icon: compiled with rc.exe directly (the Ninja RC rule passes "-I dir", which this rc rejects).
set(WSM_RES "${CMAKE_CURRENT_BINARY_DIR}/wsm.res")
add_custom_command(OUTPUT "${WSM_RES}"
    COMMAND "${CMAKE_RC_COMPILER}" /nologo /fo "${WSM_RES}" "${CMAKE_CURRENT_SOURCE_DIR}/wsm.rc"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/wsm.rc" "${CMAKE_SOURCE_DIR}/assets/brand/wsm.ico"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
add_custom_target(wsm_icon_res DEPENDS "${WSM_RES}")
foreach(t wsm wsmd WsmManager wsmlaunch)
    add_dependencies(${t} wsm_icon_res)
    target_link_options(${t} PRIVATE "${WSM_RES}")
endforeach()
else()
    file(GLOB WSMD_LINUX CONFIGURE_DEPENDS src/linux/wsmd*.cpp)
    file(GLOB WSM_CLI_LINUX CONFIGURE_DEPENDS src/linux/wsm_cli*.cpp)
    file(GLOB WSM_LAUNCH_LINUX CONFIGURE_DEPENDS src/linux/wsm_app_launcher*.cpp)
    target_sources(wsmd PRIVATE ${WSMD_LINUX})
    target_sources(wsm PRIVATE ${WSM_CLI_LINUX})

    # Exec= of every Mac app's .desktop file.
    add_executable(wsmlaunch src/wsm_app_launcher.cpp ${WSM_LAUNCH_LINUX})
    target_include_directories(wsmlaunch PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(wsmlaunch PRIVATE wsm-appman)

    # The manager's window needs GTK 4 and WebKitGTK 6; everything else works without them.
    option(WSM_BUILD_MANAGER "Build WsmManager (GTK 4 + webkitgtk-6.0)" ON)
    file(GLOB WSM_MANAGER_LINUX CONFIGURE_DEPENDS src/linux/wsm_manager*.cpp ../wsm-platform/linux/webview.cpp)
    if(WSM_BUILD_MANAGER AND WSM_MANAGER_LINUX)
        pkg_check_modules(WSM_WEBKIT REQUIRED IMPORTED_TARGET webkitgtk-6.0 gtk4)
        add_executable(WsmManager ${WSM_MANAGER_LINUX})
        target_link_libraries(WsmManager PRIVATE wsm-appman PkgConfig::WSM_WEBKIT)
    endif()
endif()
