cmake_minimum_required(VERSION 3.28)

project(Disgaea5Reforged VERSION 0.1.0 LANGUAGES C CXX ASM_MASM)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "Disgaea5-Reforged must be built for x64.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT so the DLL has no VC++ redistributable dependency.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(D5_GAME_DIR "C:/Program Files (x86)/Steam/steamapps/common/Disgaea 5 Complete"
    CACHE PATH "Disgaea 5 Complete install folder (target of the 'deploy' target)")

# --- third-party -------------------------------------------------------------

add_library(minhook STATIC
  external/minhook/src/buffer.c
  external/minhook/src/hook.c
  external/minhook/src/trampoline.c
  external/minhook/src/hde/hde64.c)
target_include_directories(minhook PUBLIC external/minhook/include)

set(IMGUI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/external/imgui)
add_library(imgui STATIC
  ${IMGUI_DIR}/imgui.cpp
  ${IMGUI_DIR}/imgui_draw.cpp
  ${IMGUI_DIR}/imgui_tables.cpp
  ${IMGUI_DIR}/imgui_widgets.cpp
  ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
  ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp)
target_include_directories(imgui PUBLIC ${IMGUI_DIR} ${IMGUI_DIR}/backends)
target_compile_definitions(imgui PUBLIC IMGUI_DISABLE_OBSOLETE_FUNCTIONS)

# --- the mod (built as dxgi.dll) ---------------------------------------------

configure_file(src/version.h.in ${CMAKE_CURRENT_BINARY_DIR}/generated/version.h @ONLY)

add_library(disgaea5_reforged SHARED
  src/main.cpp
  src/core/config.cpp
  src/core/game_info.cpp
  src/core/hooks.cpp
  src/core/hotkey.cpp
  src/core/log.cpp
  src/core/pattern.cpp
  src/core/timing_hooks.cpp
  src/framegen/fg_dump.cpp
  src/framegen/fg_mirror.cpp
  src/framegen/fg_pacing.cpp
  src/framegen/fg_reflect.cpp
  src/game/startup.cpp
  src/proxy/dxgi_proxy.cpp
  src/proxy/dxgi_forward.asm
  src/proxy/dxgi.def
  src/render/burst.cpp
  src/render/d3d11_hooks.cpp
  src/render/dxgi_hooks.cpp
  src/render/dxgi_format.cpp
  src/render/frame_stats.cpp
  src/render/frame_trace.cpp
  src/render/hitch.cpp
  src/render/movie_play.cpp
  src/render/profiler.cpp
  src/render/shader_catalog.cpp
  src/render/sort_fix.cpp
  src/render/stale_fix.cpp
  src/ui/overlay.cpp
  src/version.rc)

set_target_properties(disgaea5_reforged PROPERTIES OUTPUT_NAME dxgi)
target_include_directories(disgaea5_reforged PRIVATE src ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_compile_definitions(disgaea5_reforged PRIVATE
  WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
target_compile_options(disgaea5_reforged PRIVATE
  $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive- /utf-8 /Zc:__cplusplus>)
# /PDBALTPATH: the DLL names its symbol file as "dxgi.pdb" alone, not by the full path of the build folder
# (which would publish the name of the Windows account it was built under).
target_link_options(disgaea5_reforged PRIVATE /DEBUG:FULL /OPT:REF /OPT:ICF /INCREMENTAL:NO /PDBALTPATH:dxgi.pdb)
target_link_libraries(disgaea5_reforged PRIVATE minhook imgui d3d11 dxguid mfplat mfreadwrite mfuuid strmiids)

# --- settings app (C# WinForms, built with Windows' own csc) ------------------

set(D5_CONFIG_APP ${CMAKE_CURRENT_SOURCE_DIR}/build/Disgaea5-Reforged_config.exe)
set(D5_CONFIG_APP_SIMPLE ${CMAKE_CURRENT_SOURCE_DIR}/build/Disgaea5-Reforged_config_simple.exe)
add_custom_command(
  OUTPUT ${D5_CONFIG_APP} ${D5_CONFIG_APP_SIMPLE}
  COMMAND cmd /c "${CMAKE_CURRENT_SOURCE_DIR}/tools/config/build.bat"
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tools/config/Disgaea5ReforgedConfig.cs
          ${CMAKE_CURRENT_SOURCE_DIR}/tools/config/Settings.cs ${CMAKE_CURRENT_SOURCE_DIR}/tools/config/build.bat
  COMMENT "Building the settings app")
add_custom_target(config_app ALL DEPENDS ${D5_CONFIG_APP} ${D5_CONFIG_APP_SIMPLE})

# --- install into the game folder: cmake --build --preset release --target deploy ---

add_custom_target(deploy
  COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:disgaea5_reforged> "${D5_GAME_DIR}/dxgi.dll"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_PDB_FILE:disgaea5_reforged> "${D5_GAME_DIR}/dxgi.pdb"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${D5_CONFIG_APP} ${D5_CONFIG_APP_SIMPLE} "${D5_GAME_DIR}"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${D5_GAME_DIR}/Disgaea5-Reforged"
  DEPENDS disgaea5_reforged config_app
  COMMENT "Deploying dxgi.dll and the settings app to ${D5_GAME_DIR}")
