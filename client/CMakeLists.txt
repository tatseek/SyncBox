# Client logic lives in a library so the test suites can link against it;
# the executable is a thin command-line wrapper.
add_library(syncbox_client_lib STATIC
    src/filesystem/file_identity.cpp
    src/filesystem/scan_json.cpp
    src/filesystem/scanner.cpp
    src/sync/reconciler.cpp
    src/watcher/event_debouncer.cpp
    src/watcher/file_event.cpp
    src/watcher/windows_file_watcher.cpp)
add_library(syncbox::client_lib ALIAS syncbox_client_lib)

target_include_directories(syncbox_client_lib PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)

target_link_libraries(syncbox_client_lib
    PUBLIC  syncbox::shared
    PRIVATE syncbox::compile_options)

find_package(CLI11 CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)

add_executable(syncbox_client src/main.cpp)
set_target_properties(syncbox_client PROPERTIES OUTPUT_NAME "syncbox-client")

target_link_libraries(syncbox_client PRIVATE
    syncbox::client_lib
    syncbox::compile_options
    CLI11::CLI11
    spdlog::spdlog)
