add_executable(syncbox_server src/main.cpp)
set_target_properties(syncbox_server PROPERTIES OUTPUT_NAME "syncbox-server")

target_include_directories(syncbox_server PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

find_package(CLI11 CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)

target_link_libraries(syncbox_server PRIVATE
    syncbox::shared
    syncbox::compile_options
    CLI11::CLI11
    spdlog::spdlog)
