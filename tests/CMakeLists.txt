find_package(GTest CONFIG REQUIRED)
find_package(libpqxx CONFIG REQUIRED)
include(GoogleTest)

# Unit tests -- isolated components, no network or database (spec 18.1).
add_executable(syncbox_unit_tests
    unit/test_blob_store.cpp
    unit/test_chunker.cpp
    unit/test_conflict_name.cpp
    unit/test_database_error.cpp
    unit/test_event_debouncer.cpp
    unit/test_jwt.cpp
    unit/test_local_store.cpp
    unit/test_password.cpp
    unit/test_path_encoding.cpp
    unit/test_reconciler.cpp
    unit/test_relative_path.cpp
    unit/test_retry.cpp
    unit/test_uuid.cpp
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
    integration/test_auth.cpp
    integration/test_http_client.cpp
    integration/test_dashboard_api.cpp
    integration/test_http_server.cpp
    integration/test_invariants.cpp
    integration/test_migrations.cpp
    integration/test_sync_engine.cpp
    integration/test_sync_feed.cpp
    integration/test_transfer.cpp)

target_include_directories(syncbox_integration_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/integration)

target_link_libraries(syncbox_integration_tests PRIVATE
    syncbox::shared
    syncbox::client_lib
    syncbox::server_lib
    syncbox::compile_options
    libpqxx::pqxx
    GTest::gtest
    GTest::gtest_main)

gtest_discover_tests(syncbox_integration_tests
    PROPERTIES LABELS "integration"
    DISCOVERY_MODE PRE_TEST
    TIMEOUT 60)

# System tests -- several client instances against one server (spec 18.3).
# Kept apart from the integration suite because these take the server away
# and bring it back, which no test that assumes a running server can share a
# binary with safely. They are also the slowest: a resumed 2 MiB upload is a
# few seconds, not a few milliseconds.
add_executable(syncbox_system_tests
    system/test_multi_device.cpp
    system/test_recovery.cpp)

target_include_directories(syncbox_system_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/system
    ${CMAKE_CURRENT_SOURCE_DIR}/integration)

target_link_libraries(syncbox_system_tests PRIVATE
    syncbox::shared
    syncbox::client_lib
    syncbox::server_lib
    syncbox::compile_options
    libpqxx::pqxx
    GTest::gtest
    GTest::gtest_main)

gtest_discover_tests(syncbox_system_tests
    PROPERTIES LABELS "system"
    DISCOVERY_MODE PRE_TEST
    TIMEOUT 180)
