# Client logic lives in a library so the test suites can link against it;
# the executable is a thin command-line wrapper.
add_library(syncbox_client_lib STATIC
    src/filesystem/file_identity.cpp
    src/filesystem/scan_json.cpp
    src/filesystem/scanner.cpp
    src/net/http_client.cpp
    src/net/retry.cpp
    src/state/local_store.cpp
    src/sync/engine.cpp
    src/sync/reconciler.cpp
    src/transfer/chunker.cpp
    src/transfer/downloader.cpp
    src/transfer/uploader.cpp
    src/watcher/event_debouncer.cpp
    src/watcher/file_event.cpp
    src/watcher/windows_file_watcher.cpp)
add_library(syncbox::client_lib ALIAS syncbox_client_lib)

target_include_directories(syncbox_client_lib PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)

# CONFIG mode explicitly: the FindBoost module is removed in CMake 4.
find_package(Boost CONFIG REQUIRED COMPONENTS system)
find_package(spdlog CONFIG REQUIRED)
find_package(unofficial-sqlite3 CONFIG REQUIRED)

target_link_libraries(syncbox_client_lib
    PUBLIC  syncbox::shared
            Boost::system
    PRIVATE syncbox::compile_options
            spdlog::spdlog
            unofficial::sqlite3::sqlite3)

if(WIN32)
    target_link_libraries(syncbox_client_lib PUBLIC ws2_32 mswsock)
endif()

find_package(CLI11 CONFIG REQUIRED)

add_executable(syncbox_client src/main.cpp)
set_target_properties(syncbox_client PROPERTIES OUTPUT_NAME "syncbox-client")

target_link_libraries(syncbox_client PRIVATE
    syncbox::client_lib
    syncbox::compile_options
    CLI11::CLI11
    spdlog::spdlog)
