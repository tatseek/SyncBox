#pragma once

#include <nlohmann/json.hpp>

#include <string>

#include "syncbox/filesystem/scanner.hpp"
#include "syncbox/utilities/expected.hpp"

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

/// Parses a scan previously written by to_json.
///
/// Needed so a saved scan can serve as the baseline for reconciliation
/// before the SQLite state store exists (spec section 14.3).
///
/// @returns the scan, or a message describing why the document was rejected.
///          A schema_version newer than this build understands is refused
///          rather than parsed on a guess.
[[nodiscard]] Expected<ScanResult, std::string> from_json(const nlohmann::json& document);

/// Reads and parses a scan from a file.
[[nodiscard]] Expected<ScanResult, std::string> read_scan_file(
    const std::filesystem::path& path);

}  // namespace syncbox::filesystem
