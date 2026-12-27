find_package(GTest CONFIG REQUIRED)
include(GoogleTest)

# Unit tests -- isolated components, no network or database (spec 18.1).
add_executable(syncbox_unit_tests
    unit/test_event_debouncer.cpp
    unit/test_reconciler.cpp
    unit/test_relative_path.cpp
    unit/test_scanner.cpp
    unit/test_sha256.cpp
    unit/test_watcher.cpp
    unit/test_version.cpp)

target_link_libraries(syncbox_unit_tests PRIVATE
    syncbox::shared
    syncbox::client_lib
    syncbox::compile_options
    GTest::gtest
    GTest::gtest_main)

gtest_discover_tests(syncbox_unit_tests
    PROPERTIES LABELS "unit"
    DISCOVERY_MODE PRE_TEST)
