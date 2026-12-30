# Created by ktiays on 2026/10/4.
# Copyright (c) 2026 ktiays. All rights reserved.

# Concrete Vulkan resource execution, independent of scene models and Core scheduling.
# Android supplies Vulkan headers and the loader; Linux finds them below. Host contract tests supply headers and
# instrumented Vulkan entry points without requiring a driver.
add_library(IPRVulkanResources STATIC
    "${CMAKE_CURRENT_LIST_DIR}/FrameCommands.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/ShaderModule.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/Texture.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/TextureFramebuffer.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/TextureStorage.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/TextureSampling.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/TextureUploadStorage.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/DeviceMemory.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/MappedBuffer.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/Surface.cpp"
)
get_filename_component(IPR_VULKAN_PLATFORM_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
target_include_directories(IPRVulkanResources PUBLIC "${IPR_VULKAN_PLATFORM_ROOT}")
target_compile_features(IPRVulkanResources PUBLIC cxx_std_20)
target_compile_definitions(IPRVulkanResources PRIVATE $<$<CONFIG:Debug>:IPR_DEBUG=1>)
set_target_properties(IPRVulkanResources PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_EXTENSIONS OFF)
if(ANDROID)
    target_link_libraries(IPRVulkanResources PUBLIC vulkan)
elseif(IPR_VULKAN_WAYLAND)
    # The loader every distribution installs, and its headers: the system's, or the release pinned here
    # where only the loader is installed. IPR_VULKAN_HEADERS selects others.
    find_library(IPR_VULKAN_LOADER NAMES vulkan REQUIRED)
    find_path(IPR_VULKAN_HEADERS NAMES vulkan/vulkan.h HINTS "$ENV{VULKAN_SDK}/include"
        DOC "Directory containing the vulkan and vk_video headers")
    if(NOT IPR_VULKAN_HEADERS)
        include(FetchContent)
        FetchContent_Declare(IPRVulkanHeaders
            URL https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v1.4.370.tar.gz
            URL_HASH SHA256=7d26bdd22ada1173c8c537d6bea68e31a2bad9a019419d4572f24a1614d98e87
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
            # Only the headers are used: no subdirectory is configured.
            SOURCE_SUBDIR none
        )
        FetchContent_MakeAvailable(IPRVulkanHeaders)
        set(IPR_VULKAN_INCLUDE_DIR "${iprvulkanheaders_SOURCE_DIR}/include")
    else()
        set(IPR_VULKAN_INCLUDE_DIR "${IPR_VULKAN_HEADERS}")
    endif()
    target_include_directories(IPRVulkanResources SYSTEM PUBLIC "${IPR_VULKAN_INCLUDE_DIR}")
    target_link_libraries(IPRVulkanResources PUBLIC "${IPR_VULKAN_LOADER}")
endif()
