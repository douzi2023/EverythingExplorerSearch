cmake_minimum_required(VERSION 3.20)
cmake_policy(SET CMP0091 NEW)
project(EverythingExplorerSearch LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

add_definitions(-DUNICODE -D_UNICODE -DNOMINMAX -DWIN32_LEAN_AND_MEAN)
if(MSVC)
    add_compile_options(/utf-8)
endif()

# Open-source MinHook library
add_subdirectory(third_party/minhook)

# Main Shell Extension + Search Hook DLL
add_library(EverythingExplorerSearch SHARED
    src/dllmain.cpp
    src/everything_ipc.cpp
    src/shell_folder.cpp
    src/search_hook.cpp
    src/exports.def
)

target_include_directories(EverythingExplorerSearch PRIVATE
    src
    third_party/minhook/include
)

target_link_libraries(EverythingExplorerSearch PRIVATE
    minhook
    shell32
    ole32
    oleaut32
    shlwapi
    propsys
    uuid
)

# Helper CLI: test Everything IPC, open virtual folder directly, or inject DLL into explorer.exe
add_executable(EverythingSearchLoader
    src/loader.cpp
    src/everything_ipc.cpp
)

target_include_directories(EverythingSearchLoader PRIVATE src)
target_link_libraries(EverythingSearchLoader PRIVATE
    shell32
    ole32
    user32
)
