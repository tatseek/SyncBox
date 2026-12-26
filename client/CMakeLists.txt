add_executable(syncbox_client src/main.cpp)
set_target_properties(syncbox_client PROPERTIES OUTPUT_NAME "syncbox-client")

target_include_directories(syncbox_client PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

find_package(CLI11 CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)

target_link_libraries(syncbox_client PRIVATE
    syncbox::shared
    syncbox::compile_options
    CLI11::CLI11
    spdlog::spdlog)
