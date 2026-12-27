# The server is a thin executable over a library, so the test suites can link
# the routing and transport code without running main().
add_library(syncbox_server_lib STATIC
    src/http/http_types.cpp
    src/http/problem.cpp
    src/http/router.cpp
    src/http/server.cpp
    src/http/url.cpp
    src/routes/meta_routes.cpp)
add_library(syncbox::server_lib ALIAS syncbox_server_lib)

target_include_directories(syncbox_server_lib PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)

# CONFIG mode explicitly: the FindBoost module is removed in CMake 4, and
# letting it fall back to the module emits a CMP0167 warning.
find_package(Boost CONFIG REQUIRED COMPONENTS system)
find_package(spdlog CONFIG REQUIRED)

target_link_libraries(syncbox_server_lib
    PUBLIC  syncbox::shared
            Boost::system
    PRIVATE syncbox::compile_options
            spdlog::spdlog)

if(WIN32)
    # Beast resolves and accepts through Winsock.
    target_link_libraries(syncbox_server_lib PUBLIC ws2_32 mswsock)
endif()

add_executable(syncbox_server src/main.cpp)
set_target_properties(syncbox_server PROPERTIES OUTPUT_NAME "syncbox-server")

find_package(CLI11 CONFIG REQUIRED)

target_link_libraries(syncbox_server PRIVATE
    syncbox::server_lib
    syncbox::shared
    syncbox::compile_options
    CLI11::CLI11
    spdlog::spdlog)
