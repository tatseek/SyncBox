find_package(GTest CONFIG REQUIRED)
include(GoogleTest)

# Unit tests -- isolated components, no network or database (spec 18.1).
add_executable(syncbox_unit_tests
    unit/test_event_debouncer.cpp
    unit/test_reconciler.cpp
    unit/test_relative_path.cpp
    unit/test_retry.cpp
    unit/test_router.cpp
    unit/test_scanner.cpp
    unit/test_sha256.cpp
    unit/test_url.cpp
    unit/test_watcher.cpp
    unit/test_version.cpp)

target_link_libraries(syncbox_unit_tests PRIVATE
    syncbox::shared
    syncbox::client_lib
    syncbox::server_lib
    syncbox::compile_options
    GTest::gtest
    GTest::gtest_main)

gtest_discover_tests(syncbox_unit_tests
    PROPERTIES LABELS "unit"
    DISCOVERY_MODE PRE_TEST)

# Integration tests -- real sockets and, later, a real database (spec 18.2).
# Kept in a separate binary so the unit suite stays fast and free of ports.
add_executable(syncbox_integration_tests
    integration/test_http_client.cpp
    integration/test_http_server.cpp)

target_link_libraries(syncbox_integration_tests PRIVATE
    syncbox::shared
    syncbox::client_lib
    syncbox::server_lib
    syncbox::compile_options
    GTest::gtest
    GTest::gtest_main)

gtest_discover_tests(syncbox_integration_tests
    PROPERTIES LABELS "integration"
    DISCOVERY_MODE PRE_TEST
    TIMEOUT 60)
