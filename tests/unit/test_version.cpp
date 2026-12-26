#include <gtest/gtest.h>

#include <string>

#include "syncbox/utilities/version.hpp"

namespace {

// Smoke test for milestone M0: proves the toolchain, the shared library and
// GoogleTest are wired together correctly.
TEST(Version, SemanticVersionIsNotPlaceholder) {
    const std::string_view v = syncbox::version::semantic();
    EXPECT_FALSE(v.empty());
    EXPECT_NE(v, "0.0.0-unknown") << "SYNCBOX_VERSION_STRING was not injected by CMake";
}

TEST(Version, PlatformIsRecognised) {
    const std::string_view p = syncbox::version::platform();
    EXPECT_NE(p, "unknown");
}

TEST(Version, BannerContainsVersionAndPlatform) {
    const std::string banner = syncbox::version::banner();
    EXPECT_NE(banner.find(syncbox::version::semantic()), std::string::npos);
    EXPECT_NE(banner.find(syncbox::version::platform()), std::string::npos);
}

}  // namespace
