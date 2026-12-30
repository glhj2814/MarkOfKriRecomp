# Vulkan presenter library (mok_vk): volk + Vulkan-Headers + VMA via FetchContent (pinned tags), presentation
# shaders (ps2xRuntime/shaders/present/*.hlsl) compiled to SPIR-V with DXC at build time and embedded as C arrays
# (MokShaders.cmake, generated header mok_present_spirv.h). No Vulkan SDK needed.
#
# Usage (game or sandbox):
#   include(<ps2xRuntime>/src/lib/vk/MokVulkan.cmake)
#   mok_add_vulkan_library(mok_vk)                 # static library target (+ mok_vk_spirv shader target)
#   target_link_libraries(<exe> PRIVATE mok_vk)
#
# DXC: the Windows SDK dxc.exe has NO SPIR-V codegen. Lookup (MokShaders.cmake): -DMOK_DXC=<path>, $ENV{MOK_DXC},
# the Vulkan SDK, dxc on PATH, a copy already extracted by the vk sandbox build, else the official
# Microsoft.Direct3D.DXC NuGet package is downloaded once into <build>/_mok_dxc (SHA-256 checked).
include_guard(GLOBAL)
include(FetchContent)

set(MOK_VK_DIR "${CMAKE_CURRENT_LIST_DIR}")
get_filename_component(MOK_VK_RUNTIME_DIR "${MOK_VK_DIR}/../../.." ABSOLUTE) # ps2xRuntime
include("${MOK_VK_DIR}/MokShaders.cmake")

FetchContent_Declare(mok_vulkan_headers
    GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
    GIT_TAG vulkan-sdk-1.4.304.0
    GIT_SHALLOW TRUE
    SOURCE_SUBDIR mok_headers_only) # no CMakeLists there: populated, never add_subdirectory'd
FetchContent_Declare(mok_volk
    GIT_REPOSITORY https://github.com/zeux/volk.git
    GIT_TAG vulkan-sdk-1.4.304.0
    GIT_SHALLOW TRUE
    SOURCE_SUBDIR mok_headers_only) # no CMakeLists there: populated, never add_subdirectory'd
FetchContent_Declare(mok_vma
    GIT_REPOSITORY https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator.git
    GIT_TAG v3.2.1
    GIT_SHALLOW TRUE
    SOURCE_SUBDIR mok_headers_only) # no CMakeLists there: populated, never add_subdirectory'd
FetchContent_MakeAvailable(mok_vulkan_headers mok_volk mok_vma)

function(mok_add_vulkan_library target)
    # A SPIR-V capable dxc the vk sandbox already extracted saves the NuGet download.
    if(NOT MOK_DXC AND NOT DEFINED ENV{MOK_DXC})
        get_filename_component(_mok_sandbox_dxc
            "${MOK_VK_RUNTIME_DIR}/../../../tools/vk_sandbox/build/present_spv/_mok_dxc/dxc_nuget/build/native/bin/x64/dxc.exe" ABSOLUTE)
        if(EXISTS "${_mok_sandbox_dxc}")
            set(MOK_DXC "${_mok_sandbox_dxc}")
        endif()
    endif()
    set(spirv_dir "${CMAKE_BINARY_DIR}/${target}_spirv")
    mok_add_present_shaders(TARGET ${target}_spirv
                            SOURCE_DIR "${MOK_VK_RUNTIME_DIR}/shaders/present"
                            OUT_DIR "${spirv_dir}")
    add_library(${target} STATIC
        "${MOK_VK_DIR}/vk_common.h"
        "${MOK_VK_DIR}/vk_context.cpp" "${MOK_VK_DIR}/vk_context.h"
        "${MOK_VK_DIR}/vk_shared_device.cpp" "${MOK_VK_DIR}/vk_shared_device.h"
        "${MOK_VK_DIR}/vk_swapchain.cpp" "${MOK_VK_DIR}/vk_swapchain.h"
        "${MOK_VK_DIR}/vk_pipeline_cache.cpp" "${MOK_VK_DIR}/vk_pipeline_cache.h"
        "${MOK_VK_DIR}/vk_d3d11_import.cpp" "${MOK_VK_DIR}/vk_d3d11_import.h"
        "${MOK_VK_DIR}/vk_passes.cpp" "${MOK_VK_DIR}/vk_passes.h"
        "${MOK_VK_DIR}/vk_presenter.cpp" "${MOK_VK_DIR}/vk_presenter.h"
        "${MOK_VK_DIR}/vk_child_window.cpp" "${MOK_VK_DIR}/vk_child_window.h"
        "${MOK_VK_DIR}/fg/vk_frame_gen.cpp" "${MOK_VK_DIR}/fg/vk_frame_gen.h"
        "${MOK_VK_DIR}/fg/ffx_backend.cpp" "${MOK_VK_DIR}/fg/ffx_opticalflow.cpp"
        "${MOK_VK_DIR}/fg/ffx_interpolation.cpp" "${MOK_VK_DIR}/fg/ffx_shaders.cpp" "${MOK_VK_DIR}/fg/ffx_shared.cpp"
        "${MOK_VK_DIR}/vk_vma_volk_impl.cpp"
        "${MOK_VK_RUNTIME_DIR}/shaders/present/present_push.h")
    add_dependencies(${target} ${target}_spirv)
    # All private: a user of the library must not get new include folders or flags on its command line (that would
    # recompile every file of ps2_runtime). Include "vk/..." by path, or add MOK_VK_DIR yourself (the sandbox does).
    target_include_directories(${target}
        PRIVATE "${MOK_VK_DIR}" "${MOK_VK_RUNTIME_DIR}/include"
                "${MOK_VK_RUNTIME_DIR}/third_party/fidelityfx" "${MOK_VK_RUNTIME_DIR}/third_party/fidelityfx/sdk/include"
                "${MOK_VK_RUNTIME_DIR}/third_party/fidelityfx/sdk/src/shared" "${MOK_VK_RUNTIME_DIR}/third_party/fidelityfx/sdk/src/components" "${MOK_VK_RUNTIME_DIR}/third_party/fidelityfx/sdk/src/backends/shared"
                "${mok_vulkan_headers_SOURCE_DIR}/include" "${mok_volk_SOURCE_DIR}" "${mok_vma_SOURCE_DIR}/include"
                "${spirv_dir}" "${MOK_VK_RUNTIME_DIR}/shaders/present" "${MOK_VK_RUNTIME_DIR}/third_party/smaa")
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS VK_NO_PROTOTYPES VK_USE_PLATFORM_WIN32_KHR NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_features(${target} PRIVATE cxx_std_17)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W3 /utf-8)
    endif()
endfunction()
