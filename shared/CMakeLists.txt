add_library(syncbox_shared STATIC
    src/conflict_name.cpp
    src/header_map.cpp
    src/path_encoding.cpp
    src/relative_path.cpp
    src/sha256.cpp
    src/version.cpp)
add_library(syncbox::shared ALIAS syncbox_shared)

target_include_directories(syncbox_shared PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)

find_package(nlohmann_json CONFIG REQUIRED)
find_package(tl-expected CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)

target_link_libraries(syncbox_shared
    PUBLIC  nlohmann_json::nlohmann_json
            tl::expected
    PRIVATE syncbox::compile_options
            OpenSSL::Crypto)

target_compile_definitions(syncbox_shared PRIVATE
    SYNCBOX_VERSION_STRING="${PROJECT_VERSION}")
