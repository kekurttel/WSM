# The platform layer: interfaces in include/wsm/platform, the Linux host's code in linux/.
# On Windows only the header-only parts are used; each module keeps its Win32 code beside the
# Linux code, behind _WIN32.
if(WIN32)
    add_library(wsm-platform INTERFACE)
    target_include_directories(wsm-platform INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(wsm-platform INTERFACE ws2_32)
    add_library(wsm-platform-desktop INTERFACE)
    target_link_libraries(wsm-platform-desktop INTERFACE wsm-platform)
    return()
endif()

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)

# What every WSM program needs, on libc alone.
add_library(wsm-platform STATIC
    linux/dirs.cpp
    linux/hypervisor.cpp
    linux/process.cpp
    linux/system.cpp
)
target_include_directories(wsm-platform PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(wsm-platform PUBLIC Threads::Threads ${CMAKE_DL_LIBS})

# Desktop dialogs, the tray, the keyring and HTTPS, each on its own system library.
pkg_check_modules(WSM_DBUS REQUIRED IMPORTED_TARGET dbus-1)
pkg_check_modules(WSM_SECRET REQUIRED IMPORTED_TARGET libsecret-1)
pkg_check_modules(WSM_CURL REQUIRED IMPORTED_TARGET libcurl)
pkg_check_modules(WSM_CRYPTO REQUIRED IMPORTED_TARGET libcrypto)
file(GLOB WSM_DESKTOP_SOURCES CONFIGURE_DEPENDS linux/desktop/*.cpp)
if(WSM_DESKTOP_SOURCES)
    add_library(wsm-platform-desktop STATIC ${WSM_DESKTOP_SOURCES})
    target_link_libraries(wsm-platform-desktop
        PUBLIC wsm-platform
        PRIVATE PkgConfig::WSM_DBUS PkgConfig::WSM_SECRET PkgConfig::WSM_CURL PkgConfig::WSM_CRYPTO)
endif()
