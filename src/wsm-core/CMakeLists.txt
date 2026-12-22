add_library(wsm-core STATIC
    src/host_probe.cpp
    src/event_log.cpp
    src/vm_manager.cpp
    src/qmp_unix.cpp
)

target_include_directories(wsm-core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(wsm-core PUBLIC
    wsm-proto
    wsm-platform
)

if(WIN32)
    target_link_libraries(wsm-core PUBLIC dxgi ws2_32)
else()
    target_sources(wsm-core PRIVATE src/linux/host_probe.cpp)
    # Headers only: libvulkan.so.1 is loaded at run time, so WSM starts on a PC without it.
    find_path(WSM_VULKAN_INCLUDE vulkan/vulkan.h REQUIRED)
    target_include_directories(wsm-core PRIVATE "${WSM_VULKAN_INCLUDE}")
endif()
