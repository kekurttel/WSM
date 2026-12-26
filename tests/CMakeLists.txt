add_executable(wsm_core_tests wsm_core_tests.cpp)
target_link_libraries(wsm_core_tests PRIVATE
    wsm-core
    wsm-compositor
    wsm-services
    wsm-appman
)
add_test(NAME wsm_core_tests COMMAND wsm_core_tests)
set_tests_properties(wsm_core_tests PROPERTIES SKIP_RETURN_CODE 77)

if(WIN32)
    set(WSM_PASSWORD_SOURCE ../src/wsm-runtime/src/runtime_password.cpp)   # in wsm-appman on Linux
endif()
add_executable(wsm_app_sync_tests wsm_app_sync_tests.cpp ${WSM_PASSWORD_SOURCE})
target_link_libraries(wsm_app_sync_tests PRIVATE wsm-appman)
target_compile_definitions(wsm_app_sync_tests PRIVATE WSM_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/setup_assistant")
add_test(NAME wsm_app_sync_tests COMMAND wsm_app_sync_tests)

add_executable(wsm_qmp_input_tests wsm_qmp_input_tests.cpp)
add_executable(wsm_child_process_tests wsm_child_process_tests.cpp)
target_link_libraries(wsm_child_process_tests PRIVATE wsm-appman)
add_test(NAME wsm_child_process_tests COMMAND wsm_child_process_tests)
target_link_libraries(wsm_qmp_input_tests PRIVATE wsm-core)
add_test(NAME wsm_qmp_input_tests COMMAND wsm_qmp_input_tests)

add_executable(wsm_fullscreen_tests wsm_fullscreen_tests.cpp)
target_link_libraries(wsm_fullscreen_tests PRIVATE wsm-compositor)
add_test(NAME wsm_fullscreen_tests COMMAND wsm_fullscreen_tests)
set_tests_properties(wsm_fullscreen_tests PROPERTIES SKIP_RETURN_CODE 77)

add_executable(wsm_qmp_inheritance_tests wsm_qmp_inheritance_tests.cpp)
target_link_libraries(wsm_qmp_inheritance_tests PRIVATE wsm-core)
add_test(NAME wsm_qmp_inheritance_tests COMMAND wsm_qmp_inheritance_tests)

add_executable(wsm_runtime_storage_tests wsm_runtime_storage_tests.cpp)
target_link_libraries(wsm_runtime_storage_tests PRIVATE wsm-appman)
add_test(NAME wsm_runtime_storage_tests COMMAND wsm_runtime_storage_tests)

add_executable(wsm_macos27_tests wsm_macos27_tests.cpp)
target_include_directories(wsm_macos27_tests PRIVATE ../src/wsm-runtime/include)
target_link_libraries(wsm_macos27_tests PRIVATE wsm-platform)
add_test(NAME wsm_macos27_tests COMMAND wsm_macos27_tests)

if(WIN32)
    find_program(WSM_TEST_BASH NAMES bash PATHS "${PROJECT_SOURCE_DIR}/toolchains/msys64/usr/bin" NO_DEFAULT_PATH)
else()
    find_program(WSM_TEST_BASH NAMES bash REQUIRED)
endif()
if(WSM_TEST_BASH)
    add_executable(wsm_recovery_script_tests wsm_recovery_script_tests.cpp)
    target_link_libraries(wsm_recovery_script_tests PRIVATE wsm-appman)
    add_test(NAME wsm_recovery_script_tests COMMAND wsm_recovery_script_tests "${WSM_TEST_BASH}")
    add_test(NAME wsm_stage_installer_tests COMMAND "${WSM_TEST_BASH}"
        "${CMAKE_CURRENT_SOURCE_DIR}/wsm-stage-installer-tests.sh"
        "${PROJECT_SOURCE_DIR}/src/wsm-guest/provision/wsm-stage-installer.sh")
endif()

add_executable(wsm_graphics_fallback_tests wsm_graphics_fallback_tests.cpp)
target_include_directories(wsm_graphics_fallback_tests PRIVATE ../src/wsm-runtime/include)
target_link_libraries(wsm_graphics_fallback_tests PRIVATE wsm-platform)
add_test(NAME wsm_graphics_fallback_tests COMMAND wsm_graphics_fallback_tests)

add_executable(wsm_host_timezone_tests wsm_host_timezone_tests.cpp)
target_include_directories(wsm_host_timezone_tests PRIVATE ../src/wsm-runtime/include)
target_link_libraries(wsm_host_timezone_tests PRIVATE wsm-platform)
add_test(NAME wsm_host_timezone_tests COMMAND wsm_host_timezone_tests)

add_executable(wsm_host_keyboard_tests wsm_host_keyboard_tests.cpp)
target_include_directories(wsm_host_keyboard_tests PRIVATE ../src/wsm-runtime/include)
add_test(NAME wsm_host_keyboard_tests COMMAND wsm_host_keyboard_tests)

add_executable(wsm_service_port_tests wsm_service_port_tests.cpp)
target_include_directories(wsm_service_port_tests PRIVATE ../src/wsm-runtime/include)
target_link_libraries(wsm_service_port_tests PRIVATE wsm-platform)
add_test(NAME wsm_service_port_tests COMMAND wsm_service_port_tests)

add_executable(wsm_webdav_tests wsm_webdav_tests.cpp)
target_link_libraries(wsm_webdav_tests PRIVATE wsm-appman)
add_test(NAME wsm_webdav_tests COMMAND wsm_webdav_tests)

add_executable(wsm_event_log_tests wsm_event_log_tests.cpp)
target_link_libraries(wsm_event_log_tests PRIVATE wsm-core)
add_test(NAME wsm_event_log_tests COMMAND wsm_event_log_tests)

# The Linux host's own tests, one program each. Exit code 77 = skipped (a test that needs a nested
# display server, a private D-Bus or PipeWire where there is none).
if(NOT WIN32)
    find_package(PkgConfig REQUIRED)
    file(GLOB WSM_LINUX_TESTS CONFIGURE_DEPENDS wsm_linux_*.cpp)
    foreach(source ${WSM_LINUX_TESTS})
        get_filename_component(name "${source}" NAME_WE)
        add_executable(${name} "${source}")
        target_link_libraries(${name} PRIVATE wsm-appman)
        target_compile_definitions(${name} PRIVATE
            WSM_TEST_SOURCE_DIR="${PROJECT_SOURCE_DIR}" WSM_TEST_BIN_DIR="${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    endforeach()
    if(TARGET wsm_linux_daemon_tests)
        add_dependencies(wsm_linux_daemon_tests wsmd wsm)
    endif()
    if(TARGET wsm_linux_tray_tests)
        pkg_check_modules(WSM_DBUS REQUIRED IMPORTED_TARGET dbus-1)
        target_link_libraries(wsm_linux_tray_tests PRIVATE PkgConfig::WSM_DBUS)
    endif()
    # Needs WebKitGTK, as WsmManager does.
    if(TARGET wsm_linux_webview_tests AND NOT TARGET WsmManager)
        set_target_properties(wsm_linux_webview_tests PROPERTIES EXCLUDE_FROM_ALL ON)
        set_tests_properties(wsm_linux_webview_tests PROPERTIES DISABLED ON)
    elseif(TARGET wsm_linux_webview_tests)
        pkg_check_modules(WSM_WEBKIT REQUIRED IMPORTED_TARGET webkitgtk-6.0 gtk4)
        target_link_libraries(wsm_linux_webview_tests PRIVATE PkgConfig::WSM_WEBKIT)
    endif()
endif()
