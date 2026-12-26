add_library(syncbox_shared STATIC
    src/version.cpp)
add_library(syncbox::shared ALIAS syncbox_shared)

target_include_directories(syncbox_shared PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)

find_package(nlohmann_json CONFIG REQUIRED)

target_link_libraries(syncbox_shared
    PUBLIC  nlohmann_json::nlohmann_json
    PRIVATE syncbox::compile_options)

target_compile_definitions(syncbox_shared PRIVATE
    SYNCBOX_VERSION_STRING="${PROJECT_VERSION}")
