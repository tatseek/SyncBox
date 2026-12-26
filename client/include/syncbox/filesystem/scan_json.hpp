#pragma once

#include <nlohmann/json.hpp>

#include "syncbox/filesystem/scanner.hpp"

namespace syncbox::filesystem {

/// Version of the scan-output schema. Bump whenever a field changes meaning
/// or is removed, so a consumer can refuse output it does not understand.
inline constexpr int kScanSchemaVersion = 1;

/// Renders a scan as JSON (spec section 28: "emits a machine-readable scan
/// result").
///
/// Every field except `stats.duration_ms` is deterministic: scanning identical
/// trees twice produces identical output, which makes scans diffable and lets
/// tests assert on them directly.
[[nodiscard]] nlohmann::ordered_json to_json(const ScanResult& result);

}  // namespace syncbox::filesystem
