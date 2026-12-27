cmake_minimum_required(VERSION 3.25)

# The vcpkg toolchain must be set before project() -- CMakePresets.json does this.
project(SyncBox
    VERSION 0.1.0
    DESCRIPTION "Distributed file synchronization system"
    LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(SYNCBOX_BUILD_TESTS "Build the test suites" ON)
option(SYNCBOX_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

# Export compile_commands.json for clang-tidy and editor tooling.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# --- Shared compile settings -------------------------------------------------
add_library(syncbox_compile_options INTERFACE)
add_library(syncbox::compile_options ALIAS syncbox_compile_options)

if(MSVC)
    target_compile_options(syncbox_compile_options INTERFACE
        /W4 /permissive- /utf-8 /Zc:__cplusplus /Zc:preprocessor /EHsc /MP)
    # Third-party headers are reached through <angle brackets> and our own
    # through "quotes", so this silences Boost and friends under /W4 /WX
    # without lowering the bar for any SyncBox code.
    target_compile_options(syncbox_compile_options INTERFACE
        /external:anglebrackets /external:W0)
    target_compile_definitions(syncbox_compile_options INTERFACE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        UNICODE
        _UNICODE
        _CRT_SECURE_NO_WARNINGS)
    if(SYNCBOX_WARNINGS_AS_ERRORS)
        target_compile_options(syncbox_compile_options INTERFACE /WX)
    endif()
else()
    target_compile_options(syncbox_compile_options INTERFACE
        -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    if(SYNCBOX_WARNINGS_AS_ERRORS)
        target_compile_options(syncbox_compile_options INTERFACE -Werror)
    endif()
endif()

# --- Components --------------------------------------------------------------
add_subdirectory(shared)
add_subdirectory(client)
add_subdirectory(server)

if(SYNCBOX_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

message(STATUS "SyncBox ${PROJECT_VERSION} | ${CMAKE_CXX_COMPILER_ID} | tests=${SYNCBOX_BUILD_TESTS}")
