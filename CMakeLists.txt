cmake_minimum_required(VERSION 3.20)
cmake_policy(SET CMP0091 NEW)

project(MidKey VERSION 1.0.0 LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(NOT MSVC)
    message(FATAL_ERROR "MidKey targets MSVC (Visual Studio 2022) on Windows.")
endif()

add_compile_options(/utf-8 /W4 /permissive- /Zc:__cplusplus)
add_compile_definitions(UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00 _CRT_SECURE_NO_WARNINGS)

# 识别记录用的 SQLite（sqlite.org 官方合并包 3.55.0，public domain）。
add_library(sqlite3 STATIC third_party/sqlite3/sqlite3.c)
target_include_directories(sqlite3 PUBLIC third_party/sqlite3)
target_compile_definitions(sqlite3 PRIVATE SQLITE_USE_ALLOCA=1 SQLITE_OMIT_LOAD_EXTENSION=1)

add_library(midkey_core STATIC
    src/core.cpp
    src/typing.cpp
    src/voice.cpp
    src/h5.cpp
    src/records.cpp
)
target_include_directories(midkey_core PUBLIC src)
target_link_libraries(midkey_core PUBLIC shell32 ole32 winmm ws2_32 winhttp sqlite3)

add_executable(MidKey WIN32
    src/app.cpp
    src/app.rc
)
target_include_directories(MidKey PRIVATE src)
target_link_libraries(MidKey PRIVATE midkey_core gdiplus comctl32 dwmapi comdlg32)
target_link_options(MidKey PRIVATE /MANIFEST:NO)

add_executable(MidKeyTests tests/test_core.cpp)
target_link_libraries(MidKeyTests PRIVATE midkey_core)

# Developer-only end-to-end harness; not part of the shipped UI and not run by ctest.
add_executable(MidKeyE2E tests/e2e.cpp)
target_link_libraries(MidKeyE2E PRIVATE midkey_core comctl32)

# Developer-only ASR probe: runs the bundled Doubao engine on a WAV through the same
# DoubaoAsr::RecognizeFile path the app uses. Requires network; not run by ctest.
add_executable(MidKeyVoiceProbe tests/voice_probe.cpp)
target_link_libraries(MidKeyVoiceProbe PRIVATE midkey_core)

enable_testing()
add_test(NAME midkey_core COMMAND MidKeyTests)
