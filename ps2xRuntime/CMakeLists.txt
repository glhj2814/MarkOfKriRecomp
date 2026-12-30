cmake_minimum_required(VERSION 3.20)

project(PS2Runtime VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The installer's exe: no game code inside; it loads mok_game.dll, which is compiled on the player's PC (installer/DESIGN.md).
option(MOK_GAME_MODULE "Build ps2EntryRunner without game code; it loads mok_game.dll at start" OFF)
if(MOK_GAME_MODULE)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../native/runtime/mark_of_kri" OR
       EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/lib/vu/ps2_vu1_blocks_generated.inc")
        message(FATAL_ERROR "MOK_GAME_MODULE: this tree contains code made from the game. Use a clean copy (prep.py export).")
    endif()
    set(MARK_OF_KRI_DEV_TREE OFF CACHE BOOL "" FORCE)
    set(MARK_OF_KRI_FULL_GENERATED_TABLE OFF CACHE BOOL "" FORCE)
endif()

option(PS2X_ENABLE_RUNNER_UNITY_BUILD "Build ps2EntryRunner with CMake unity build" ON)
set(PS2X_RUNNER_UNITY_BUILD_BATCH_SIZE 32 CACHE STRING "Unity build batch size for ps2EntryRunner")
option(PS2X_ENABLE_RUNNER_PCH "Precompile the heavy runtime headers for ps2EntryRunner" ON)
option(PS2X_ENABLE_SCCACHE "Use sccache as compiler launcher when available" ON)

option(PS2X_ENABLE_RUNTIME_LOGS "Enable PS2 runtime logs" ON)
option(PS2X_ENABLE_AGRESSIVE_LOGS "Enable very verbose/agressive PS2 runtime logs" ON)
option(PS2X_ENABLE_IOP_RPC_TRACE "Log unhandled IOP/SIF RPC trace suggestions" ON)
option(PS2X_STRICT_RETURN_DIAGNOSTICS "Route generated JR $ra returns through runtime branch diagnostics" OFF)
option(PS2X_SHOW_WINDOWS_CONSOLE "Show a console window for ps2EntryRunner on Windows release builds" ON)
option(PS2X_ENABLE_DEBUG_UI "Build the desktop runtime debug UI" ON)

# Mark of Kri game code. It is generated from the player's own disc by tools/byog/byog.py and never committed.
# The original development tree keeps an older layout beside the repository; it is used when present.
set(MARK_OF_KRI_NATIVE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../native/runtime/mark_of_kri")
set(MARK_OF_KRI_HAS_DEV_TREE OFF)
if(EXISTS "${MARK_OF_KRI_NATIVE_DIR}/mark_of_kri_registration.cpp")
    set(MARK_OF_KRI_HAS_DEV_TREE ON)
endif()
option(MARK_OF_KRI_DEV_TREE "Use the development tree's native/ folder instead of the byog.py output" ${MARK_OF_KRI_HAS_DEV_TREE})
if(MARK_OF_KRI_DEV_TREE)
    set(MARK_OF_KRI_FULL_TABLE_DEFAULT OFF)
    set(MARK_OF_KRI_FULL_TABLE_DEFAULT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../native/generated/full_table_candidate")
else()
    set(MARK_OF_KRI_FULL_TABLE_DEFAULT ON)
    get_filename_component(MARK_OF_KRI_FULL_TABLE_DEFAULT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../generated/mark_of_kri" ABSOLUTE)
endif()
option(MARK_OF_KRI_FULL_GENERATED_TABLE "Link the generated game code into ps2EntryRunner" ${MARK_OF_KRI_FULL_TABLE_DEFAULT})
set(MARK_OF_KRI_FULL_TABLE_DIR "${MARK_OF_KRI_FULL_TABLE_DEFAULT_DIR}" CACHE PATH "Folder with the generated game code (sources.cmake)")

# Checked here, before any dependency is downloaded.
if(MARK_OF_KRI_FULL_GENERATED_TABLE AND NOT EXISTS "${MARK_OF_KRI_FULL_TABLE_DIR}/sources.cmake")
    message(FATAL_ERROR
        "The Mark of Kri game code has not been generated yet.\n"
        "This repository contains no game code; you make it once from your own disc image:\n"
        "    python tools/byog/byog.py \"path/to/Mark of Kri, The (USA).iso\"\n"
        "Then run this CMake command again. See BUILDING.md.\n"
        "(Looked for ${MARK_OF_KRI_FULL_TABLE_DIR}/sources.cmake. To build only the tools and tests, "
        "without the game, add -DMARK_OF_KRI_FULL_GENERATED_TABLE=OFF.)")
endif()

if(PS2X_ENABLE_SCCACHE)
    find_program(PS2X_SCCACHE_PROGRAM sccache)

    if(PS2X_SCCACHE_PROGRAM)
        if(CMAKE_C_COMPILER)
            set(CMAKE_C_COMPILER_LAUNCHER "${PS2X_SCCACHE_PROGRAM}")
        endif()

        set(CMAKE_CXX_COMPILER_LAUNCHER "${PS2X_SCCACHE_PROGRAM}")
        message(STATUS "Using sccache: ${PS2X_SCCACHE_PROGRAM}")
    else()
        message(STATUS "sccache not found; continuing without compiler launcher")
    endif()
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/ReleaseMode.cmake")

set(PS2X_IS_VITA OFF)

if((CMAKE_C_COMPILER MATCHES "arm-vita-eabi") OR
    (CMAKE_CXX_COMPILER MATCHES "arm-vita-eabi"))
    set(PS2X_IS_VITA ON)
endif()

set(PS2X_IS_ANDROID OFF)

if(ANDROID)
    set(PS2X_IS_ANDROID ON)
endif()

option(PS2X_VITA_CREATE_PACKAGE "Create Vita eboot/vpk targets" ON)
set(PS2X_VITA_APP_NAME "PS2 Retro X" CACHE STRING "Display name for the Vita bubble")
set(PS2X_VITA_TITLEID "RANJ00001" CACHE STRING "9-character Vita title id")
set(PS2X_VITA_VERSION "01.00" CACHE STRING "Vita app version")
set(PS2X_DEFAULT_BOOT_ELF "" CACHE STRING "Guest ELF path passed directly to main() when argv is unavailable")

if(PS2X_IS_VITA)
    if(NOT DEFINED ENV{VITASDK})
        message(FATAL_ERROR "VITASDK is not defined. Configure inside the VitaSDK environment or pass the Vita toolchain file.")
    endif()

    set(PS2X_VITASDK "$ENV{VITASDK}")

    if(NOT EXISTS "${PS2X_VITASDK}/share/vita.cmake")
        message(FATAL_ERROR "Could not find vita.cmake under ${PS2X_VITASDK}/share.")
    endif()

    include("${PS2X_VITASDK}/share/vita.cmake" REQUIRED)
else()
    include(FetchContent)
    set(FETCHCONTENT_QUIET FALSE)
    set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(BUILD_GAMES OFF CACHE BOOL "" FORCE)

    if(PS2X_IS_ANDROID)
        set(PLATFORM "Android" CACHE STRING "" FORCE)
    endif()

    FetchContent_Declare(
        raylib
        GIT_REPOSITORY "https://github.com/raysan5/raylib.git"
        GIT_TAG "5.5" # we will migrate to 4.2.0 later, trust me it will be better
        GIT_PROGRESS TRUE
    )
    FetchContent_MakeAvailable(raylib)

    if(PS2X_ENABLE_DEBUG_UI AND NOT PS2X_IS_ANDROID)
        FetchContent_Declare(
            imgui
            GIT_REPOSITORY https://github.com/ocornut/imgui.git
            GIT_TAG "v1.92.7-docking"
            GIT_SHALLOW TRUE
        )
        FetchContent_GetProperties(imgui)

        if(NOT imgui_POPULATED)
            FetchContent_Populate(imgui)
        endif()

        set(PS2X_IMGUI_SOURCE_DIR "${imgui_SOURCE_DIR}")

        add_library(imgui STATIC
            "${PS2X_IMGUI_SOURCE_DIR}/imgui.cpp"
            "${PS2X_IMGUI_SOURCE_DIR}/imgui_draw.cpp"
            "${PS2X_IMGUI_SOURCE_DIR}/imgui_tables.cpp"
            "${PS2X_IMGUI_SOURCE_DIR}/imgui_widgets.cpp"
            "${PS2X_IMGUI_SOURCE_DIR}/imgui_demo.cpp"
        )
        target_include_directories(imgui PUBLIC "${PS2X_IMGUI_SOURCE_DIR}")

        FetchContent_Declare(
            rlImGui
            GIT_REPOSITORY https://github.com/raylib-extras/rlImGui.git
            GIT_TAG "Raylib_5_5"
            GIT_SHALLOW TRUE
        )
        FetchContent_GetProperties(rlImGui)

        if(NOT rlimgui_POPULATED)
            FetchContent_Populate(rlImGui)
        endif()

        set(PS2X_RLIMGUI_SOURCE_DIR "${rlimgui_SOURCE_DIR}")

# MARK OF KRI — raylib/Win32 symbol collision correction
function(mark_of_kri_rename_exact file_path old_text new_text expected_count)
    if(NOT EXISTS "${file_path}")
        message(FATAL_ERROR "Mark of Kri symbol patch: missing file: ${file_path}")
    endif()

    file(READ "${file_path}" file_content)

    set(old_count 0)
    set(search_content "${file_content}")
    string(LENGTH "${old_text}" old_length)
    while(TRUE)
        string(FIND "${search_content}" "${old_text}" found_at)
        if(found_at EQUAL -1)
            break()
        endif()
        math(EXPR old_count "${old_count} + 1")
        math(EXPR next_at "${found_at} + ${old_length}")
        string(SUBSTRING "${search_content}" ${next_at} -1 search_content)
    endwhile()

    set(new_count 0)
    set(search_content "${file_content}")
    string(LENGTH "${new_text}" new_length)
    while(TRUE)
        string(FIND "${search_content}" "${new_text}" found_at)
        if(found_at EQUAL -1)
            break()
        endif()
        math(EXPR new_count "${new_count} + 1")
        math(EXPR next_at "${found_at} + ${new_length}")
        string(SUBSTRING "${search_content}" ${next_at} -1 search_content)
    endwhile()

    if(old_count EQUAL expected_count AND new_count EQUAL 0)
        string(REPLACE "${old_text}" "${new_text}" file_content "${file_content}")
        file(WRITE "${file_path}" "${file_content}")
    elseif(old_count EQUAL 0 AND new_count EQUAL expected_count)
        message(STATUS "Mark of Kri rename already applied: ${file_path}")
    else()
        message(FATAL_ERROR
            "Mark of Kri rename count mismatch in ${file_path}: "
            "old=${old_count}, new=${new_count}, expected=${expected_count}")
    endif()
endfunction()

mark_of_kri_rename_exact(
    "${raylib_SOURCE_DIR}/src/raylib.h"
    "RLAPI void CloseWindow(void);"
    "RLAPI void raylib_CloseWindow(void);"
    1
)
mark_of_kri_rename_exact(
    "${raylib_SOURCE_DIR}/src/raylib.h"
    "RLAPI void ShowCursor(void);"
    "RLAPI void raylib_ShowCursor(void);"
    1
)
mark_of_kri_rename_exact(
    "${raylib_SOURCE_DIR}/src/rcore.c"
    "void CloseWindow(void)"
    "void raylib_CloseWindow(void)"
    1
)
mark_of_kri_rename_exact(
    "${raylib_SOURCE_DIR}/src/platforms/rcore_desktop_glfw.c"
    "void ShowCursor(void)"
    "void raylib_ShowCursor(void)"
    1
)
if(WIN32)
    # DirectInput only when a controller needs it: cmake/mok_other_controllers.h says why.
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake/mok_other_controllers.h" "${raylib_SOURCE_DIR}/src/external/glfw/src/mok_other_controllers.h" COPYONLY)
    mark_of_kri_rename_exact(
        "${raylib_SOURCE_DIR}/src/external/glfw/src/win32_joystick.c"
        "// Checks whether the specified device supports XInput"
        "#include \"mok_other_controllers.h\" // Mark of Kri port\n\n// Whether the specified device supports XInput"
        1
    )
    mark_of_kri_rename_exact(
        "${raylib_SOURCE_DIR}/src/external/glfw/src/win32_joystick.c"
        "if (FAILED(IDirectInput8_EnumDevices("
        "if (mokOtherControllers() && FAILED(IDirectInput8_EnumDevices("
        1
    )
endif()
mark_of_kri_rename_exact(
    "${PS2X_RLIMGUI_SOURCE_DIR}/rlImGui.cpp"
    "                    ShowCursor();"
    "                    raylib_ShowCursor();"
    1
)

        add_library(rlImGui STATIC
            "${PS2X_RLIMGUI_SOURCE_DIR}/rlImGui.cpp"
        )
        target_include_directories(rlImGui PUBLIC "${PS2X_RLIMGUI_SOURCE_DIR}")
        target_link_libraries(rlImGui PUBLIC raylib imgui)
    endif()
endif()

add_library(ps2_host_backend INTERFACE)

set(PS2X_DEFAULT_BOOT_ELF_DEFINE "")

if(PS2X_DEFAULT_BOOT_ELF)
    set(PS2X_DEFAULT_BOOT_ELF_DEFINE "${PS2X_DEFAULT_BOOT_ELF}")
    string(REPLACE "\\" "\\\\" PS2X_DEFAULT_BOOT_ELF_DEFINE "${PS2X_DEFAULT_BOOT_ELF_DEFINE}")
    string(REPLACE "\"" "\\\"" PS2X_DEFAULT_BOOT_ELF_DEFINE "${PS2X_DEFAULT_BOOT_ELF_DEFINE}")
endif()

if(PS2X_IS_VITA)
    set(PS2X_VITA_PREFIX "${PS2X_VITASDK}/arm-vita-eabi")
    set(PS2X_VITA_EXTRA_INCLUDE_DIRS "" CACHE STRING "Extra include directories for Vita host dependencies")
    set(PS2X_VITA_LIBRARY_DIR "${PS2X_VITA_PREFIX}/lib")
    set(PS2X_VITA_REQUIRED_LIBRARY_NAMES
        raylib
        SDL2
        OpenSLES
        taihen_stub
        SceAppMgr_stub
        SceCtrl_stub
        SceGxm_stub
        SceCommonDialog_stub
        SceLibKernel_stub
        SceAudio_stub
        SceTouch_stub
        SceHid_stub
        SceMotion_stub
        SceSysmodule_stub
        SceIofilemgr_stub
        SceNetCtl_stub
        SceNet_stub
        SceDisplay_stub
        SceAppUtil_stub
        SceAudioIn_stub
        ScePower_stub
        SceProcessmgr_stub
        SceIme_stub
        libIMGEGL_stub_weak
        libgpu_es4_ext_stub_weak
        libGLESv2_stub_weak
        libGL_stub_weak
        libGLESv1_CM_stub_weak
    )

    set(PS2X_VITA_INCLUDE_DIRS
        "${PS2X_VITA_PREFIX}/include"
    )

    foreach(PS2X_VITA_OPTIONAL_INCLUDE_DIR IN ITEMS
        "${PS2X_VITA_PREFIX}/include/raylib"
        "${PS2X_VITA_PREFIX}/include/SDL2")
        if(EXISTS "${PS2X_VITA_OPTIONAL_INCLUDE_DIR}")
            list(APPEND PS2X_VITA_INCLUDE_DIRS "${PS2X_VITA_OPTIONAL_INCLUDE_DIR}")
        endif()
    endforeach()

    if(PS2X_VITA_EXTRA_INCLUDE_DIRS)
        list(APPEND PS2X_VITA_INCLUDE_DIRS ${PS2X_VITA_EXTRA_INCLUDE_DIRS})
    endif()

    if(NOT EXISTS "${PS2X_VITA_PREFIX}/include/SDL2/SDL.h")
        message(FATAL_ERROR
            "Missing SDL2 headers under ${PS2X_VITA_PREFIX}/include/SDL2. "
            "Quenom/raylib-5.5-vita requires SDL2 with PVR support installed into VitaSDK.")
    endif()

    if(NOT EXISTS "${PS2X_VITA_LIBRARY_DIR}")
        message(FATAL_ERROR "Missing Vita library directory: ${PS2X_VITA_LIBRARY_DIR}")
    endif()

    function(ps2x_find_vita_library out_var library_name)
        string(MAKE_C_IDENTIFIER "${library_name}" library_id)
        set(cache_var "PS2X_VITA_LIB_${library_id}")

        find_library(${cache_var}
            NAMES "${library_name}" "${library_name}.a" "lib${library_name}.a"
            PATHS "${PS2X_VITA_LIBRARY_DIR}"
            NO_DEFAULT_PATH
        )

        if(NOT ${cache_var})
            message(FATAL_ERROR
                "Could not find Vita library '${library_name}' under ${PS2X_VITA_LIBRARY_DIR}. "
                "Install Quenom/raylib-5.5-vita and its SDL2/PVR dependencies into VitaSDK first.")
        endif()

        set(${out_var} "${${cache_var}}" PARENT_SCOPE)
    endfunction()

    set(PS2X_VITA_RESOLVED_LIBRARIES "")

    foreach(PS2X_VITA_LIBRARY_NAME IN LISTS PS2X_VITA_REQUIRED_LIBRARY_NAMES)
        ps2x_find_vita_library(PS2X_VITA_LIBRARY_PATH "${PS2X_VITA_LIBRARY_NAME}")
        list(APPEND PS2X_VITA_RESOLVED_LIBRARIES "${PS2X_VITA_LIBRARY_PATH}")
    endforeach()

    target_compile_definitions(ps2_host_backend INTERFACE PLATFORM_VITA)
    target_include_directories(ps2_host_backend INTERFACE ${PS2X_VITA_INCLUDE_DIRS})
    target_link_libraries(ps2_host_backend INTERFACE
        ${PS2X_VITA_RESOLVED_LIBRARIES}
        m
        c
        pthread
    )
else()
    target_link_libraries(ps2_host_backend INTERFACE raylib)

    if(PS2X_IS_ANDROID)
        target_link_libraries(ps2_host_backend INTERFACE log android)
    endif()
endif()

if(PS2X_IS_ANDROID)
    set(PS2X_ENABLE_FFMPEG_DEFAULT OFF)
else()
    set(PS2X_ENABLE_FFMPEG_DEFAULT ON)
endif()

option(PS2X_ENABLE_FFMPEG "Enable FFmpeg-backed MPEG video decoding" ${PS2X_ENABLE_FFMPEG_DEFAULT})

if(NOT PS2X_ENABLE_FFMPEG)
    message(STATUS "FFmpeg disabled; MPEG video decode falls back to stub frames")
    add_library(ffmpeg INTERFACE)
elseif(WIN32)
    include(ExternalProject)

    set(FFMPEG_PREBUILT_TAG "n7.1-241205")
    set(FFMPEG_PREBUILT_URL
        "https://github.com/System233/ffmpeg-msvc-prebuilt/releases/download/${FFMPEG_PREBUILT_TAG}/ffmpeg-${FFMPEG_PREBUILT_TAG}-lgpl-amd64-shared.zip")

    set(FFMPEG_PREFIX_DIR "${CMAKE_BINARY_DIR}/ThirdParty/ffmpeg-prefix")
    set(FFMPEG_SOURCE_DIR "${FFMPEG_PREFIX_DIR}/src/ffmpeg_external")
    set(FFMPEG_INCLUDE_DIR "${FFMPEG_SOURCE_DIR}/include")
    set(FFMPEG_LIB_DIR "${FFMPEG_SOURCE_DIR}/bin")
    set(FFMPEG_BIN_DIR "${FFMPEG_SOURCE_DIR}/bin")

    ExternalProject_Add(ffmpeg_external
        URL "${FFMPEG_PREBUILT_URL}"
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        PREFIX "${FFMPEG_PREFIX_DIR}"
        CONFIGURE_COMMAND ""
        BUILD_COMMAND ""
        INSTALL_COMMAND ""
        BUILD_BYPRODUCTS
        "${FFMPEG_LIB_DIR}/avcodec.lib"
        "${FFMPEG_LIB_DIR}/avformat.lib"
        "${FFMPEG_LIB_DIR}/avutil.lib"
        "${FFMPEG_LIB_DIR}/swresample.lib"
        "${FFMPEG_LIB_DIR}/swscale.lib"
    )

    # Link against the import libraries shipped with the Windows DLLs.
    add_library(ffmpeg_avcodec STATIC IMPORTED GLOBAL)
    set_target_properties(ffmpeg_avcodec PROPERTIES
        IMPORTED_LOCATION "${FFMPEG_LIB_DIR}/avcodec.lib"
        INTERFACE_INCLUDE_DIRECTORIES "${FFMPEG_INCLUDE_DIR}"
    )
    add_dependencies(ffmpeg_avcodec ffmpeg_external)

    add_library(ffmpeg_avformat STATIC IMPORTED GLOBAL)
    set_target_properties(ffmpeg_avformat PROPERTIES
        IMPORTED_LOCATION "${FFMPEG_LIB_DIR}/avformat.lib"
        INTERFACE_INCLUDE_DIRECTORIES "${FFMPEG_INCLUDE_DIR}"
    )
    add_dependencies(ffmpeg_avformat ffmpeg_external)

    add_library(ffmpeg_avutil STATIC IMPORTED GLOBAL)
    set_target_properties(ffmpeg_avutil PROPERTIES
        IMPORTED_LOCATION "${FFMPEG_LIB_DIR}/avutil.lib"
        INTERFACE_INCLUDE_DIRECTORIES "${FFMPEG_INCLUDE_DIR}"
    )
    add_dependencies(ffmpeg_avutil ffmpeg_external)

    add_library(ffmpeg_swresample STATIC IMPORTED GLOBAL)
    set_target_properties(ffmpeg_swresample PROPERTIES
        IMPORTED_LOCATION "${FFMPEG_LIB_DIR}/swresample.lib"
        INTERFACE_INCLUDE_DIRECTORIES "${FFMPEG_INCLUDE_DIR}"
    )
    add_dependencies(ffmpeg_swresample ffmpeg_external)

    add_library(ffmpeg_swscale STATIC IMPORTED GLOBAL)
    set_target_properties(ffmpeg_swscale PROPERTIES
        IMPORTED_LOCATION "${FFMPEG_LIB_DIR}/swscale.lib"
        INTERFACE_INCLUDE_DIRECTORIES "${FFMPEG_INCLUDE_DIR}"
    )
    add_dependencies(ffmpeg_swscale ffmpeg_external)

    add_library(ffmpeg INTERFACE)
    target_link_libraries(ffmpeg INTERFACE
        ffmpeg_avcodec
        ffmpeg_avformat
        ffmpeg_avutil
        ffmpeg_swresample
        ffmpeg_swscale
        bcrypt
        secur32
        ws2_32
        user32
        advapi32
        ole32
        shell32
    )

    set(PS2X_FFMPEG_BIN_DIR "${FFMPEG_BIN_DIR}" CACHE INTERNAL "Directory containing FFmpeg runtime DLLs")
    set(PS2X_COPY_FFMPEG_DLLS_SCRIPT
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CopyFfmpegDlls.cmake"
        CACHE INTERNAL
        "Script used to stage FFmpeg runtime DLLs beside executables")
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET GLOBAL
        libavcodec
        libavformat
        libavutil
        libswresample
        libswscale
    )

    add_library(ffmpeg INTERFACE)
    target_link_libraries(ffmpeg INTERFACE PkgConfig::FFMPEG)
endif()

function(ps2x_stage_ffmpeg_runtime_dlls target_name)
    if(NOT WIN32)
        return()
    endif()

    if(NOT PS2X_FFMPEG_BIN_DIR OR NOT PS2X_COPY_FFMPEG_DLLS_SCRIPT)
        return()
    endif()

    if(TARGET ffmpeg_external)
        add_dependencies(${target_name} ffmpeg_external)
    endif()

    add_custom_command(
        TARGET ${target_name} POST_BUILD
        COMMAND "${CMAKE_COMMAND}"
        "-Dsource_dir=${PS2X_FFMPEG_BIN_DIR}"
        "-Ddest_dir=$<TARGET_FILE_DIR:${target_name}>"
        -P "${PS2X_COPY_FFMPEG_DLLS_SCRIPT}"
        VERBATIM
    )
endfunction()

# VU1 blocks compiled ahead of time by tools/vu1_blockgen.py translate one game's VU1 microcode, so they are
# generated locally and never committed; without them VU1 runs on the interpreter (stub/ placeholders).
# tools/byog/byog.py --vu1-blocks writes them next to the generated game code.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/lib/vu/ps2_vu1_blocks_table.cpp" AND
   EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/lib/vu/ps2_vu1_blocks_generated.inc")
    set(PS2X_VU1_BLOCKS_TABLE src/lib/vu/ps2_vu1_blocks_table.cpp)
    set(PS2X_VU1_BLOCKS_STUB OFF)
elseif(MARK_OF_KRI_FULL_GENERATED_TABLE AND
       EXISTS "${MARK_OF_KRI_FULL_TABLE_DIR}/vu1/ps2_vu1_blocks_table.cpp" AND
       EXISTS "${MARK_OF_KRI_FULL_TABLE_DIR}/vu1/ps2_vu1_blocks_generated.inc")
    set(PS2X_VU1_BLOCKS_TABLE "${MARK_OF_KRI_FULL_TABLE_DIR}/vu1/ps2_vu1_blocks_table.cpp")
    set(PS2X_VU1_BLOCKS_STUB OFF)
    set(PS2X_VU1_BLOCKS_DIR "${MARK_OF_KRI_FULL_TABLE_DIR}/vu1")
    message(STATUS "Generated VU1 blocks: ${PS2X_VU1_BLOCKS_DIR}")
else()
    set(PS2X_VU1_BLOCKS_TABLE src/lib/vu/stub/ps2_vu1_blocks_table.cpp)
    set(PS2X_VU1_BLOCKS_STUB ON)
    message(STATUS "No generated VU1 blocks: VU1 runs on the interpreter")
endif()

if(MOK_GAME_MODULE)
    set(PS2X_VU1_BLOCKS_TABLE src/lib/vu/module/ps2_vu1_blocks_table.cpp)
    set(PS2X_VU1_BLOCKS_STUB OFF)
endif()

add_library(ps2_runtime STATIC
    src/lib/game_overrides.cpp
    src/lib/gs/ps2_gif_arbiter.cpp
    src/lib/ps2_audio.cpp
    src/lib/ps2_audio_vag.cpp
    src/lib/ps2_audio_stream.cpp
    src/lib/gs/ps2_gs_memory.cpp
    src/lib/gs/gs_frontend.cpp
    src/lib/gs/gs_cpu_backend.cpp
    src/lib/gs/gs_gpu_raster.cpp
    src/lib/gs/gs_vk_raster.cpp
    src/lib/ps2_iop_host.cpp
    src/lib/ps2_memory.cpp
    src/lib/ps2_ipu.cpp
    src/lib/ps2_pad.cpp
    src/lib/mok_controls.cpp
    src/lib/mok_glyphs.cpp
    src/lib/mok_modern_camera.cpp
    src/lib/mok_pad_direct.cpp
    src/lib/ps2_rom_device.cpp
    src/lib/ps2_vfs.cpp
    src/lib/ps2_runtime.cpp
    src/lib/mok_pc_settings.cpp
    src/lib/mok_high_fps.cpp
    src/lib/mok_hdr.cpp
    src/lib/mok_hires_present.cpp
    src/lib/mok_hud_aspect.cpp
    src/lib/ps2_vif1_interpreter.cpp
    src/lib/vu/ps2_vu1_core.cpp
    src/lib/vu/ps2_vu1_upper.cpp
    src/lib/vu/ps2_vu1_lower.cpp
    src/lib/vu/ps2_vu1_blocks.cpp
    ${PS2X_VU1_BLOCKS_TABLE}
    src/lib/games_database.cpp
)

# Full debug info for the VU interpreter (no codegen change) so host profilers can name its
# static and inlined helpers.
if(MSVC)
    set_source_files_properties(src/lib/vu/ps2_vu1_core.cpp src/lib/vu/ps2_vu1_upper.cpp src/lib/vu/ps2_vu1_lower.cpp
        TARGET_DIRECTORY ps2_runtime PROPERTIES COMPILE_OPTIONS "/Zi")
endif()

if(PS2X_ENABLE_RUNTIME_LOGS)
    target_compile_definitions(ps2_runtime PUBLIC
        PS2_RUNTIME_LOGS=1
    )
endif()

if(PS2X_ENABLE_AGRESSIVE_LOGS)
    target_compile_definitions(ps2_runtime PUBLIC
        AGRESSIVE_LOGS=1
        PS2_FUNCTION_LOG_TRACKER=1
    )
endif()

if(PS2X_ENABLE_IOP_RPC_TRACE)
    target_compile_definitions(ps2_runtime PUBLIC
        PS2X_ENABLE_IOP_RPC_TRACE=1
    )
else()
    target_compile_definitions(ps2_runtime PUBLIC
        PS2X_ENABLE_IOP_RPC_TRACE=0
    )
endif()

if(PS2X_STRICT_RETURN_DIAGNOSTICS)
    target_compile_definitions(ps2_runtime PUBLIC
        PS2X_STRICT_RETURN_DIAGNOSTICS=1
    )
endif()

target_compile_definitions(ps2_runtime PRIVATE
    PS2X_HAS_FFMPEG=$<BOOL:${PS2X_ENABLE_FFMPEG}>
)

file(GLOB_RECURSE KERNEL_SRC_FILES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/lib/Kernel/*.cpp"
)

target_sources(ps2_runtime PRIVATE
    ${KERNEL_SRC_FILES}
)

file(GLOB RUNNER_SRC_FILES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/runner/*.cpp"
)

set(RUNNER_MAIN_CPP "${CMAKE_CURRENT_SOURCE_DIR}/src/runner/main.cpp")
set(ROOT_MAIN_CPP "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")

if(EXISTS "${RUNNER_MAIN_CPP}")
    list(APPEND RUNNER_SRC_FILES "${RUNNER_MAIN_CPP}")
elseif(EXISTS "${ROOT_MAIN_CPP}")
    list(APPEND RUNNER_SRC_FILES "${ROOT_MAIN_CPP}")
endif()

if(PS2X_IS_ANDROID)
    add_library(ps2EntryRunner SHARED
        ${RUNNER_SRC_FILES}
    )

    target_link_options(ps2EntryRunner PRIVATE "-Wl,--undefined=ANativeActivity_onCreate")
else()
    add_executable(ps2EntryRunner
        ${RUNNER_SRC_FILES}
    )
endif()

if(MARK_OF_KRI_DEV_TREE)
# Development tree: generated native functions and runtime registration.
set(MARK_OF_KRI_NATIVE_SOURCES
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI__start_00100008.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_Exit_0x393210.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_TerminateLibrary_0x393160.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_InitTLB_0x393718.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_ps2__Exit_0x38aa80.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/mark_of_kri_registration.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_resetGrabMode_001159B8.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_getAttackZoneRange.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_doorReset.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_InitBackdrop.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_Load_envGrid.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_addSpirit.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_GetVoDataSizeInMacroBlocks.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_SetViewArea.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_allowLockMode.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_anmcmd_exitHeader.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_Update_Shimmer.cpp"
    # MARK OF KRI INIT SYSTEM GENERATED SOURCES
${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_ps2__InitSys_0x392fa0_0x392FA0.cpp
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_Copy_0x392ff0_0x392FF0.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_Copy_0x393538_0x393538.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_CreateSema_0x38ae60_0x38AE60.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_FindAddress_0x392f20_0x392F20.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_FlushCache_0x38b0e0_0x38B0E0.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_GetEntryAddress_0x393038_0x393038.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_GetEntryAddress_0x393580_0x393580.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_GetOsdConfigParam_0x38af10_0x38AF10.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_GetSystemCallTableEntry_0x392f30_0x392F30.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_InitAlarm_0x38bb20_0x38BB20.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_InitExecPS2_0x3930b0_0x3930B0.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_InitThread_0x38bcd0_0x38BCD0.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_InitTLBFunctions_0x3935a0_0x3935A0.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_PatchIsNeeded_0x393048_0x393048.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_SetOsdConfigParam_0x38af00_0x38AF00.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_setup_0x392f70_0x392F70.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_setup_0x392fe0_0x392FE0.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_setup_0x393590_0x393590.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/MARK_OF_KRI_INIT_supplement_crt0_0x392ea0_0x392EA0.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/ps2_main_0x1014d0.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/ps2___main_0x37b3c0.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/startGame__Fv_0x1000c8.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/ShowBootSequence__Fb_0x102bc8.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/NewGame__Fv_0x101638.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/doSavedLevel__Fv_0x101028.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/doLevel__F6eLevelT0_0x1008d8.cpp"
    "${MARK_OF_KRI_NATIVE_DIR}/FinishGame__Fv_0x103dc8.cpp"
    ${MARK_OF_KRI_NATIVE_DIR}/ps2___do_global_ctors_0x37b310.cpp
    ${MARK_OF_KRI_NATIVE_DIR}/newGame__4Game_0x2bdd38.cpp
    ${MARK_OF_KRI_NATIVE_DIR}/IngameTextMessageReset__Fv_0x2a78c8.cpp
    ${MARK_OF_KRI_NATIVE_DIR}/init__19PlayerMoveCheckList_0x21b1f0.cpp
    ${MARK_OF_KRI_NATIVE_DIR}/reset__19PlayerMoveCheckList_0x21b190.cpp
)


foreach(MARK_OF_KRI_SOURCE IN LISTS MARK_OF_KRI_NATIVE_SOURCES)
    if(NOT EXISTS "${MARK_OF_KRI_SOURCE}")
        message(FATAL_ERROR
            "Missing Mark of Kri generated source: ${MARK_OF_KRI_SOURCE}\n"
            "To use the code made by tools/byog/byog.py instead, configure a new build folder with -DMARK_OF_KRI_DEV_TREE=OFF.")
    endif()
endforeach()

target_sources(ps2EntryRunner PRIVATE ${MARK_OF_KRI_NATIVE_SOURCES})

set_source_files_properties(${MARK_OF_KRI_NATIVE_SOURCES}
    PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON
)
else()
    target_sources(ps2EntryRunner PRIVATE src/mark_of_kri/mark_of_kri_registration.cpp)

    if(NOT MARK_OF_KRI_FULL_GENERATED_TABLE)
        message(WARNING "ps2EntryRunner is built without the Mark of Kri game code and cannot run the game")
    endif()
endif()

if(PS2X_ENABLE_RUNNER_UNITY_BUILD)
    set_target_properties(ps2EntryRunner PROPERTIES
        UNITY_BUILD ON
        UNITY_BUILD_BATCH_SIZE "${PS2X_RUNNER_UNITY_BUILD_BATCH_SIZE}"
    )
endif()

if(PS2X_ENABLE_RUNNER_PCH)
    set(PS2X_RUNNER_PCH_HEADERS
        "${CMAKE_CURRENT_SOURCE_DIR}/include/ps2_runtime_macros.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/ps2_runtime.h"
    )

    foreach(PS2X_RUNNER_GENERATED_HEADER IN ITEMS
        "${CMAKE_CURRENT_SOURCE_DIR}/include/ps2_recompiled_functions.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/ps2_recompiled_stubs.h")
        if(EXISTS "${PS2X_RUNNER_GENERATED_HEADER}")
            list(APPEND PS2X_RUNNER_PCH_HEADERS "${PS2X_RUNNER_GENERATED_HEADER}")
        endif()
    endforeach()

    list(APPEND PS2X_RUNNER_PCH_HEADERS
        "${CMAKE_CURRENT_SOURCE_DIR}/include/ps2_syscalls.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/ps2_stubs.h"
    )

    target_precompile_headers(ps2EntryRunner PRIVATE ${PS2X_RUNNER_PCH_HEADERS})
endif()

if(PS2X_DEFAULT_BOOT_ELF_DEFINE)
    target_compile_definitions(ps2EntryRunner PRIVATE
        PS2X_DEFAULT_BOOT_ELF="${PS2X_DEFAULT_BOOT_ELF_DEFINE}"
    )
endif()

if(MSVC)
    target_compile_options(ps2EntryRunner PRIVATE /FS)
    # Some recompiled game functions need over 1 MB of host stack each (fe_GetMovesInfo 0x27C188, behind the pause
    # menu's Moves List). Windows' default is 1 MB for a whole thread, and threads take the size from the exe.
    # This only reserves address space; memory is used as the stack grows.
    target_link_options(ps2EntryRunner PRIVATE /STACK:67108864)
    # Every release needs its .pdb to read the crash reports players send (docs/crash_reports.md). Same code either way.
    target_link_options(ps2EntryRunner PRIVATE $<$<CONFIG:Release>:/DEBUG> $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
endif()

if(MOK_GAME_MODULE)
    target_include_directories(ps2_runtime PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/lib/vu/module)
    target_compile_definitions(ps2_runtime PRIVATE MOK_GAME_MODULE=1)
    target_compile_definitions(ps2EntryRunner PRIVATE MOK_GAME_MODULE=1)
    target_include_directories(ps2EntryRunner PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/lib)
    target_sources(ps2EntryRunner PRIVATE src/lib/mok_game_module.cpp src/mok_utf8.manifest)
    set_source_files_properties(src/lib/mok_game_module.cpp PROPERTIES
        SKIP_UNITY_BUILD_INCLUSION ON SKIP_PRECOMPILE_HEADERS ON)
endif()

if(PS2X_VU1_BLOCKS_STUB)
    target_include_directories(ps2_runtime PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/lib/vu/stub)
elseif(PS2X_VU1_BLOCKS_DIR)
    target_include_directories(ps2_runtime PRIVATE "${PS2X_VU1_BLOCKS_DIR}" ${CMAKE_CURRENT_SOURCE_DIR}/src/lib/vu)
endif()

target_include_directories(ps2_runtime PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src/lib/Kernel
    ${CMAKE_CURRENT_SOURCE_DIR}/../ps2xIOP/include
)

    # MARK_OF_KRI_IOP_SUBDIRECTORY_REGISTRATION
    # ps2xRuntime is also configured as a standalone CMake project.
    # Register the IOP library here when its parent project has not done so.
    if(NOT TARGET ps2_iop)
        add_subdirectory(
            "${CMAKE_CURRENT_SOURCE_DIR}/../ps2xIOP"
            "${CMAKE_CURRENT_BINARY_DIR}/ps2xIOP"
        )
    endif()
target_link_libraries(ps2_runtime PUBLIC ps2_host_backend ffmpeg ps2_iop)

# Vulkan presenter (src/lib/vk), chosen with renderer=vulkan in pc_settings.ini. volk, Vulkan-Headers and VMA come
# through FetchContent, the shaders are embedded SPIR-V; no Vulkan SDK is needed.
# Everything stays private to the few files that use it: a PUBLIC definition or include folder would change
# ps2EntryRunner's command line and rebuild every generated source.
if(WIN32 AND NOT PS2X_IS_VITA AND NOT PS2X_IS_ANDROID)
    # Renderers to build (include/runtime/mok_renderers.h). The processor renderer is in every build; "cpu" means it alone.
    set(MOK_RENDERERS "vulkan;d3d11" CACHE STRING "Renderers to build: vulkan, d3d11, both (with a comma), or cpu for the processor renderer alone")
    option(MOK_ENABLE_VULKAN "OFF leaves the Vulkan renderer out, like MOK_RENDERERS without vulkan" ON)
    string(TOLOWER "${MOK_RENDERERS}" MOK_BUILT)
    string(REGEX REPLACE "[, +]+" ";" MOK_BUILT "${MOK_BUILT}")
    foreach(r IN LISTS MOK_BUILT)
        if(r STREQUAL "d3d12")
            message(FATAL_ERROR "MOK_RENDERERS: DirectX 12 (d3d12) is not available in this version.")
        elseif(NOT r MATCHES "^(vulkan|d3d11|cpu)$")
            message(FATAL_ERROR "MOK_RENDERERS: there is no renderer called ${r}. Use vulkan, d3d11, both with a comma, or cpu.")
        endif()
    endforeach()
    if(NOT MOK_ENABLE_VULKAN)
        list(REMOVE_ITEM MOK_BUILT vulkan)
    elseif(NOT "vulkan" IN_LIST MOK_BUILT)
        set(MOK_ENABLE_VULKAN OFF)
    endif()
    # Only when it is left out, and only for these files: other builds keep their command lines.
    if(NOT "d3d11" IN_LIST MOK_BUILT)
        set_property(SOURCE
            src/lib/gs/gs_gpu_raster.cpp
            src/lib/gs/gs_vk_raster.cpp
            src/lib/mok_hires_present.cpp
            src/lib/mok_pc_settings.cpp
            TARGET_DIRECTORY ps2_runtime
            APPEND PROPERTY COMPILE_DEFINITIONS MOK_RENDERER_D3D11=0
        )
    endif()
    # Beside the exe, for the launcher and the installer.
    set(MOK_BUILT_LIST "")
    foreach(r vulkan d3d11)
        if(r IN_LIST MOK_BUILT)
            list(APPEND MOK_BUILT_LIST ${r})
        endif()
    endforeach()
    string(REPLACE ";" "," MOK_BUILT_LIST "${MOK_BUILT_LIST}")
    if(MOK_BUILT_LIST STREQUAL "")
        set(MOK_BUILT_LIST "cpu")
    endif()
    message(STATUS "Renderers: ${MOK_BUILT_LIST}")
    file(GENERATE OUTPUT "$<TARGET_FILE_DIR:ps2EntryRunner>/ps2EntryRunner.renderers" CONTENT "${MOK_BUILT_LIST}\n")
    if(MOK_ENABLE_VULKAN)
        include("${CMAKE_CURRENT_SOURCE_DIR}/src/lib/vk/MokVulkan.cmake")
        mok_add_vulkan_library(mok_vk)
        target_sources(ps2_runtime PRIVATE
            src/lib/vk/mok_vk_game.cpp
            src/lib/vk/vk_gshires_source.cpp
        )
        set_property(SOURCE
            src/lib/ps2_runtime.cpp
            src/lib/mok_pc_settings.cpp
            src/lib/vk/mok_vk_game.cpp
            TARGET_DIRECTORY ps2_runtime
            APPEND PROPERTY COMPILE_DEFINITIONS MOK_ENABLE_VULKAN=1
        )
        # The GS renderer on Vulkan compute: the Vulkan headers for this one file only. Without them it is a stub.
        set_property(SOURCE src/lib/gs/gs_vk_raster.cpp TARGET_DIRECTORY ps2_runtime APPEND PROPERTY COMPILE_DEFINITIONS
            MOK_ENABLE_VULKAN=1 VK_NO_PROTOTYPES VK_USE_PLATFORM_WIN32_KHR)
        set_property(SOURCE src/lib/gs/gs_vk_raster.cpp TARGET_DIRECTORY ps2_runtime APPEND PROPERTY INCLUDE_DIRECTORIES
            "${mok_vulkan_headers_SOURCE_DIR}/include" "${mok_volk_SOURCE_DIR}" "${mok_vma_SOURCE_DIR}/include")
        target_link_libraries(ps2_runtime PRIVATE "$<LINK_ONLY:mok_vk>")
    endif()
endif()
target_link_libraries(ps2EntryRunner
    PRIVATE
    ps2_runtime
)

if(PS2X_ENABLE_DEBUG_UI AND NOT PS2X_IS_VITA AND NOT PS2X_IS_ANDROID)
    target_sources(ps2EntryRunner PRIVATE
        src/lib/ps2_debug_panel.cpp
    )
    target_link_libraries(ps2EntryRunner PRIVATE rlImGui imgui)
    target_compile_definitions(ps2EntryRunner PRIVATE PS2X_ENABLE_DEBUG_UI=1)
endif()

ps2x_stage_ffmpeg_runtime_dlls(ps2EntryRunner)

if(PS2X_IS_VITA)
    set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d PARENTAL_LEVEL=1") 
    set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d ATTRIBUTE2=12")

    if(PS2X_VITA_CREATE_PACKAGE)
        set(PS2X_VITA_VPK_FILES "")

        foreach(PS2X_VITA_MODULE IN ITEMS
            libgpu_es4_ext.suprx
            libIMGEGL.suprx
            libGLESv2.suprx
            libpvrPSP2_WSEGL.suprx
            libGL.suprx)
            set(PS2X_VITA_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/vita/module/${PS2X_VITA_MODULE}")

            if(EXISTS "${PS2X_VITA_MODULE_PATH}")
                list(APPEND PS2X_VITA_VPK_FILES FILE "${PS2X_VITA_MODULE_PATH}" "module/${PS2X_VITA_MODULE}")
            else()
                message(WARNING
                    "Missing ${PS2X_VITA_MODULE_PATH}; the vpk will rely on ur0:data/external/ for it")
            endif()
        endforeach()

        vita_create_self(eboot.bin ps2EntryRunner UNSAFE)
        vita_create_vpk(ps2EntryRunner.vpk ${PS2X_VITA_TITLEID} eboot.bin
            VERSION ${PS2X_VITA_VERSION}
            NAME ${PS2X_VITA_APP_NAME}
            ${PS2X_VITA_VPK_FILES}
        )
    endif()
endif()

if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
    EnableFastReleaseMode(ps2_runtime)
    EnableFastReleaseMode(ps2EntryRunner)

    if(WIN32 AND NOT PS2X_SHOW_WINDOWS_CONSOLE)
        if(MSVC)
            target_link_options(ps2EntryRunner PRIVATE
                $<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:/SUBSYSTEM:WINDOWS>
                $<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:/ENTRY:mainCRTStartup>
            )
        elseif(MINGW)
            target_link_options(ps2EntryRunner PRIVATE
                $<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:-mwindows>
            )
        endif()
    endif()
endif()

# Vita: Work around for GCC 10's LTO plugin
if(PS2X_IS_VITA)
    target_link_options(ps2EntryRunner PRIVATE "-Wl,--allow-multiple-definition")
    target_sources(ps2EntryRunner PRIVATE src/lib/ps2_vita_runtime.cpp)
    set_source_files_properties(src/lib/ps2_vita_runtime.cpp PROPERTIES
        SKIP_UNITY_BUILD_INCLUSION TRUE
        COMPILE_OPTIONS "-fno-lto"
    )
endif()

if(PS2X_IS_ANDROID)
    target_sources(ps2EntryRunner PRIVATE src/lib/ps2_android_runtime.cpp)
endif()

install(TARGETS ps2_runtime ps2EntryRunner
    RUNTIME DESTINATION bin
    LIBRARY DESTINATION lib
    ARCHIVE DESTINATION lib
)

if(WIN32 AND PS2X_ENABLE_FFMPEG)
    install(DIRECTORY "${FFMPEG_BIN_DIR}/"
        DESTINATION bin
        FILES_MATCHING
        PATTERN "*.dll"
    )
endif()

install(DIRECTORY include/
    DESTINATION include
)

# MARK_OF_KRI_GENERATED_INCLUDE_PATHS
if(MARK_OF_KRI_DEV_TREE)
    target_include_directories(ps2EntryRunner PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../../../native/generated/controlled_slice/include"
    )
endif()


# MARK_OF_KRI_FULL_GENERATED_TABLE_V88_BEGIN
# Use the generator's full function table and all generated sources (options at the top of this file).
if(MARK_OF_KRI_FULL_GENERATED_TABLE)
    include("${MARK_OF_KRI_FULL_TABLE_DIR}/sources.cmake")

    # Drop the runner's empty function table; the generated table replaces it.
    get_target_property(MOK_RUNNER_SOURCES ps2EntryRunner SOURCES)
    list(FILTER MOK_RUNNER_SOURCES EXCLUDE REGEX "src/runner/register_functions\\.cpp$")
    set_property(TARGET ps2EntryRunner PROPERTY SOURCES ${MOK_RUNNER_SOURCES})

    set(MOK_FULL_TABLE_CPP "${MARK_OF_KRI_FULL_TABLE_DIR}/table/register_functions_full.cpp")
    target_sources(ps2EntryRunner PRIVATE ${MOK_FULL_TABLE_CPP} ${MARK_OF_KRI_FULL_GENERATED_SOURCES})
    set_source_files_properties(${MOK_FULL_TABLE_CPP} ${MARK_OF_KRI_FULL_GENERATED_SOURCES}
        PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)

    # Use the full generated headers, and stop the PCH from pulling in the older slice headers.
    target_include_directories(ps2EntryRunner BEFORE PRIVATE "${MARK_OF_KRI_FULL_TABLE_DIR}/include")
    get_target_property(MOK_RUNNER_PCH ps2EntryRunner PRECOMPILE_HEADERS)
    if(MOK_RUNNER_PCH)
        list(FILTER MOK_RUNNER_PCH EXCLUDE REGEX "ps2_recompiled_(functions|stubs)\\.h$")
        set_property(TARGET ps2EntryRunner PROPERTY PRECOMPILE_HEADERS ${MOK_RUNNER_PCH})
    endif()
    message(STATUS "Mark of Kri full generated table: ENABLED")
endif()
# MARK_OF_KRI_FULL_GENERATED_TABLE_V88_END