#include "syncbox/utilities/version.hpp"

#ifndef SYNCBOX_VERSION_STRING
#define SYNCBOX_VERSION_STRING "0.0.0-unknown"
#endif

namespace syncbox::version {

std::string_view semantic() noexcept { return SYNCBOX_VERSION_STRING; }

std::string_view platform() noexcept {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#elif defined(__linux__)
    return "linux";
#else
    return "unknown";
#endif
}

std::string banner() {
    std::string out{"SyncBox "};
    out.append(semantic());
    out.append(" (");
    out.append(platform());
    out.push_back(')');
    return out;
}

}  // namespace syncbox::version
