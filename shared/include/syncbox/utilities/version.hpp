#pragma once

#include <string>
#include <string_view>

/// Build and version information shared by the SyncBox client and server.
namespace syncbox::version {

/// Semantic version of this build, e.g. "0.1.0".
[[nodiscard]] std::string_view semantic() noexcept;

/// Short name of the platform this binary was compiled for.
/// Used in device registration (spec FR-02: devices.platform).
[[nodiscard]] std::string_view platform() noexcept;

/// Human-readable one-line build banner, e.g. "SyncBox 0.1.0 (windows)".
[[nodiscard]] std::string banner();

}  // namespace syncbox::version
