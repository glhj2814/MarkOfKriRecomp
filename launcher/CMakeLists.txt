# Mark of Kri PC port launcher: standalone Win32 + Direct3D 11 + Dear ImGui program.
# Build:  cmake -S launcher -B launcher/build -G "Visual Studio 18 2026" -A x64
#         cmake --build launcher/build --config Release
cmake_minimum_required(VERSION 3.20)
project(MokLauncher LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "The launcher is Windows only (Win32 + Direct3D 11).")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static C/C++ runtime: one exe, no redistributable needed.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

include(FetchContent)
# Same Dear ImGui tag as ps2xRuntime/CMakeLists.txt.
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG "v1.92.7-docking"
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(imgui)

add_library(mok_launcher_imgui STATIC
    "${imgui_SOURCE_DIR}/imgui.cpp"
    "${imgui_SOURCE_DIR}/imgui_draw.cpp"
    "${imgui_SOURCE_DIR}/imgui_tables.cpp"
    "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp"
)
target_include_directories(mok_launcher_imgui PUBLIC "${imgui_SOURCE_DIR}" "${imgui_SOURCE_DIR}/backends")
target_compile_definitions(mok_launcher_imgui PUBLIC IMGUI_DISABLE_OBSOLETE_FUNCTIONS UNICODE _UNICODE)

# Everything but main.cpp. The setup (MokSetup, below) is made of the same parts, so that both look the same.
add_library(mok_launcher_parts STATIC
    src/launcher_core.cpp
    src/launcher_core.h
    src/launcher_controls.cpp
    src/launcher_controls.h
    src/launcher_selftest_settings.cpp
    src/launcher_sys.cpp
    src/launcher_sys.h
    src/launcher_disc.cpp
    src/launcher_disc.h
    src/launcher_icon.cpp
    src/launcher_icon.h
    src/launcher_look.cpp
    src/launcher_look.h
    src/launcher_art.cpp # the pictures and sounds of the game's menus, read from the disc image
    src/launcher_art.h
    src/launcher_ui.cpp # the controls drawn with them
    src/launcher_ui.h
    src/launcher_window.cpp # the window and what every page has
    src/launcher_window.h
    src/launcher_mods.cpp
    src/launcher_mods.h
    src/launcher_update.cpp
    src/launcher_update.h
    src/launcher_apply.cpp
    src/launcher_apply.h
    src/launcher_crash.cpp
    src/launcher_crash.h
    src/mok_crash_report.cpp # also used by the game: docs/crash_reports.md
    src/mok_crash_report.h
    src/launcher_selftest_extra.cpp
    src/launcher_addons.cpp
    src/launcher_renderers.cpp
    src/launcher_renderers.h
)
add_executable(MarkOfKriLauncher WIN32
    src/main.cpp
    src/launcher.rc
)
target_compile_definitions(mok_launcher_parts PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
# mok_addons.h, the list of add-ons, belongs to the game. In the repository it is beside this folder.
foreach(d "../ps2xRuntime/include/runtime" "../external/PS2Recomp/ps2xRuntime/include/runtime")
    if(NOT MOK_ADDONS_DIR AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${d}/mok_addons.h")
        set(MOK_ADDONS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/${d}")
    endif()
endforeach()
if(NOT MOK_ADDONS_DIR)
    message(FATAL_ERROR "ps2xRuntime/include/runtime/mok_addons.h not found; set MOK_ADDONS_DIR to its folder.")
endif()
# mok_renderers.h stands beside it. The last folder: until audits/renderer_choice/runtime_patch has been applied.
set(MOK_RENDERERS_DIR "${MOK_ADDONS_DIR}")
if(NOT EXISTS "${MOK_RENDERERS_DIR}/mok_renderers.h")
    set(MOK_RENDERERS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../audits/renderer_choice/runtime_patch/include")
endif()
target_include_directories(mok_launcher_parts PUBLIC src "${MOK_ADDONS_DIR}" "${MOK_RENDERERS_DIR}")
target_link_libraries(mok_launcher_parts PUBLIC mok_launcher_imgui d3d11 dxgi d3dcompiler shell32 ole32 comdlg32 dwmapi bcrypt winhttp winmm)
target_link_libraries(MarkOfKriLauncher PRIVATE mok_launcher_parts)
if(MSVC)
    target_compile_options(mok_launcher_parts PUBLIC /W4 /utf-8 /permissive-)
    target_compile_options(mok_launcher_imgui PRIVATE /utf-8)
    target_link_options(MarkOfKriLauncher PRIVATE /MANIFEST:NO) # src/launcher.manifest is embedded by launcher.rc
    # A .pdb for every release, to read crash reports with (docs/crash_reports.md). It is not published.
    target_compile_options(MarkOfKriLauncher PRIVATE $<$<CONFIG:Release>:/Zi>)
    target_compile_options(mok_launcher_parts PRIVATE $<$<CONFIG:Release>:/Zi>)
    target_link_options(MarkOfKriLauncher PRIVATE $<$<CONFIG:Release>:/DEBUG> $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF> "$<$<CONFIG:Release>:/PDBALTPATH:%_PDB%>")
endif()

# MokSetup.exe, the window of the installer (installer/README.md). Only built when asked for: installer/setup/build_setup.cmd.
set(MOK_SETUP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../installer/setup")
if(EXISTS "${MOK_SETUP_DIR}/setup_look.cpp")
    add_executable(MokSetup WIN32 EXCLUDE_FROM_ALL
        "${MOK_SETUP_DIR}/setup_main.cpp"   # the start, and a plain window for PCs where Direct3D 11 does not work
        "${MOK_SETUP_DIR}/setup_look.cpp"   # the window in the launcher's look
        "${MOK_SETUP_DIR}/setup_work.cpp"   # what it does: folders, choices, programs it starts
        "${MOK_SETUP_DIR}/setup_script.cpp" # tests
        "${MOK_SETUP_DIR}/setup_look.h"
        "${MOK_SETUP_DIR}/setup_work.h"
        "${MOK_SETUP_DIR}/setup.rc"
    )
    target_link_libraries(MokSetup PRIVATE mok_launcher_parts comctl32 uxtheme)
    if(MSVC)
        target_link_libraries(MokSetup PRIVATE delayimp) # so that it starts without Direct3D and can say so
        target_link_options(MokSetup PRIVATE /MANIFEST:NO /DELAYLOAD:d3d11.dll /DELAYLOAD:dxgi.dll /DELAYLOAD:d3dcompiler_47.dll /DELAYLOAD:winhttp.dll)
    endif()
endif()

# Which renderer suits this PC: a program of its own, because a graphics driver can crash or hang while it is asked.
# The setup runs it before anything is installed. It loads every graphics DLL itself, so it starts on any PC.
set(MOK_PC_CHECK src/pc_check/decide.cpp src/pc_check/decide.h src/pc_check/json.cpp src/pc_check/json.h src/pc_check/pc_facts.h)
add_executable(MokPcCheck src/pc_check/main.cpp src/pc_check/query.cpp src/pc_check/query.h src/pc_check/vk_min.h ${MOK_PC_CHECK})
add_executable(mok_pc_check_tests tests/pc_check_decide.cpp ${MOK_PC_CHECK}) # made-up PCs; not part of a release
foreach(t MokPcCheck mok_pc_check_tests)
    target_compile_definitions(${t} PRIVATE UNICODE _UNICODE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    if(MSVC)
        target_compile_options(${t} PRIVATE /W4 /utf-8 /permissive-)
    endif()
endforeach()
target_link_libraries(MokPcCheck PRIVATE user32)
add_dependencies(MarkOfKriLauncher MokPcCheck)
set(MOK_VULKAN_HEADERS "" CACHE PATH "Folder of the official Vulkan headers, to compare src/pc_check/vk_min.h with them")
if(MOK_VULKAN_HEADERS)
    add_library(mok_pc_check_layout OBJECT tests/pc_check_vk_layout.cpp)
    target_include_directories(mok_pc_check_layout PRIVATE "${MOK_VULKAN_HEADERS}")
endif()

# Test-only stand-in for ps2EntryRunner.exe (used by --selftest; not part of a release).
add_executable(mok_fake_runner tests/fake_runner.cpp src/mok_crash_report.cpp)
target_compile_definitions(mok_fake_runner PRIVATE UNICODE _UNICODE)
