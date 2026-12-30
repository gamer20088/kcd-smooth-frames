# KCD Smooth Frames setup: a small Win32 installer. It carries the mod's dinput8.dll inside (resource) and downloads
# only the two runtimes the mod needs from their official GitHub releases, each checked against a pinned SHA-256.
# Built by installer\build.cmd after the main build (needs ..\build\dinput8.dll).
cmake_minimum_required(VERSION 3.24)
project(kcd_smooth_frames_setup VERSION 2.5.5 LANGUAGES C CXX RC)
set(VERSION_SUFFIX "")  # "-test1" for a test build, as in ../CMakeLists.txt

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
set(CMAKE_POLICY_DEFAULT_CMP0135 NEW)

include(FetchContent)
FetchContent_Declare(miniz
    URL https://github.com/richgel999/miniz/releases/download/3.0.2/miniz-3.0.2.zip
    URL_HASH SHA256=ada38db0b703a56d3dd6d57bf84a9c5d664921d870d8fea4db153979fb5332c5
    SOURCE_SUBDIR _no_cmake)
FetchContent_MakeAvailable(miniz)

set(MOD_DLL "${CMAKE_CURRENT_SOURCE_DIR}/../build/dinput8.dll" CACHE FILEPATH "dinput8.dll embedded in the setup")
if(NOT EXISTS "${MOD_DLL}")
    message(FATAL_ERROR "Build the mod first: ${MOD_DLL} not found")
endif()
file(SHA256 "${MOD_DLL}" MOD_DLL_SHA256)
configure_file(setup.rc.in ${CMAKE_BINARY_DIR}/setup.rc @ONLY)

add_executable(KCD-Smooth-Frames-Setup WIN32
    setup.cpp json.cpp
    ${miniz_SOURCE_DIR}/miniz.c
    ${CMAKE_BINARY_DIR}/setup.rc)
target_include_directories(KCD-Smooth-Frames-Setup PRIVATE ${miniz_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(KCD-Smooth-Frames-Setup PRIVATE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS
    SETUP_VERSION="${PROJECT_VERSION}${VERSION_SUFFIX}" MOD_DLL_SHA256="${MOD_DLL_SHA256}")
target_link_libraries(KCD-Smooth-Frames-Setup PRIVATE winhttp bcrypt comctl32 shell32 ole32 shlwapi)
target_link_options(KCD-Smooth-Frames-Setup PRIVATE /MANIFEST:NO)
