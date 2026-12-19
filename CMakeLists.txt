# SPDX-License-Identifier: AGPL-3.0-only
cmake_minimum_required(VERSION 3.20)

project(remote-play-bridge C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# One self-contained exe: static runtime, to match the x64-windows-static
# dependencies and to need no redistributable beside it.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Only the protocol library is wanted from chiaki-ng. Its window, its command
# line tool, its decoders and its remote-over-internet parts stay out: the
# video is passed on undecoded, and the first target is the local network.
set(CHIAKI_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(CHIAKI_ENABLE_CLI OFF CACHE BOOL "" FORCE)
set(CHIAKI_ENABLE_GUI OFF CACHE BOOL "" FORCE)
set(CHIAKI_ENABLE_SETSU OFF CACHE STRING "" FORCE)
set(CHIAKI_ENABLE_STEAMDECK_NATIVE OFF CACHE STRING "" FORCE)
set(CHIAKI_ENABLE_SPEEX OFF CACHE STRING "" FORCE)
set(CHIAKI_ENABLE_FFMPEG_DECODER OFF CACHE STRING "" FORCE)
set(CHIAKI_ENABLE_PI_DECODER OFF CACHE STRING "" FORCE)
set(CHIAKI_ENABLE_STEAM_SHORTCUT OFF CACHE BOOL "" FORCE)
set(CHIAKI_USE_SYSTEM_JERASURE OFF CACHE STRING "" FORCE)
set(CHIAKI_USE_SYSTEM_NANOPB OFF CACHE STRING "" FORCE)

# chiaki-ng is built upstream with GCC and Clang and uses C99 variable-length
# arrays, which the Microsoft C compiler does not have. The patch swaps them for
# a macro; it is applied to the submodule's working tree once, and a tree that
# already carries it is left alone.
find_package(Git REQUIRED)
set(BRIDGE_PATCH "${CMAKE_CURRENT_SOURCE_DIR}/patches/0001-msvc-no-variable-length-arrays.patch")
execute_process(
    COMMAND "${GIT_EXECUTABLE}" apply --reverse --check --ignore-whitespace "${BRIDGE_PATCH}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/third-party/chiaki-ng"
    RESULT_VARIABLE BRIDGE_PATCH_ALREADY
    OUTPUT_QUIET ERROR_QUIET)
if(NOT BRIDGE_PATCH_ALREADY EQUAL 0)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" apply --ignore-whitespace "${BRIDGE_PATCH}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/third-party/chiaki-ng"
        RESULT_VARIABLE BRIDGE_PATCH_RESULT)
    if(NOT BRIDGE_PATCH_RESULT EQUAL 0)
        message(FATAL_ERROR "Could not apply ${BRIDGE_PATCH} to third-party/chiaki-ng")
    endif()
endif()

add_subdirectory(third-party/chiaki-ng EXCLUDE_FROM_ALL)

add_executable(remote-play-bridge
    src/main.cpp
    src/audio_out.cpp
    src/audio_out.h
    src/discover.cpp
    src/discover.h
    src/gamepad.cpp
    src/gamepad.h
    src/json_out.h
    src/pairing_store.cpp
    src/pairing_store.h
    src/psn_login.cpp
    src/psn_login.h
    src/video_out.cpp
    src/video_out.h
    include/rpb_frame_share.h)
target_include_directories(remote-play-bridge PRIVATE include)
target_link_libraries(remote-play-bridge PRIVATE chiaki-lib
    d3d11 dxgi mfplat mfuuid wmcodecdspuuid ole32 winhttp crypt32 iphlpapi ws2_32 xinput)
# WIN32_LEAN_AND_MEAN stays off: the audio and Media Foundation headers need
# the parts of windows.h it cuts.
target_compile_definitions(remote-play-bridge PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
