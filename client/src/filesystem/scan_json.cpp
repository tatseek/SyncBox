#include "syncbox/filesystem/scan_json.hpp"

namespace syncbox::filesystem {

nlohmann::ordered_json to_json(const ScanResult& result) {
    nlohmann::ordered_json entries = nlohmann::ordered_json::array();
    for (const ScanEntry& entry : result.entries) {
        nlohmann::ordered_json item{
            {"path", entry.path.display()},
            {"normalized_path", entry.path.normalized()},
            {"type", to_string(entry.type)},
            {"modified_unix_ns", entry.modified_unix_ns},
        };
        if (entry.type == EntryType::File) {
            item["size_bytes"] = entry.size_bytes;
            // null rather than omitted: a consumer can then distinguish
            // "hashing was not attempted" from "hashing failed" by checking
            // the issues list, without guessing from an absent key.
            item["content_hash"] = entry.content_hash.has_value()
                                       ? nlohmann::ordered_json(*entry.content_hash)
                                       : nlohmann::ordered_json(nullptr);
        }
        item["identity"] = entry.identity.has_value()
                               ? nlohmann::ordered_json(entry.identity->to_string())
                               : nlohmann::ordered_json(nullptr);
        entries.push_back(std::move(item));
    }

    nlohmann::ordered_json issues = nlohmann::ordered_json::array();
    for (const ScanIssue& issue : result.issues) {
        issues.push_back({{"path", issue.path}, {"reason", issue.reason}});
    }

    return nlohmann::ordered_json{
        {"schema_version", kScanSchemaVersion},
        {"root", result.root.generic_string()},
        {"stats",
         {{"files", result.stats.files},
          {"directories", result.stats.directories},
          {"total_bytes", result.stats.total_bytes},
          {"hashed_files", result.stats.hashed_files},
          {"bytes_hashed", result.stats.bytes_hashed},
          {"skipped", result.stats.skipped},
          {"issues", result.issues.size()},
          {"duration_ms", result.stats.duration.count()}}},
        {"entries", std::move(entries)},
        {"issues", std::move(issues)},
    };
}

}  // namespace syncbox::filesystem
