cmake_minimum_required(VERSION 3.20)

# Enable static MSVC CRT via CMP0091 so the EXE runs on clean Windows 10
# machines without requiring VC++ Redistributable DLLs.
cmake_policy(SET CMP0091 NEW)

project(BetterImageViewer VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

add_executable(BetterImageViewer WIN32
    src/main.cpp
    src/config.cpp
    src/wic_loader.cpp
    src/renderer.cpp
    src/viewer_app.cpp
    resources/app.rc
)

target_include_directories(BetterImageViewer PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_definitions(BetterImageViewer PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
    WINVER=0x0A00
)

if(MSVC)
    target_compile_options(BetterImageViewer PRIVATE
        /utf-8
        /W4
        /permissive-
        /EHsc
        $<$<CONFIG:Release>:/O2 /GL /Gw /Gy>
    )
    target_link_options(BetterImageViewer PRIVATE
        /MANIFEST:NO
        $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF /INCREMENTAL:NO>
    )
endif()

target_link_libraries(BetterImageViewer PRIVATE
    d3d11
    d2d1
    dxgi
    dcomp
    dwrite
    windowscodecs
    dwmapi
    shlwapi
    ole32
    shell32
    user32
    gdi32
    comdlg32
    advapi32
    uuid
)
