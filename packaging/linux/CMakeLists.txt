# Install rules and packages of the Linux host.
include(GNUInstallDirs)

set(WSM_APP_ID io.github.mxhm11cr.WSM)
set(WSM_SOURCE "${PROJECT_SOURCE_DIR}")
# The release number lives in version.hpp; project(VERSION) isn't it.
file(STRINGS "${WSM_SOURCE}/src/wsm-runtime/include/wsm/version.hpp" version_line REGEX "kWsmVersion = ")
string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" WSM_RELEASE "${version_line}")

install(TARGETS wsm wsmd wsmlaunch RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
if(TARGET WsmManager)
    install(TARGETS WsmManager RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(FILES ${WSM_APP_ID}.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    install(FILES ${WSM_APP_ID}.metainfo.xml DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo)
    foreach(size 16 24 32 48 64 128 256)
        install(FILES "${WSM_SOURCE}/assets/brand/wsm-${size}.png"
            DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/${size}x${size}/apps
            RENAME ${WSM_APP_ID}.png)
    endforeach()
    install(DIRECTORY "${WSM_SOURCE}/src/wsm-manager/" DESTINATION ${CMAKE_INSTALL_DATADIR}/wsm/ui)
endif()

# Guest scripts run inside macOS; the ones run directly stay executable.
install(DIRECTORY "${WSM_SOURCE}/src/wsm-guest" DESTINATION ${CMAKE_INSTALL_DATADIR}/wsm/src
    USE_SOURCE_PERMISSIONS)

install(FILES 70-wsm-usb.rules DESTINATION lib/udev/rules.d)
install(FILES "${WSM_SOURCE}/LICENSE" "${WSM_SOURCE}/NOTICE" "${WSM_SOURCE}/THIRD_PARTY_NOTICES.md"
    DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/wsm)
install(DIRECTORY "${WSM_SOURCE}/LICENSES/" DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/wsm/LICENSES)

# ExecStart= is absolute, so the unit is written when the prefix is known: at install time.
install(CODE "
    get_filename_component(prefix \"\${CMAKE_INSTALL_PREFIX}\" ABSOLUTE)  # --prefix may be relative
    set(WSM_BINDIR \"\${prefix}/${CMAKE_INSTALL_BINDIR}\")
    configure_file(\"${CMAKE_CURRENT_SOURCE_DIR}/wsm.service.in\" \"${CMAKE_CURRENT_BINARY_DIR}/wsm.service\" @ONLY)
    file(INSTALL \"${CMAKE_CURRENT_BINARY_DIR}/wsm.service\" DESTINATION \"\${CMAKE_INSTALL_PREFIX}/lib/systemd/user\")
")

set(CPACK_PACKAGE_NAME wsm)
set(CPACK_PACKAGE_VERSION "${WSM_RELEASE}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Mac apps in their own windows on Linux")
set(CPACK_PACKAGE_CONTACT "https://github.com/mxhm11cr/WSM/issues")
set(CPACK_PACKAGING_INSTALL_PREFIX /usr)
set(CPACK_STRIP_FILES ON)

# Listed by hand, from the NEEDED entries of the four programs and the tools they start.
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
# Without dpkg on the building PC CPack would guess i386. Linux WSM is x86-64 only.
set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE amd64)
set(CPACK_DEBIAN_PACKAGE_SECTION utils)
set(CPACK_DEBIAN_PACKAGE_DEPENDS "libc6, libstdc++6, libgcc-s1, libglib2.0-0t64, libgtk-4-1, libwebkitgtk-6.0-4, libjavascriptcoregtk-6.0-1, libsoup-3.0-0, libpipewire-0.3-0t64, libsecret-1-0, libcurl4t64, libssl3t64, libdbus-1-3, libpng16-16t64, zlib1g, libvulkan1, libwayland-client0, libwayland-cursor0, libxkbcommon0, libxkbcommon-x11-0, libxcb1, libxcb-randr0, libxcb-render0, libxcb-shm0, libxcb-xfixes0, libxcb-xkb1, openssh-client, 7zip | p7zip-full, tar")
set(CPACK_DEBIAN_PACKAGE_RECOMMENDS "libarchive-tools, zenity, xdg-utils")

set(CPACK_RPM_FILE_NAME RPM-DEFAULT)
set(CPACK_RPM_PACKAGE_LICENSE "Apache-2.0")
set(CPACK_RPM_PACKAGE_AUTOREQ ON)   # rpmbuild reads the libraries from the programs
set(CPACK_RPM_PACKAGE_REQUIRES "openssh-clients, 7zip, tar")
set(CPACK_RPM_PACKAGE_SUGGESTS "bsdtar, zenity, xdg-utils")
# Folders the system owns already.
set(CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION
    /usr/lib/udev /usr/lib/udev/rules.d /usr/lib/systemd /usr/lib/systemd/user
    /usr/share/applications /usr/share/metainfo /usr/share/licenses /usr/share/icons /usr/share/icons/hicolor)
foreach(size 16 24 32 48 64 128 256)
    list(APPEND CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION
        /usr/share/icons/hicolor/${size}x${size} /usr/share/icons/hicolor/${size}x${size}/apps)
endforeach()
include(CPack)
